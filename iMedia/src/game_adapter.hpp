#pragma once
// ================================================================================================
// game_adapter.hpp -- Unified Binary Offsets, Memory Patching, Detour Hooks & Raw Native Layer
// ================================================================================================
// Centralizes every build-specific RVA, function prologue signature, memory patch table, trampoline
// detour helper, IAT swap, and raw 64-bit native hash in one place so porting iMedia to the
// official PC release (or future Title Updates) only requires updating this adapter layer.
//
// Performance note:
// `fm::adapter::api()` resolves and prologue-validates all engine function pointers ONCE on first
// access (`std::call_once`), eliminating repeated per-frame `.text` `memcmp` checks on hot game
// thread paths (CPedPool scrub, iHack scanner, audio/radio state queries).
// ================================================================================================

#include <cstddef>
#include <cstdint>

namespace fm::adapter {

using LogFn = void (*)(const char* fmt, ...);

// Diagnostic bisection switches: put space/line separated tokens in imedia_diag.txt next to iMedia.asi
// (e.g. "no_ihack_hooks no_patches no_rbf no_text no_radio_hooks"). Read once at startup.
bool diag_has(const char* token);
void diag_log_active(LogFn log);

// ------------------------------------------------------------------------------------------------
// 1. Target Binary Profile (Current: Build 1.0.2.1, PE Timestamp 1794606036)
// ------------------------------------------------------------------------------------------------
namespace profile {
    constexpr uintptr_t kImageSize = 0x0B06D000ull;
    constexpr uintptr_t kAnchorRva = 0x00496AAFull;
} // namespace profile

// ------------------------------------------------------------------------------------------------
// 2. Centralized RVA Registry (Grouped by Engine Subsystem)
// ------------------------------------------------------------------------------------------------
namespace rva {

    // Platform / HLE Import Address Table slots (replace with Win32 XAudio2 / DirectStorage on official PC release)
    namespace platform {
        constexpr uintptr_t kXApuEnqueueIat        = 0x06794158ull; // xapu.dll!XApuEnqueueCommand
        constexpr uintptr_t kXApuDequeueIat        = 0x06794148ull; // xapu.dll!XApuDequeueResult
        constexpr uintptr_t kDStorageGetFactoryIat = 0x06793FB8ull; // XCRDAPI.dll!DStorageGetFactory
        constexpr uintptr_t kD3D12XDevicePtr       = 0x08759D00ull; // ID3D12Device* global singleton (Scarlett D3D12X, read by kDescCreatePlacedSrv)
        constexpr uintptr_t kTexMipFileCount       = 0x0929CF18ull; // uint32_t active count of g_tex_mip_files[]
        constexpr uintptr_t kTexMipFiles           = 0x0929CF20ull; // g_tex_mip_files[256] (Vodka 0.8.1+ live UI texture lookup)
        constexpr uintptr_t kTexMipSlots           = 0x09C3E108ull; // g_tex_mip_slots* (16-byte resident texture slot array)
        constexpr uintptr_t kTexDescToD3dDesc      = 0x04ECC7F0ull; // tex_desc_to_d3d_desc_thunk(out56, tex+0x38, bind, 1)
        constexpr uintptr_t kDescViewWords         = 0x04ECC890ull; // desc_view_words(out64, srv40)
        constexpr uintptr_t kDescCreatePlacedSrv   = 0x04ECC800ull; // desc_create_placed_srv(res56, view64, slot) + publish_record
        constexpr uintptr_t kGetTexPlacedGpuAddr   = 0x04ECC8F0ull; // grcTexture::GetPlacedGpuAddress(const void* tex) -> uint64_t
    } // namespace platform

    // Radio Wheel, Audio Metadata, Song/Artist Text & Entity Radio Tuning
    namespace radio {
        constexpr uintptr_t kRadioAudioEntityPtr      = 0x0AB5CDF8ull; // audRadioAudioEntity*
        constexpr uintptr_t kShouldPlayOverlay3       = 0x04EDDAC0ull; // audRadioStation::ShouldPlayOverlay3
        constexpr uintptr_t kAudioMetaLookup          = 0x04E7E0F0ull; // audMetadataMgr::FindObjectPtr (type 0x36)
        constexpr uintptr_t kFindEntityRadioSongText  = 0x04C0BBD0ull; // AUDIO::_FIND_ENTITY_RADIO_SONG_TEXT impl
        constexpr uintptr_t kFindEntityRadioArtistText= 0x04C0BD00ull; // AUDIO::_FIND_ENTITY_RADIO_ARTIST_TEXT impl
        constexpr uintptr_t kGetEntityRadioStation    = 0x04C08790ull; // AUDIO::_GET_ENTITY_RADIO_STATION impl
        constexpr uintptr_t kChangeEntityRadioStation = 0x04C0E3F0ull; // AUDIO::_CHANGE_ENTITY_RADIO_STATION impl
        constexpr uintptr_t kPushEntityRadioOverride  = 0x04BF73E0ull; // AUDIO::_PUSH_ENTITY_RADIO_OVERRIDE handler
        constexpr uintptr_t kGetVehicleAudioEntity    = 0x0183B4C0ull; // CVehicle/CEntity -> get-or-create audRadioEntity* (ALLOCATES for CObject!)
        constexpr uintptr_t kGetRadioEntityRO         = 0x01BE5130ull; // CEntity -> existing audRadioEntity* (read-only, zero-alloc mirror of 0x04C087F4)
        constexpr uintptr_t kTuneVehicleAudio         = 0x0173BD90ull; // audVehicleAudioEntity::SetRadioStation
        constexpr uintptr_t kGetEmitterRef            = 0x01977810ull; // CEntity -> static emitter ref
        constexpr uintptr_t kGetEmitterStation        = 0x0245D1B0ull; // audStaticEmitter::GetStationHash
        constexpr uintptr_t kTuneStaticEmitter        = 0x0246FB50ull; // audStaticEmitter::SetStationByHash
        constexpr uintptr_t kIsLocalPlayerInSafeZoneAudio = 0x005DB430ull; // audNorthAudioEngine SafeZone / club mix & PadHaptics gate
        constexpr uintptr_t kAudioEnginePausedByte    = 0x07593E8Bull; // uint8_t audNorthAudioEngine::ms_bIsGamePaused (0x0006BF90)
    } // namespace radio

    // 3D World Audio / Static Emitter Mix (`world_mix.cpp`)
    namespace world_mix {
        constexpr uintptr_t kPickGenre          = 0x0195F6C0ull;
        constexpr uintptr_t kPickList           = 0x007AF4E0ull;
        constexpr uintptr_t kStationByHash      = 0x009C9040ull;
        constexpr uintptr_t kEmitterSetup       = 0x007ABB80ull;
        constexpr uintptr_t kStaticTick         = 0x01F74A60ull;
        constexpr uintptr_t kEnvGetRadio        = 0x0502C560ull;
        constexpr uintptr_t kStaticUpdate       = 0x01F74D20ull;
        constexpr uintptr_t kEmitterEnableQuery = 0x0245D380ull;
        constexpr uintptr_t kCheckCondition     = 0x04E66270ull;
        constexpr uintptr_t kStaticVolUpdate         = 0x01F74E40ull;
        constexpr uintptr_t kStaticRadioVol          = 0x01F739D0ull;
        constexpr uintptr_t kStaticSetVolDb          = 0x01F72810ull;
        constexpr uintptr_t kShouldMuteRadio         = 0x00FCE0D0ull; // audInteractiveMusicManager::ShouldMuteRadio
        constexpr uintptr_t kIsInteractiveMusicPlaying = 0x005DBCF0ull; // audInteractiveMusicManager::IsMusicPlaying
        constexpr uintptr_t kMusicMuteRetDynMixer    = 0x005DB718ull; // dynamic mixer radio ducking caller
        constexpr uintptr_t kMusicMuteRetRadioArb    = 0x00605A9Dull; // radio vs interactive score arbitration caller
        constexpr uintptr_t kMusicMuteRetVolFade     = 0x00E448F7ull; // radio volume crossfade caller
        constexpr uintptr_t kMusicMuteRetStaticEm    = 0x02435012ull; // static radio emitter mute caller
        constexpr uintptr_t kMusicMuteRetPlayerRadio = 0x0451E283ull; // player radio ducking caller
    } // namespace world_mix

    // Localization / GXT2 Text Dictionary
    namespace text {
        constexpr uintptr_t kDictLookup = 0x004FFE10ull;
    } // namespace text

    // Native Phone UI / RBF Layout / fwuiDataBinding (`rbf_phone.cpp`)
    namespace phone_ui {
        constexpr uintptr_t kFormatMemPath      = 0x01CA18E0ull; // 17B prologue
        constexpr uintptr_t kCreateRbf          = 0x016B31C0ull; // 15B prologue
        constexpr uintptr_t kEvPost             = 0x01B96760ull; // 19B prologue
        constexpr uintptr_t kWkWalk             = 0x015415B0ull; // 19B prologue
        constexpr uintptr_t kFindMember         = 0x01542090ull; // 17B prologue
        constexpr uintptr_t kLookupColor        = 0x022FD830ull; // 15B prologue
        constexpr uintptr_t kAutoscrollAdvance  = 0x0233E3E0ull; // 19B prologue
        constexpr uintptr_t kAutoscrollApply    = 0x0233E470ull; // 19B prologue
        constexpr uintptr_t kAutoscrollSyncMax  = 0x0235B570ull; // 18B prologue (uiTextAutoscrollBehavior::SyncMaxScrollH)
        constexpr uintptr_t kBehaviorReqUpdate  = 0x01601BE0ull; // void(void* beh) (fwuiBehavior::RequestUpdate)
        constexpr uintptr_t kBehaviorSetArmScreen = 0x01601C40ull; // void(void* beh_set) (sets fwuiScreen::m_UpdateFlags[elem_idx] |= 1)
        constexpr uintptr_t kNavOnInputMessage  = 0x058C3CC0ull; // 18B prologue (uiScreenNavigationBehavior::OnInputMessage)
        constexpr uintptr_t kVisualElemSyncLayout = 0x00593C00ull; // 15B prologue (fwuiVisualElement::SyncLayoutToGfx)
        constexpr uintptr_t kFindParentSpriteElem = 0x00593EC0ull; // void*(void* elem) (fwuiVisualElement::FindParentSpriteElement)
        constexpr uintptr_t kUiTextApplyString    = 0x01F69AA0ull; // 17B prologue (UIText::ApplyStringToGfx)
        constexpr uintptr_t kGfxSetColorArgb    = 0x00591A40ull; // void(void* gfx, uint32_t argb)
        constexpr uintptr_t kGfxSetFloatProp    = 0x00594970ull; // bool(void* gfx, const char* prop, float val, int force)
        constexpr uintptr_t kGfxSetMatrix       = 0x00594980ull; // void(void* inner_gfx, const float mat2x3[8]) (Scaleform DisplayObject::SetMatrix)
        constexpr uintptr_t kGfxSetDoubleProp   = 0x005949F0ull; // bool(void* gfx, const char* prop, double val, int force)
        constexpr uintptr_t kGfxGetDoubleProp   = 0x00594B00ull; // bool(void* gfx, const char* prop, double* out_val)
        constexpr uintptr_t kGfxSetIntProp      = 0x010DB410ull; // bool(void* gfx, const char* prop, int val, int force)
        constexpr uintptr_t kGfxSetStrProp      = 0x010DB4C0ull; // bool(void* gfx, const char* prop, const char* val, int force)
        constexpr uintptr_t kFiStreamRead       = 0x051D2260ull;
        constexpr uintptr_t kFiStreamSeek       = 0x00115720ull;
        constexpr uintptr_t kFiStreamOpen       = 0x01972D70ull;
        constexpr uintptr_t kAllocManaged       = 0x007CD470ull;
        constexpr uintptr_t kAllocArray         = 0x051A42F0ull;
        constexpr uintptr_t kAllocStrongHandle  = 0x0131DB20ull;
        constexpr uintptr_t kAllocModelNode     = 0x05844A30ull;
        constexpr uintptr_t kSetModelNode       = 0x01B18240ull;
        constexpr uintptr_t kRegModelNode       = 0x01B18260ull;
        constexpr uintptr_t kSwissLookup        = 0x0185A690ull;
        constexpr uintptr_t kPublishModel       = 0x044D11D0ull;
        constexpr uintptr_t kFieldNotice        = 0x044D1190ull;
        constexpr uintptr_t kFieldNoticeByHash  = 0x0230C740ull;
        constexpr uintptr_t kGetBindCtx         = 0x00787A40ull;
        constexpr uintptr_t kBindLockFn         = 0x00004B40ull;
        constexpr uintptr_t kBindUnlockFn       = 0x04D9DAB0ull;
        constexpr uintptr_t kBindMutex          = 0x0AAD44E0ull;
        constexpr uintptr_t kBindMgr            = 0x09E24970ull;
        constexpr uintptr_t kResolveHandle      = 0x01540FD0ull;
        constexpr uintptr_t kRegScriptModel     = 0x059D4340ull;
        constexpr uintptr_t kFrontendSound      = 0x043DD870ull;
        constexpr uintptr_t kNurseryBase        = 0x0ABCE178ull;
        constexpr uintptr_t kHeapBase           = 0x0ABCE1E8ull;
        constexpr uintptr_t kCardTable          = 0x0ABCE1F8ull;
    } // namespace phone_ui

    // fwuiSystemManager / WAiNK Handheld Camera & Task Dispatch
    namespace ui_waink {
        constexpr uintptr_t kUiSysMgrPtr               = 0x0A9B3E18ull;
        constexpr uintptr_t kGetUiComp                 = 0x00040480ull;
        constexpr uintptr_t kFindActiveOpenComp        = 0x00629100ull;
        constexpr uintptr_t kIsUiCompOpen              = 0x04F9FED0ull;
        constexpr uintptr_t kIsUiScreenActiveOnStack   = 0x00494BE0ull; // (void* mgr, uint32_t hash) -> u8; true active screen check for 0x047008ED / 0x044558E2
        constexpr uintptr_t kIsAnyWainkOrCamOpen       = 0x027FE2C0ull;
        constexpr uintptr_t kGetMobilePhoneTask        = 0x00A8A5A0ull; // CPed* -> CTaskMobilePhone* ([+0xA9]&2 = Camera app active)
        constexpr uintptr_t kShouldSuppressStareAgitation = 0x00494B80ull; // CAgitatedManager camera-stare / phone-filming suppression gate
        constexpr uintptr_t kIsExpandedRadarOrMarkersOpen = 0x00B79480ull; // (u8 check_d8) -> u8; 1 when Hold-D-Pad-Down Expanded Radar (+0x98==2) or Markers (+0xE9==1) is active
        constexpr uint32_t  kFloatingMarkersUiHash     = 0xD03133CBu;   // Native Hold-D-Pad-Down Floating Waypoint Markers selection UI
        constexpr uint32_t  kPhoneCameraViewfinderHash = 0x044558E2u;   // Native Phone Camera App Viewfinder UI (0x00494B80 / 0x0089F7A0)
        constexpr uint32_t  kHandheldWainkViewfinderHash = 0x047008EDu; // Native Handheld Camera / WAiNK Viewfinder UI (0x00494B80)
        constexpr uint32_t  kVehicleQuickMenuUiHash    = 0xA549D9FCu;   // Native Hold-D-Pad-Left Vehicle / Radio / On Demand Carousel UI (0x0173434B / 0x000B2B26)
        constexpr uint32_t  kVehicleCarouselAltHashA   = 0x95DCB168u;   // Mounted/Alt Vehicle Quick Menu UI A (0x036C76D6)
        constexpr uint32_t  kVehicleCarouselAltHashB   = 0x137E3A95u;   // Mounted/Alt Vehicle Quick Menu UI B (0x036C7946)
        constexpr uint32_t  kRadioWheelVehicleUiHash   = 0x1A3D21D8u;   // Native Vehicle Radio Wheel UI component (0x04516353 / 0x02FF6C9C)
        constexpr uint32_t  kRadioWheelEmitterUiHash   = 0xE7298C29u;   // Native Emitter/On-Foot Radio Wheel UI component (0x04516338 / 0x02FF6C88)
        constexpr uintptr_t kStartPlayer3rdPersonWaink = 0x036AAD40ull;
        constexpr uintptr_t kPlayerTaskControllerPtr   = 0x0AB7F658ull;
    } // namespace ui_waink

    // HUD Prompts, Pad Control Actions & Cop-Tackle Null-Guard Sites
    namespace prompts_input {
        constexpr uintptr_t kPromptSetText            = 0x00508DB0ull;
        constexpr uintptr_t kPromptSetInteractive     = 0x005088F0ull; // (CPrompt*, u8 enabled) -> sets [+0x124]&1 (0 = greyed out, 1 = active)
        constexpr uintptr_t kResolvePromptById        = 0x029E8D30ull; // (int prompt_id) -> CPrompt*
        constexpr uintptr_t kPromptEnableRawText      = 0x022DB830ull; // (CPrompt*) sets [+0xC7D]|=8 raw-string flag
        constexpr uintptr_t kPromptSetRawString       = 0x056C66E0ull; // (CPrompt*, const char* utf8) sets atString [+0xB50] & refreshes
        constexpr uintptr_t kPromptHoldDone           = 0x0450CA80ull;
        constexpr uintptr_t kPromptSetVis             = 0x0450C140ull;
        constexpr uintptr_t kEnableControlAction      = 0x04BED1D0ull;
        constexpr uintptr_t kDisableControlAction     = 0x04BED290ull;
        constexpr uintptr_t kDisableAllControlActions = 0x04BED200ull;
        constexpr uintptr_t kShakePadFromAudio        = 0x02234860ull; // CControl::ShakePadFromAudio(int dur_ms, float strength)
        constexpr uintptr_t kCControlSingleton        = 0x0AB778D0ull; // CControl global (+0x208/+0x250 counts, +0x258 mute, +0x25C sz scale, +0x260 cooldown, +0x382C ovr, +0x3844 active dev, +0x388C vib on)
        constexpr uintptr_t kVibrationStrengthFloat   = 0x06848190ull; // float [0..1] in-game Vibration & Haptics Strength slider
        constexpr uintptr_t kCanShakePad              = 0x02233CD0ull; // uint8_t(void* c_ctrl, const void* effect) (6B prologue: 56 57 48 83 EC 38)
        constexpr uintptr_t kTickRumble               = 0x00C15E10ull; // void() CControl::TickRumble (8B prologue: 41 57 41 56 56 57 55 53)
        constexpr uintptr_t kTickPlayerPadRumble      = 0x00538C60ull; // void(void* player_rumble) CPlayerPadRumble::TickRumble (8B prologue: 41 57 41 56 56 57 55 53)
        constexpr uintptr_t kIsValidIoDeviceIdx       = 0x052B36C0ull; // uint8_t(uint32_t dev_id)
        constexpr uintptr_t kGetIoDeviceByIdx         = 0x00329960ull; // void*(uint32_t dev_id)
        constexpr uintptr_t kDynamicCastIoPad         = 0x00C16020ull; // void*(void* io_dev) -> ioPad*
        constexpr uintptr_t kGetSystemTimeMs          = 0x04E4BA80ull; // uint32_t() fwTimer::GetSystemTimeInMilliseconds
        constexpr uintptr_t kIoPadUpdate              = 0x007A4150ull; // void(void* io_pad) ioPad::Update (8B prologue: 41 57 41 56 41 55 41 54)
        constexpr uintptr_t kCopTackleNullSiteA       = 0x008D6A33ull;
        constexpr uintptr_t kCopTackleNullSiteB       = 0x008D6B00ull;
        constexpr uintptr_t kCopTackleExitSite        = 0x008D6BEFull;
        constexpr uintptr_t kArraySlotQueryNullSite   = 0x04E682E0ull; // called by 0x00FDD29F with rcx=NULL -> [0x60] AV at 0x04E683B5
        constexpr uintptr_t kVehDmgFlagsNullSite      = 0x002F245Full; // [rax+0x11] when 0x04DD7540 returns NULL -> [0x11] AV
        constexpr uintptr_t kVehDmgFlagsTrueTarget    = 0x002F25F1ull;
        constexpr uintptr_t kVehDmgFlagsSkipTarget    = 0x002F2469ull;
    } // namespace prompts_input

    // Core ECS, Pools, Skeleton, Physics Materials & Scenario Points
    namespace ecs_world {
        constexpr uintptr_t kResolveEntity             = 0x00350170ull;
        constexpr uintptr_t kLocalPlayerPedPtr         = 0x0AB56E38ull;
        constexpr uintptr_t kPedPoolPtr                = 0x0ABB6918ull;
        constexpr uintptr_t kComponentMgrPtr           = 0x0AB56E30ull;
        constexpr uintptr_t kCreateComponent           = 0x0052A0C0ull;
        constexpr uintptr_t kSectorToWorld             = 0x04DC3790ull;
        constexpr uintptr_t kQueueEntityDelete         = 0x00CDE330ull;
        constexpr uintptr_t kBoneIdxById               = 0x000746E0ull;
        constexpr uintptr_t kIsDoorComp                = 0x04F51B50ull;
        constexpr uintptr_t kGetObjExtComp             = 0x004CBA60ull;
        constexpr uintptr_t kFindTagInExtList          = 0x052CD000ull;
        constexpr uintptr_t kPhMaterialMgrXref         = 0x044831EEull;
        constexpr uintptr_t kPhMaterialMgrPtr          = 0x0A9B33C0ull;
        constexpr uintptr_t kGetEntityPhysInst         = 0x04E258F0ull;
        constexpr uintptr_t kGetObjInlinePhys          = 0x04FEBB80ull;
        constexpr uintptr_t kGetModelAudioCollision    = 0x04E7DE50ull;
        constexpr uintptr_t kScenarioMgrPtr            = 0x0AB5D000ull;
        constexpr uintptr_t kScenarioInfoMgrPtr        = 0x0AB83D78ull;
        constexpr uintptr_t kFindScenarioPointsInArea  = 0x0057B070ull;
        constexpr uintptr_t kGetExplosionTagData       = 0x00C65040ull; // uint8_t*(int tag) -> CExplosionTagData* (0xC0B; +0xAC audioTagHash)
        constexpr uintptr_t kGetExplosionAudioSettings = 0x019BBFB0ull; // void*(uint32_t audioTagHash) -> ExplosionAudioSettings*
        constexpr uintptr_t kGetScenarioAttachedEntity = 0x04F92180ull;
        constexpr uintptr_t kGetScenarioTypeHash       = 0x01D6ED60ull;
        constexpr uintptr_t kWorldRepRoot              = 0x0AAD4060ull; // fwWorldRepMulti spatial octree root (0x026721AF)
        constexpr uintptr_t kForAllWorldEntities       = 0x00637630ull; // fwWorldRepMulti::ForAllEntitiesIntersecting (CObject + CDummyObject + CBuilding)
        constexpr uintptr_t kObjectPoolPtr             = 0x0AAD4590ull; // CObject::GetPool() indirect pointer pool (0x00D78D52)
        constexpr uintptr_t kDummyObjectPoolPtr        = 0x0A9EC938ull; // CDummyObject::GetPool() inline pool (0x00D78F59)
        constexpr uintptr_t kBuildingPoolPtr           = 0x0ABBE2E8ull; // CBuilding::GetPool() inline pool (0x00D78DFA)
        constexpr uintptr_t kGetModelPhysArchetype     = 0x04E91330ull; // CBaseModelInfo::GetPhysicsArchetype(model_info) -> phArchetype* ([+0x18] = phBound*)
        constexpr uintptr_t kGetEntityPhBound          = 0x0501D6A0ull; // CEntity::GetPhBound(c_ent) -> phBound* (handles fragInst + CBaseModelInfo)
        constexpr uintptr_t kGetFwStoreSlot            = 0x0003B530ull; // (void* fw_store, u32 slot_idx) -> uint8_t* slot (TLS-free physics archetype store lookup)
        constexpr uintptr_t kPhysArchStore1            = 0x0A92E8A0ull; // CBaseModelInfo physics store type 1 (fragStore, 0x04E91365)
        constexpr uintptr_t kPhysArchStore2            = 0x0A92E7D0ull; // CBaseModelInfo physics store type 2 (drawableStore, 0x04E91382)
        constexpr uintptr_t kPhysArchStore3            = 0x0A92E700ull; // CBaseModelInfo physics store type 3 (phBoundsStore, 0x04E913B1)
        constexpr uintptr_t kHashStringByDomain        = 0x04FC2180ull; // (u32 domain, const char* str) -> u32 (domain 0x12 = speech context hash)
        constexpr uintptr_t kEntityHasTag              = 0x00DBE3F0ull; // CEntity::HasTag(c_ent, tag_hash) -> u8 (works on CObject, CDummyObject, CBuilding)
        constexpr uintptr_t kPromoteEntityToObject     = 0x00F5EEC0ull; // (CEntity* c_ent, u8 flags=3) -> u8 (promotes CDummyObject/CBuilding physics for script use)
        constexpr uintptr_t kEntityToScriptGuid        = 0x002A6520ull; // (CEntity* c_ent, Entity* out_ent16, u32 mode=2) -> populates 128-bit script Entity
        constexpr uintptr_t kLookupModelKey            = 0x04E929D0ull; // (u32 model_idx) -> const u8* entry ([entry + 0x60] = 64-bit model key)
    } // namespace ecs_world

    // SafeZone, Combat, Story-Character Protection & CPersChar Respawn
    namespace combat_story {
        constexpr uintptr_t kWeaponRestrictionMgrPtr   = 0x0A02D008ull;
        constexpr uintptr_t kGetEntityRecord           = 0x04DA6540ull;
        constexpr uintptr_t kGetWeaponFlagsComp        = 0x04EDA820ull;
        constexpr uintptr_t kGetPedWeaponMgrComp43     = 0x0520F7A0ull; // TLS-free ECS comp 0x43 ([+0x60] = held weapon hash, [+0x10] & 0x200001 = holstered)
        constexpr uintptr_t kGetDamageFlagsComp        = 0x04DD7540ull;
        constexpr uintptr_t kGetResetFlagsComp         = 0x04EF6280ull;
        constexpr uintptr_t kGetComp4A                 = 0x04F68B80ull;
        constexpr uintptr_t kGetComp2A                 = 0x04EDA700ull;
        constexpr uintptr_t kGetComp4B                 = 0x04F3A1D0ull;
        constexpr uintptr_t kEnablePedWeapons          = 0x04AB60D0ull;
        constexpr uintptr_t kGetTaskConfigComp         = 0x0531DDB0ull;
        constexpr uintptr_t kGetPersCharComp           = 0x04FA1860ull;
        constexpr uintptr_t kGetPedDamageProofComp     = 0x04D9F7C0ull;
        constexpr uintptr_t kEntityProofComp           = 0x050BD950ull;
        constexpr uintptr_t kGetEntityProofComp        = 0x050BD950ull;
        constexpr uintptr_t kIsPedIncapState           = 0x04E238F0ull;
        constexpr uintptr_t kIsPedDeadState            = 0x04E23920ull;
        constexpr uintptr_t kGetPedHealthState         = 0x04E23940ull;
        constexpr uintptr_t kGetInvincibilityComp17    = 0x052F71A0ull;
        constexpr uintptr_t kGetHealthAndGoreComp15    = 0x05049640ull;
        constexpr uintptr_t kUnlockHealthDataCeiling   = 0x04BBC750ull;
        constexpr uintptr_t kGetHealthCompAlt          = 0x04EF6310ull;
        constexpr uintptr_t kIsPedAlive                = 0x012F1230ull;
        constexpr uintptr_t kGetPersExt                = 0x04E23C00ull;
        constexpr uintptr_t kGetPersComp2B             = 0x04E59150ull;
        constexpr uintptr_t kGetScriptExt              = 0x04F03110ull;
        constexpr uintptr_t kGetPersRecord             = 0x013DF910ull;
        constexpr uintptr_t kIsSafeZoneBitRestrictedA  = 0x04F68BD0ull; // (sec_pos16, ent_rec_id, bit) -> u8
        constexpr uintptr_t kQuerySafeZoneVolBit       = 0x05289370ull; // (world_pos4, bit) -> u8
        constexpr uintptr_t kFindSafeZoneVolWithBit    = 0x052893A0ull; // (world_pos4, bit) -> CSafeZoneVolume*
        constexpr uintptr_t kQuerySafeZoneAtPos        = 0x0103DB80ull; // (world_pos4, filter12, u32, out32) -> CSafeZoneVolume*
        constexpr uintptr_t kStickySzTickRetSite       = 0x03AF28E0ull; // return site in CProjectile::UpdateStickyBombSafeZoneState (0x03AF2750)
        constexpr uintptr_t kStickyDetonatePredRetSite = 0x02568841ull; // return site in CProjectileManager::ShouldDetonateStickyBombPredicate (0x02568780)
        constexpr uintptr_t kIsAgitationSuppressedBySz = 0x053C0740ull; // (CPed*) -> u8 (CAgitatedManager SafeZone calm gate)
        constexpr uintptr_t kCanPedAgitateInZone       = 0x00CDCAB0ull; // (const CPed*) -> u8; gates all 5 CAgitatedManager NPC loiter / personal-space timers & reactions
        constexpr uintptr_t kCanPedAgitateNonAgitRetSite = 0x02040B44ull; // return site of 0x02040B3F -> 0x00CDCAB0 (only non-agitation caller; returns 0x18B on 0)
        constexpr uintptr_t kCanPedEscalateAgitation   = 0x0077CDC0ull; // (const CPed*, u32 flags) -> u8; direct [csz+0x18/1C/20] CAgitatedManager escalation gate (0x0077C848, 0x0077D06B)
        constexpr uintptr_t kCanPedReactToBump         = 0x04FC0DB0ull; // (const CEntity* instigator, const CEntity* target) -> u8; gates all 14 personal-space & tight-crowd bump aggro reactions
        constexpr uintptr_t kCanPedReactToBumpInner    = 0x04FC10B0ull; // (const CEntity* target, const CEntity* instigator) -> u8; direct [local_ped_csz+0x1A]&0x0C called directly by 0x026EA487 & 0x026EABFD
        constexpr uintptr_t kIsBumpHostileInZone       = 0x00C1E520ull; // (const CPed* bumped, const CEntity* bumper) -> u8; direct [bumper_csz+0x1A]&2 tight-crowd bump tolerance (5 callers)
        constexpr uintptr_t kCanPedAgitateOnVehBrush   = 0x040FA440ull; // (const CEntity* collider, const CEntity* veh) -> u8; direct [player_csz+0x1A]&2 brush-past gate (0x040FA50D)
        constexpr uintptr_t kBumpAbortSzBit38RetSite   = 0x03016D4Aull; // return site of 0x03016D45 -> 0x04F68BD0(..., 0x38) bump/proximity reaction abort
        constexpr uintptr_t kIsScopeBlockedByFocus     = 0x040FB720ull; // (const u8* sub10a8) -> u8; returns 1 when [foc10b8+0xE32] or 0x15E blocks R3/MMB scoped-aim entry while aimed at an NPC
        constexpr uintptr_t kPlayerInteractiveFocusUpdate = 0x01A29590ull; // (u8* foc) -> void; 0x01A29B6C/86 writes [sub10a8+0xC9C]=2 and [sub10a8+0xCB1]|=0x40 on story-ped 0x3F prompts
        constexpr uintptr_t kPlayerAimControllerUpdate = 0x0089E410ull; // (u8* sub10a8) -> void; processes LT/L2/RMB (+0xCB3&6 -> +0xCB2&0x30) & R3/MMB (+0xCB3&1 -> +0xCB2&4) ADS entry
        constexpr uintptr_t kPlayerAimControllerPostUpdate = 0x00D52010ull; // (u8* sub10a8) -> void; 0x00D5228D sets [sub10a8+0xCB3]|=0x80 & [+0xCB1]|=0x08 during story dialogue
        constexpr uintptr_t kEvalTargetExt12WeaponGate = 0x04333C10ull; // (const CPed* attacker, const CEntity* target) -> u32 (1 = ok, 6/8 = story extension 0x12 weapon/ADS block)
        constexpr uintptr_t kEvalReticleTargetWeaponGate = 0x04334350ull; // (const CPed* attacker, const void* targ, const void* weap) -> u32 (1 = ok, 0x19/0x1A = greyed-out friendly/story reticle & Aim/R3 ADS block)
        constexpr uintptr_t kIsFriendlyOrStoryTargetGate = 0x043345E0ull; // (const CPed* attacker, const void* target, const void* weap, u8 use_targ) -> u8 (1 = friendly/story ped under crosshair -> 0x1A grey reticle)
        constexpr uintptr_t kCanPedUseInteriorWeapTag  = 0x00DBE3F0ull; // CEntity::HasTag(weapon CObject*, uint32_t tag_hash) -> u8 (1 = has 0x5AF0AE77 / 0x6FB18363 interior-restriction tag)
        constexpr uintptr_t kThrowableEquippedEval     = 0x036B6ED0ull; // CActionCondition::Evaluate(this, ctx[ped]) for equipped throwables -> 1 ok / reason code
        constexpr uintptr_t kThrowableAimThrowEval     = 0x036B7810ull; // (ctx[ped]) aim-throw / quick-throw gate -> 1 ok / reason code (0x13E = interior stance/task block)
        constexpr uintptr_t kPedInRestrictedZone       = 0x04F3EB50ull; // (CPed*) -> u8; SafeZone comp +0x1080 vs restriction mask (0x1B1 gate)
        constexpr uintptr_t kFindPedPlantedStickyTask  = 0x00D2E5C0ull; // (u8 ent_type, u32 ecs_id) -> CTaskPlantedProjectiles* (CTask 0x12A, TLS-free)
        constexpr uintptr_t kGetPlantedStickySlotPtr   = 0x02B4C790ull; // (const void* task_12a) -> uint8_t* slot ([slot + 0x238] = planted bomb CObject*)
        constexpr uintptr_t kGetPlantedStickySlotIdx   = 0x02B4C7B0ull; // (const void* task_12a, u8 flag) -> i32 (>= 0 when a planted sticky bomb is active)
        constexpr uintptr_t kCanPedDetonatePlantedTask = 0x02B4BC30ull; // (void* task_12a, const CPed*) -> u8; shared gate for DETONATE [E] slot-32 (0x0369D210) & CTask 0x12A tick (0x00CEAD00)
        constexpr uintptr_t kCanPedTriggerPlantedObj   = 0x03045BC0ull; // (const CPed*, void* bomb_obj, u8 skip_hand) -> u32 (1 = allowed; 0x38/0x37/0x35/0x5D..0xB8 = interior/SafeZone blocks)
        constexpr uintptr_t kCanLocalRemoteTrigger     = 0x04F3E8F0ull; // () -> u8; local-ped remote sticky trigger gate (SafeZone + reset flags +0x7E/+0x10A + CTask 0x162 [+0x51E]&0x20)
        constexpr uintptr_t kHasPedBlockingDmgTask     = 0x04F474E0ull; // (u32 ecs_id, u8 tree_120) -> u8; non-zero when ped is in ragdoll/incap/arrested task 0x8B (checked at 0x04F3E90D)
        constexpr uintptr_t kIsPedHoldingIndoorBanWeap = 0x036ABEC0ull; // (const CPed*) -> u8; 1 = held weapon lacks +0x351&0x80 indoor flag (blocks interior stance-5 CActionCondition 0x036ABDD0)
        constexpr uintptr_t kPedIsOutdoors             = 0x04EDD090ull; // (CPed*, u8 1, u8 1) -> u8 'under open sky'; gates the aim-throw action set vs indoor actions
        constexpr uintptr_t kActionCondVtblSlot0       = 0x0203FDE0ull; // CActionCondition vtable [+0x00] (dtor) signature used to enumerate all condition vtables
        constexpr uintptr_t kActionCondVtblSlot1       = 0x052E2040ull; // CActionCondition vtable [+0x08] signature
        constexpr size_t    kActionCondEvaluateSlot    = 8;             // vtable index of Evaluate(this, ctx[ped]) -> 1 ok / reason code
    } // namespace combat_story

    // Native Gore Pipeline & Limb Dismemberment
    namespace gore {
        constexpr uintptr_t kGoreMgrPtr                = 0x0AB56D88ull;
        constexpr uintptr_t kGetRagdollComp            = 0x050F21C0ull;
        constexpr uintptr_t kSetRagdollState           = 0x01FD8600ull;
        constexpr uintptr_t kGoreReqCtor               = 0x01BFC6F0ull;
        constexpr uintptr_t kGoreReqSetBit             = 0x01B77B50ull;
        constexpr uintptr_t kApplyGoreReq              = 0x033A8E00ull;
        constexpr uintptr_t kGoreHeadTagGateSite       = 0x033A9110ull; // 6B jne 0x033A93C2 (0F 85 AC 02 00 00) gating head decapitation on tag 0x378AD10C / no_gore_head
        constexpr uintptr_t kGoreOutfitNoGoreTagSite   = 0x033A97CCull;
        constexpr uintptr_t kGoreLimbHandler           = 0x026D4660ull;
        constexpr uintptr_t kAmputateJoint             = 0x01C2B830ull;
        constexpr uintptr_t kAmputateLimbMesh          = 0x01C2BA20ull;
        constexpr uintptr_t kAmputateMeshAsyncSite     = 0x01C2BB66ull;
        constexpr uintptr_t kAmputateMeshDirectSite    = 0x01C2BBA7ull;
        constexpr uintptr_t kLimbHideApplierSite       = 0x02037209ull;
    } // namespace gore

    // Ped Mobile Phone Inventory, Hand Attachment & CTaskMobilePhone
    namespace ped_phone {
        constexpr uintptr_t kGetPedInventory           = 0x04F02DE0ull;
        constexpr uintptr_t kGetInventorySlot          = 0x04F02E30ull;
        constexpr uintptr_t kGetSlotObjectCount        = 0x05264D00ull;
        constexpr uintptr_t kGetSlotObjectAt           = 0x05264C40ull;
        constexpr uintptr_t kGetPhoneObjectComp        = 0x018E6D10ull;
        constexpr uintptr_t kGetPropObjectComp         = 0x053C0100ull; // (u32 ecs_id_type_80000) -> u8* ([+0x18] = attached 3D CObject*, verified at 0x02961EA8)
        constexpr uintptr_t kGetActivePhoneTask        = 0x05245A70ull;
        constexpr uintptr_t kTaskUseMobilePhoneImpl    = 0x04C22140ull;
        constexpr uintptr_t kGiveMobilePhoneTask       = 0x00D93A80ull;
        constexpr uintptr_t kInitPhoneTaskReq          = 0x00D92EB0ull;
        constexpr uintptr_t kInitPhoneTaskSub          = 0x024AEBC0ull;
        constexpr uintptr_t kSpawnMobilePhoneTask      = 0x018D9B60ull;
        constexpr uintptr_t kIsMobilePhoneCondition    = 0x052FEC90ull;
        constexpr uintptr_t kPhoneItemTableCount       = 0x0AB72EC0ull;
        constexpr uintptr_t kPhoneItemTablePtr         = 0x0AB72EB8ull;
        constexpr uintptr_t kPhoneHandReadSiteA        = 0x02961EB6ull;
        constexpr uintptr_t kPhoneHandReadSiteB        = 0x02962042ull;
        constexpr uintptr_t kGetPedScenarioTask        = 0x04F3E9A0ull; // (u32 ecs_id, u8 flag0, i32 tree_neg1) -> uint8_t* CTaskUseScenario* (0x04C2246B)
        constexpr uintptr_t kIsSeatedScenarioTask      = 0x052FEC40ull; // (u32 d0_flags, const void* scen_info_1e0, u8 a3) -> u8 (0 = seated/in-place phone subtask ok)
        constexpr uintptr_t kHasPhonePresetTag         = 0x01146370ull; // (u32 cond_hash_48, u32 tag_hash) -> u8 (tag 0x543652CE = ear phone call)
        constexpr uintptr_t kScorePhonePreset          = 0x018FD8F0ull; // (void* c_ped, u32 preset_hash, void* out_score144) -> u8 ([+0x80] = variant count; al = 0 on leaf presets)
        constexpr uintptr_t kGiveMobilePhoneSecondary  = 0x044ED2D0ull; // (void* c_ped, const void* req, const void* ctx26, u8 flag0, void** out_null) -> u8
        constexpr uintptr_t kFindPedMobilePhoneTask    = 0x00D6B730ull; // (u32 ecs_id, u8 primary_only, u8 secondary_only) -> u8* CTaskMobilePhone* (CTask 0x162 across +0x658 & +0x650)
        constexpr uintptr_t kInitPhoneTaskReqPreset    = 0x018D8D50ull; // (void* req, u32 preset_hash, u32 sub_mode) -> void* (0x00C13470 + [+0x38]=preset + [+0x7C]=sub_mode)
        constexpr uintptr_t kTryValidateAndSpawnPhone  = 0x018D9770ull; // (void* c_ped, void* req) -> void* (evaluates 0x00A2EF30 + 0x018D5C10 per-ped skeleton/gender/headgear & spawns if ok, setting req[0x53]=1)
        constexpr uintptr_t kGetPedSpeechComp1E        = 0x04E23BB0ull; // (u32 ecs_id) -> u8* TLS-free ECS comp 0x1E ([+0x11]&0x20 = vocal mute blocking 0x00F5C650 phone calls)
        constexpr uintptr_t kGameTimeMsPtr             = 0x0ABBEF40ull; // u32 fwTimer::sm_gameTime ms (used at 0x05765432 & 0x03070BF0 for [CTaskMobilePhone + 0x2E4] incoming-call ring delay)
        constexpr uintptr_t kInitScenarioSpeechOut     = 0x0093E000ull; // (void* out32) -> void (initializes 32-byte scenario/phone speech query struct)
        constexpr uintptr_t kPickScenarioSpeech        = 0x05426B00ull; // (const void* preset, const void* opt_sub, void* c_ped, void* out32) -> void ([out32+0x00] = the game phone speech_context_hash)
        constexpr uintptr_t kHasScenarioCondBit        = 0x052FECB0ull; // (u32 cond_hash, u32 bit) -> u8 (0x15=payphone/prop, 0x1F=mobile upper-body, 0x39=seated)
        constexpr uintptr_t kStartPedPhoneRingtone     = 0x0588C360ull; // (void* task_mobile_phone, void* c_ped) -> void (native 3D ped Ring_Loop via audPedPhoneAudioEntity)
        constexpr uintptr_t kGetPedPhoneAudioEnt       = 0x01B97DC0ull; // (void* c_ped) -> u8* audPedPhoneAudioEntity ([+0xB4] = ringing state)
    } // namespace ped_phone

} // namespace rva

// ------------------------------------------------------------------------------------------------
// 3. Base Image Discovery & Bounds Helpers
// ------------------------------------------------------------------------------------------------
uint8_t*  game_base();
uintptr_t game_base_addr();
bool      readable_mem(uintptr_t addr, size_t len);

inline bool is_in_game_image(uintptr_t base, uintptr_t addr) {
    return base != 0 && addr >= base && addr < (base + profile::kImageSize);
}

// ------------------------------------------------------------------------------------------------
// 4. Unified Hook, Trampoline, IAT-Swap & Memory-Patch Primitives
// ------------------------------------------------------------------------------------------------
namespace hooks {

    uint8_t* alloc_exec_page(size_t bytes = 0x1000);
    uint8_t* alloc_near_exec_page(uint8_t* where, size_t bytes = 0x1000);
    void     write_abs_jmp14(uint8_t* at, const void* to);

    // Safe VirtualProtect + memcpy + FlushInstructionCache
    bool write_code_bytes(void* dst, const void* src, size_t len);

    // Atomic 8-byte aligned 5-byte rel32 patch (preserves bytes 5..7)
    bool write_code_atomic5(uint8_t* dst, const uint8_t bytes5[5]);

    // Safe IAT pointer swap (PAGE_READWRITE)
    bool swap_iat_ptr(void** slot, void* replacement, void** orig_out = nullptr);

    // 14..19B full-instruction overwrite with 14-byte absolute jump (`FF 25 00 00 00 00 <u64>`) + `pad_byte`
    bool install_abs_detour(uint8_t* target, const uint8_t* expected, size_t stolen_len,
                            uint8_t* tramp_slot, const void* detour,
                            uint8_t* saved_out, void** orig_out, uint8_t pad_byte = 0x90);

    // 5..10B relative `E9 rel32` detour via a near-page stub (`tramp` at `page + off`, `stub` at `page + off + 32`)
    bool install_rel_detour(uint8_t* target, const uint8_t* expected, size_t verify_len, size_t stolen_len,
                            uint8_t* near_page, size_t off, const void* detour,
                            uint8_t* saved_out, void** orig_out, bool atomic5 = false);

    void restore_detour(uint8_t*& target, const uint8_t* saved, size_t len, bool atomic5 = false);

} // namespace hooks

// ------------------------------------------------------------------------------------------------
// 5. Lock-Free Cached Engine Function & Global Table (Validated ONCE at Init!)
// ------------------------------------------------------------------------------------------------
struct WainkTaskReq {
    void*    target_ent;
    uint32_t flags8;
    uint32_t flagsC;
};

struct Api {
    uintptr_t base = 0;

    // Radio / Audio
    using StationOfFn       = uintptr_t(__fastcall*)(uint32_t* out_station, const uint64_t* raw_ent2);
    using ChangeEntRadioFn  = void(__fastcall*)(const uint64_t* raw_ent2, const char* name, uint32_t hash);
    using GetVehAudioFn     = void*(__fastcall*)(void* c_ent);
    using TuneVehAudioFn    = void(__fastcall*)(void* radio_aud, const void* cmd, uint64_t zero);
    using GetEmitterRefFn   = uint8_t(__fastcall*)(void* c_ent, void* em_ref_16);
    using GetEmitterStFn    = void(__fastcall*)(void* out_cmd, const void* em_ref_16);
    using TuneEmitterFn     = void(__fastcall*)(const void* em_ref_16, const void* cmd);
    using ShakePadAudioFn   = void(__fastcall*)(int dur_ms, float strength);
    using IsValidIoDevFn    = uint8_t(__fastcall*)(uint32_t dev_id);
    using GetIoDevByIdxFn   = void*(__fastcall*)(uint32_t dev_id);
    using DynCastIoPadFn    = void*(__fastcall*)(void* io_dev);
    using GetSysTimeMsFn    = uint32_t(__fastcall*)();

    const uint8_t*   p_aud_paused     = nullptr;
    uint8_t*         p_ccontrol       = nullptr;
    const float*     p_vib_strength   = nullptr;
    StationOfFn      station_of       = nullptr;
    ChangeEntRadioFn change_ent_radio = nullptr;
    GetVehAudioFn    get_veh_audio    = nullptr;
    GetVehAudioFn    get_radio_ro     = nullptr; // prologue-verified read-only lookup (never allocates)
    TuneVehAudioFn   tune_veh_audio   = nullptr;
    GetEmitterRefFn  get_emitter_ref  = nullptr;
    GetEmitterStFn   get_emitter_st   = nullptr;
    TuneEmitterFn    tune_emitter     = nullptr;
    ShakePadAudioFn  shake_pad_from_audio = nullptr; // prologue-verified
    IsValidIoDevFn   is_valid_io_dev  = nullptr;
    GetIoDevByIdxFn  get_io_dev_by_idx= nullptr;
    DynCastIoPadFn   dyn_cast_iopad   = nullptr;
    GetSysTimeMsFn   get_sys_time_ms  = nullptr;

    // UI / WAiNK / Input
    using FindActiveCompFn = void*(__fastcall*)(void* mgr, uint32_t hash);
    using GetUiCompFn      = void*(__fastcall*)(void* mgr, uint32_t hash);
    using IsUiCompOpenFn   = uint8_t(__fastcall*)(void* comp);
    using IsUiScreenActiveFn = uint8_t(__fastcall*)(void* mgr, uint32_t hash);
    using IsAnyWainkOpenFn = uint8_t(__fastcall*)();
    using IsExpandedRadarOpenFn = uint8_t(__fastcall*)(uint8_t check_d8);
    using GetMobilePhoneTaskFn = uint8_t*(__fastcall*)(const void* c_ped);
    using StartWaink3pFn   = void(__fastcall*)(const WainkTaskReq* req);
    using EnableCtrlFn     = void(__fastcall*)(int pad_idx, uint32_t action_hash, uint8_t enable_rel);
    using ResolvePromptFn  = void*(__fastcall*)(int prompt_id);
    using PromptEnableRawFn= void(__fastcall*)(void* c_prompt);
    using PromptSetRawStrFn= void(__fastcall*)(void* c_prompt, const char* utf8);
    using UiMutexFn        = void(__fastcall*)(void* mtx);

    void* const*     p_ui_sys_mgr     = nullptr;
    void* const*     p_task_ctrl      = nullptr;
    void*            ui_prompt_mutex  = nullptr;
    FindActiveCompFn find_active_comp = nullptr;
    GetUiCompFn      get_ui_comp      = nullptr;
    IsUiCompOpenFn   is_ui_comp_open  = nullptr;
    IsUiScreenActiveFn is_ui_screen_active = nullptr; // prologue-verified
    IsAnyWainkOpenFn is_any_waink_open= nullptr;
    IsExpandedRadarOpenFn is_expanded_radar_open = nullptr; // prologue-verified
    GetMobilePhoneTaskFn get_mobile_phone_task = nullptr; // prologue-verified
    StartWaink3pFn   start_waink_3p   = nullptr; // prologue-verified
    EnableCtrlFn     enable_ctrl      = nullptr;
    ResolvePromptFn  resolve_prompt   = nullptr; // prologue-verified
    PromptEnableRawFn prompt_enable_raw = nullptr; // prologue-verified
    PromptSetRawStrFn prompt_set_raw_str = nullptr; // prologue-verified
    UiMutexFn        ui_prompt_lock   = nullptr;
    UiMutexFn        ui_prompt_unlock = nullptr;

    // Core ECS / World / Physics / Scenarios
    using ResolveEntityFn  = uint8_t*(__fastcall*)(const uint64_t* raw_ent2);
    using CreateCompFn     = void*(__fastcall*)(void* mgr, void* c_ent, uint32_t idx, uint32_t type,
                                                uint8_t a5, uint8_t a6, uint8_t a7, uint8_t a8, uint32_t a9);
    using SectorToWorldFn  = void(__fastcall*)(const void* in_sec16, float* out_world4);
    using QueueEntDeleteFn = uint8_t(__fastcall*)(uint8_t* c_ent);
    using BoneIdxByIdFn    = bool(__fastcall*)(uintptr_t skel, uint32_t hash, int* out_idx);
    using IsDoorCompFn     = uint8_t(__fastcall*)(uint32_t ecs_id);
    using GetObjExtFn      = uint8_t*(__fastcall*)(uint32_t ecs_id);
    using FindTagExtFn     = void*(__fastcall*)(void* ext_list, uint32_t tag_hash);
    using GetPhysInstFn    = uint8_t*(__fastcall*)(void* c_ent);
    using GetAudColFn      = const uint8_t*(__fastcall*)(void* c_ent, int32_t part);
    using FindScenariosFn  = int(__fastcall*)(void* mgr, const float* pos4, const float* rad4,
                                              uint8_t** out_pts, uint32_t max_pts, uint32_t flags, uint8_t flag_b);
    using GetScenEntFn     = uint8_t*(__fastcall*)(uint8_t mode, void* ptr);
    using GetScenHashFn    = uint32_t(__fastcall*)(void* info_mgr, uint16_t type_idx);
    using WorldEntCbFn     = uint8_t(__fastcall*)(uint8_t* c_ent, void* user_ctx);
    using ForAllWorldEntFn = void(__fastcall*)(void* query_vol96, WorldEntCbFn cb, void* user_ctx, uint32_t vol_flags,
                                               void* world_rep_root, uint32_t a6, uint32_t a7, uint32_t a8, uint32_t a9);
    using GetModelPhArchFn = const uint8_t*(__fastcall*)(const void* model_info);
    using GetEntityPhBoundFn = const uint8_t*(__fastcall*)(const void* c_ent);
    using GetFwStoreSlotFn = uint8_t*(__fastcall*)(void* fw_store, uint32_t slot_idx);
    using HashStrDomainFn  = uint32_t(__fastcall*)(uint32_t domain, const char* str);
    using EntityHasTagFn   = uint8_t(__fastcall*)(const void* c_ent, uint32_t tag_hash);
    using PromoteEntityFn  = uint8_t(__fastcall*)(void* c_ent, uint8_t flags);
    using EntityToGuidFn   = void(__fastcall*)(void* c_ent, void* out_ent16, uint32_t mode);
    using LookupModelKeyFn = const uint8_t*(__fastcall*)(uint32_t model_idx);

    uint8_t* const*       p_local_ped       = nullptr;
    const uint8_t* const* p_ped_pool        = nullptr;
    const uint8_t* const* p_obj_pool        = nullptr;
    const uint8_t* const* p_dummy_obj_pool  = nullptr;
    const uint8_t* const* p_building_pool   = nullptr;
    void*                 world_rep_root    = nullptr;
    void* const*          p_comp_mgr        = nullptr;
    const uint8_t* const* p_ph_mat_mgr      = nullptr; // xref-verified
    bool                  has_obj_inline_ph = false;   // 0x04FEBB80 prologue-verified
    void* const*          p_scen_mgr        = nullptr;
    void* const*          p_scen_info_mgr   = nullptr;
    void*                 phys_arch_store1  = nullptr;
    void*                 phys_arch_store2  = nullptr;
    void*                 phys_arch_store3  = nullptr;

    ResolveEntityFn  resolve_entity    = nullptr;
    CreateCompFn     create_comp       = nullptr; // prologue-verified
    SectorToWorldFn  sector_to_world   = nullptr;
    QueueEntDeleteFn queue_ent_delete  = nullptr;
    BoneIdxByIdFn    bone_idx_by_id    = nullptr;
    IsDoorCompFn     is_door_comp      = nullptr; // prologue-verified
    GetObjExtFn      get_obj_ext       = nullptr;
    FindTagExtFn     find_tag_ext      = nullptr;
    GetPhysInstFn    get_phys_inst     = nullptr; // prologue-verified
    GetAudColFn      get_aud_col       = nullptr; // prologue-verified
    FindScenariosFn  find_scenarios    = nullptr; // prologue-verified
    GetScenEntFn     get_scen_ent      = nullptr; // prologue-verified
    GetScenHashFn    get_scen_hash     = nullptr; // prologue-verified
    ForAllWorldEntFn for_all_world_ent = nullptr; // prologue-verified
    GetModelPhArchFn get_model_ph_arch = nullptr; // prologue-verified
    GetEntityPhBoundFn get_entity_ph_bound = nullptr; // prologue-verified
    GetFwStoreSlotFn get_fw_store_slot = nullptr; // prologue-verified
    HashStrDomainFn  hash_str_domain   = nullptr; // prologue-verified
    EntityHasTagFn   entity_has_tag    = nullptr; // prologue-verified
    PromoteEntityFn  promote_entity    = nullptr; // prologue-verified
    EntityToGuidFn   entity_to_guid    = nullptr; // prologue-verified
    LookupModelKeyFn lookup_model_key  = nullptr; // prologue-verified

    // SafeZone / Combat / Story-Character Components
    using GetEcsU64Fn          = uint64_t(__fastcall*)(uint32_t ecs_id);
    using GetEcsPtrFn          = uint8_t*(__fastcall*)(uint32_t ecs_id);
    using IsEcsBoolFn          = uint8_t(__fastcall*)(uint32_t ecs_id);
    using EnablePedWeapsFn     = void(__fastcall*)(const void* ped_handle, uint32_t enable);
    using UnlockHealthDataFn   = void(__fastcall*)(uint8_t* comp20, uint8_t* hcomp, uint8_t invuln_lock);
    using IsPedAliveFn         = uint8_t(__fastcall*)(uint8_t* health_comp);
    using GetPersRecordFn      = uint8_t*(__fastcall*)(uint32_t pers_handle);
    using FindPlantedStickyTaskFn = void*(__fastcall*)(uint8_t ent_type, uint32_t ecs_id);
    using GetPlantedStickySlotPtrFn = uint8_t*(__fastcall*)(const void* task_12a);
    using GetPlantedStickySlotIdxFn = int32_t(__fastcall*)(const void* task_12a, uint8_t flag);
    using HasBlockingDmgTaskFn    = uint8_t(__fastcall*)(uint32_t ecs_id, uint8_t tree_120);

    uint8_t* const*    p_weap_restrict_mgr   = nullptr;
    GetEcsU64Fn        get_entity_rec        = nullptr;
    GetEcsU64Fn        get_weap_flags        = nullptr;
    GetEcsPtrFn        get_weap_mgr_comp43   = nullptr; // prologue-verified
    GetEcsU64Fn        get_dmg_flags         = nullptr;
    GetEcsU64Fn        get_reset_flags       = nullptr;
    GetEcsU64Fn        get_comp_4a           = nullptr;
    GetEcsU64Fn        get_comp_2a           = nullptr;
    GetEcsU64Fn        get_comp_4b           = nullptr;
    EnablePedWeapsFn   enable_ped_weaps      = nullptr;
    GetEcsU64Fn        get_task_cfg          = nullptr;
    GetEcsU64Fn        get_pers_comp         = nullptr;
    GetEcsU64Fn        get_ped_dmg_proof     = nullptr;
    GetEcsU64Fn        get_ent_proof         = nullptr;
    IsEcsBoolFn        is_ped_incap_state    = nullptr;
    IsEcsBoolFn        is_ped_dead_state     = nullptr;
    IsEcsBoolFn        get_ped_health_state  = nullptr;
    GetEcsU64Fn        get_invinc_comp17     = nullptr;
    GetEcsPtrFn        get_gore_comp15       = nullptr;
    GetEcsPtrFn        get_gore_comp15_verif = nullptr; // prologue-verified
    UnlockHealthDataFn unlock_health_ceiling = nullptr; // prologue-verified
    GetEcsPtrFn        get_health_comp_alt   = nullptr;
    IsPedAliveFn       is_ped_alive          = nullptr;
    GetEcsPtrFn        get_pers_ext          = nullptr;
    GetEcsPtrFn        get_pers_comp_2b      = nullptr;
    GetEcsPtrFn        get_script_ext        = nullptr;
    GetPersRecordFn    get_pers_rec          = nullptr;
    FindPlantedStickyTaskFn   find_planted_sticky_task    = nullptr; // prologue-verified
    GetPlantedStickySlotPtrFn get_planted_sticky_slot_ptr = nullptr; // prologue-verified
    GetPlantedStickySlotIdxFn get_planted_sticky_slot_idx = nullptr; // prologue-verified
    HasBlockingDmgTaskFn      has_blocking_dmg_task       = nullptr; // prologue-verified

    // Gore & Ragdoll
    using SetRagdollStateFn = void(__fastcall*)(void* rcomp, uint32_t state);
    using GoreReqCtorFn     = void*(__fastcall*)(void* req);
    using GoreReqSetBitFn   = void(__fastcall*)(void* req, uint32_t limb_id);
    using ApplyGoreReqFn    = uint8_t(__fastcall*)(void* gore_mgr, void* req);

    void* const*      p_gore_mgr        = nullptr;
    GetEcsPtrFn       get_ragdoll_comp  = nullptr;
    SetRagdollStateFn set_ragdoll_state = nullptr; // prologue-verified
    GoreReqCtorFn     gore_req_ctor     = nullptr; // prologue-verified
    GoreReqSetBitFn   gore_req_set_bit  = nullptr; // prologue-verified
    ApplyGoreReqFn    apply_gore_req    = nullptr; // prologue-verified

    // Ped Mobile Phone Inventory & CTaskMobilePhone
    using GetInvSlotFn         = uint8_t*(__fastcall*)(void* inv, uint32_t slot_idx);
    using GetSlotObjCntFn      = int(__fastcall*)(void* arr);
    using GetSlotObjAtFn       = uint8_t*(__fastcall*)(void* arr, int idx);
    using GetActivePhoneTaskFn = void*(__fastcall*)(void* c_ped);
    using TaskUsePhoneFn       = void(__fastcall*)(const void* ped_handle, int mode, float dur, uint8_t force, const char* ring, uint8_t flg);
    using GivePhoneTaskFn      = void*(__fastcall*)(void* c_ped, void* req);
    using InitPhoneReqFn       = void*(__fastcall*)(void* req, int mode, uint32_t kind);
    using InitPhoneSubFn       = void*(__fastcall*)(void* sub, uint8_t force);
    using IsMobileCondFn       = uint8_t(__fastcall*)(uint32_t cond_hash);
    using SpawnPhoneTaskFn     = void*(__fastcall*)(void* c_ped, void* req, uint8_t force_a, uint8_t force_b);
    using GetPedScenTaskFn     = uint8_t*(__fastcall*)(uint32_t ecs_id, uint8_t flag0, int32_t tree_idx);
    using IsSeatedScenTaskFn   = uint8_t(__fastcall*)(uint32_t d0_flags, const void* scen_info, uint8_t a3);
    using HasPhonePresetTagFn  = uint8_t(__fastcall*)(uint32_t cond_hash, uint32_t tag_hash);
    using ScorePhonePresetFn   = uint8_t(__fastcall*)(void* c_ped, uint32_t preset_hash, void* out_score144);
    using GivePhoneSecTaskFn   = uint8_t(__fastcall*)(void* c_ped, const void* req, const void* ctx26, uint8_t flag0, void** out_null);
    using FindPedPhoneTaskFn   = uint8_t*(__fastcall*)(uint32_t ecs_id, uint8_t primary_only, uint8_t secondary_only);
    using InitPhoneReqPresetFn = void*(__fastcall*)(void* req, uint32_t preset_hash, uint32_t sub_mode);
    using TryValidateSpawnPhoneFn = void*(__fastcall*)(void* c_ped, void* req);
    using InitScenSpeechOutFn  = void(__fastcall*)(void* out32);
    using PickScenarioSpeechFn = void(__fastcall*)(const void* preset, const void* opt_sub, void* c_ped, void* out32);
    using HasScenCondBitFn     = uint8_t(__fastcall*)(uint32_t cond_hash, uint32_t bit);
    using StartPedRingtoneFn   = void(__fastcall*)(void* task_mobile_phone, void* c_ped);
    using GetPedPhoneAudEntFn  = uint8_t*(__fastcall*)(void* c_ped);

    const uint16_t*      p_phone_item_cnt      = nullptr;
    const uintptr_t*     p_phone_item_tab      = nullptr;
    GetEcsPtrFn          get_ped_inv           = nullptr; // prologue-verified
    GetInvSlotFn         get_inv_slot          = nullptr; // prologue-verified
    GetSlotObjCntFn      get_slot_obj_cnt      = nullptr; // prologue-verified
    GetSlotObjAtFn       get_slot_obj_at       = nullptr; // prologue-verified
    GetEcsPtrFn          get_phone_obj_comp    = nullptr; // prologue-verified
    GetEcsPtrFn          get_prop_obj_comp     = nullptr; // prologue-verified
    GetActivePhoneTaskFn get_active_phone_task = nullptr; // prologue-verified
    TaskUsePhoneFn       task_use_phone        = nullptr; // prologue-verified
    GivePhoneTaskFn      give_phone_task       = nullptr; // prologue-verified
    InitPhoneReqFn       init_phone_req        = nullptr; // prologue-verified
    InitPhoneSubFn       init_phone_sub        = nullptr; // prologue-verified
    IsMobileCondFn       is_mobile_cond        = nullptr; // prologue-verified
    SpawnPhoneTaskFn     spawn_phone_task      = nullptr; // prologue-verified
    GetPedScenTaskFn     get_ped_scen_task     = nullptr; // prologue-verified
    IsSeatedScenTaskFn   is_seated_scen_task   = nullptr; // prologue-verified
    HasPhonePresetTagFn  has_phone_preset_tag  = nullptr; // prologue-verified
    ScorePhonePresetFn   score_phone_preset    = nullptr; // prologue-verified
    GivePhoneSecTaskFn   give_phone_sec_task   = nullptr; // prologue-verified
    FindPedPhoneTaskFn   find_ped_phone_task   = nullptr; // prologue-verified
    InitPhoneReqPresetFn init_phone_req_preset = nullptr; // prologue-verified
    TryValidateSpawnPhoneFn try_validate_spawn_phone = nullptr; // prologue-verified
    GetEcsPtrFn          get_speech_comp_1e    = nullptr; // prologue-verified
    const uint32_t*      p_game_time_ms        = nullptr; // fwTimer::sm_gameTime ms (0x0ABBEF40)
    InitScenSpeechOutFn  init_scen_speech_out  = nullptr; // prologue-verified
    PickScenarioSpeechFn pick_scen_speech      = nullptr; // prologue-verified
    HasScenCondBitFn     has_scen_cond_bit     = nullptr; // prologue-verified
    StartPedRingtoneFn   start_ped_ringtone    = nullptr; // prologue-verified
    GetPedPhoneAudEntFn  get_ped_phone_aud_ent = nullptr; // prologue-verified
};

// Returns cached, prologue-verified engine API table (initializes once when game_base() is ready).
const Api& api();

// Convenience entity station query (used by main.cpp, song_hook.cpp, and ihack.cpp)
uint32_t query_entity_station_hash(const uint64_t raw_ent[2]);

// True while the game's native audio engine reports the Pause Menu / Pause Map / Frontend pause state active (0x07593E8B).
bool is_audio_engine_paused();

// True ONLY while the game's native circular Radio Wheel UI screen (0x1A3D21D8 / 0xE7298C29) is actively open and visible on screen
// (excludes pre-open hold delay st70==1 and closing transition st70==8).
bool is_radio_wheel_ui_open();

// Drives the game's native audio-to-controller dual-motor haptics (CControl::ShakePadFromAudio 0x02234860),
// automatically respecting in-game Vibration & Haptics Strength ([0x06848190]) and CanShakePad (0x02233CD0).
void shake_pad_from_audio_safe(int dur_ms, float strength);

// Hardware + engine controller vibration bridge:
// - Keeps CControl::TickRumble (0x00C15E10) & CanShakePad (0x02233CD0) active on the physical ioPad even when
//   Vodka's mnk.rs virtual KBM device owns [CControl + 0x3844] or when inside a SafeZone ([CControl + 0x25C] *= 0.8f decay).
// - Forwards the game's exact final mixed dual-motor floats ([ioPad + 0x494] low / [ioPad + 0x490] high) on a non-blocking
//   worker directly to XInputSetState (xusb22.sys) when SDL3's WGI backend drops rumble on Xbox Wireless Adapter.
void    rumble_bridge_init(LogFn log = nullptr);
void    rumble_bridge_shutdown();
void    rumble_bridge_set_paused(bool paused);
uint8_t on_can_shake_pad_hook(void* c_ctrl, const void* effect, uint8_t(__fastcall* orig_fn)(void*, const void*));
void    on_tick_rumble_hook(void(__fastcall* orig_fn)());
void    on_tick_player_pad_rumble_hook(void* player_rumble, void(__fastcall* orig_fn)(void*));
void    on_iopad_update_hook(void* io_pad, void(__fastcall* orig_fn)(void*));

// Sets a raw UTF-8 string directly on a native CPrompt (0x022DB830 + 0x056C66E0 under UI mutex 0x0AAD44E0)
// and configures handheld-camera / CControl-bypass flags so the prompt renders cleanly while WAiNK or the Radio Wheel is active.
bool set_prompt_raw_text_safe(int prompt_id, const char* utf8, bool hold_ring_attr = true);

// Updates the native CPrompt circular hold-ring progress [0..1] directly on its mode object (+0xC40 / +0xC08)
// so the bottom-right hold ring fills smoothly even when WAiNK disables gameplay CControl actions.
bool sync_prompt_hold_progress_safe(int prompt_id, float progress_01, bool actively_holding);

// Reads live CPrompt diagnostic state (suppression code +0xBD8, attributes +0xC0, vis/dirty +0x124, sort order +0xBF8).
bool query_prompt_diag_safe(int prompt_id, uint32_t* out_bd8, uint64_t* out_c0, uint8_t* out_124, int32_t* out_bf8);

// ------------------------------------------------------------------------------------------------
// 6. Centralized Memory Patch Suites (SafeZone, Story Combat, Interior Holster, Gore, Phone Hand)
// ------------------------------------------------------------------------------------------------
namespace patches {

    void        install_safezone_patches(LogFn log = nullptr);
    void        uninstall_safezone_patches();
    void        set_interior_holster_patches_enabled(bool enable);
    void        set_waypoint_hud_suspend(bool suspend);          // revert waypoint-cursor-breaking patches while Hold-D-Pad-Down HUD is open
    void        set_throwable_held_patches_enabled(bool enable); // 0x00FBAB18 / 0x03B16778, only while a throwable is held
    void        set_planted_sticky_patches_enabled(bool enable); // 0x00D2E452 / 0x00D2E357 remote-detonator gates while sticky is held or planted

    // Live diagnostic group bisection (Ctrl+F8)
    const char* safezone_diag_mode_name(int mode);
    void        apply_safezone_diag_mode(int mode, LogFn log = nullptr);

    // Scoped transient patches for limb dismemberment & phone-hand forcing
    bool        gore_window_open(uint32_t upper_bone_hash, unsigned long long now_ms, unsigned long long dur_ms);
    void        gore_window_close(LogFn log = nullptr,
                                  const long gore_counts[3] = nullptr,
                                  const long gore_bcounts[3] = nullptr);
    bool        is_gore_window_open();
    bool        gore_window_expired(unsigned long long now_ms);

    bool        set_outfit_no_gore_tag_bypass(bool enable, unsigned long* saved_prot_inout);
    void        set_right_hand_phone_patch(bool on);

} // namespace patches

// ------------------------------------------------------------------------------------------------
// 7. Centralized Raw 64-Bit Script Native Hashes & Wrappers
// ------------------------------------------------------------------------------------------------
namespace natives {
    namespace hash {
        constexpr uint64_t kGetRadioTrackListDuration = 0xBD161DCEA2827A85ull; // AUDIO::_GET_RADIO_STATION_TRACK_LIST_DURATION
        constexpr uint64_t kLockRadioStation          = 0xFD2745E884486216ull; // AUDIO::LOCK_RADIO_STATION / UNLOCK
        constexpr uint64_t kSkipRadioForward          = 0x71D163DA92244226ull; // AUDIO::SKIP_RADIO_FORWARD
        constexpr uint64_t kSetEntityRadioVolume      = 0x3ABE57D595F9AD3Full; // AUDIO::_SET_ENTITY_RADIO_VOLUME
        constexpr uint64_t kSetEmitterRadioStation    = 0xBF04DDD5E14CFA08ull; // AUDIO::_SET_STATIC_EMITTER_RADIO_STATION
        constexpr uint64_t kGetEntityModelKey64       = 0x6DEF2C9A2589560Cull; // ENTITY::GET_ENTITY_MODEL (64-bit model key in legacyI)
        constexpr uint64_t kGetModelDimensions64      = 0x2FAB58182347222Aull; // MISC::GET_MODEL_DIMENSIONS (64-bit model key)
        constexpr uint64_t kIsObjectCarriable         = 0xBC363069F33018D4ull; // OBJECT::_IS_OBJECT_CARRIABLE
        constexpr uint64_t kApplyPedGoreDamageOverlay = 0x4D5D9DF525455468ull; // PED::_APPLY_PED_GORE_DAMAGE_OVERLAY
        constexpr uint64_t kUiPromptSetText           = 0xD1E3705136AD7FE8ull; // HUD::_UI_PROMPT_SET_TEXT
        constexpr uint64_t kUiPromptSetTextHash       = 0x62CFE87AB90C8339ull; // HUD::_UI_PROMPT_SET_TEXT (32-bit label hash)
        constexpr uint64_t kUiPromptSetHoldMode       = 0x97EAFF1094810C75ull; // HUD::_UI_PROMPT_SET_HOLD_MODE (int prompt, int duration_ms)
    } // namespace hash

#ifdef VH_API
    inline float get_radio_track_list_duration(uint32_t station_hash) {
        return vh::invoke<float>(hash::kGetRadioTrackListDuration, station_hash);
    }
    inline void set_radio_station_unlocked(uint32_t station_hash, BOOL unlocked) {
        vh::invoke<void>(hash::kLockRadioStation, station_hash, unlocked);
    }
    inline void skip_radio_forward() {
        vh::invoke<void>(hash::kSkipRadioForward);
    }
    inline void set_entity_radio_volume(Entity ent, float vol, BOOL flag = FALSE) {
        vh::invoke<void>(hash::kSetEntityRadioVolume, ent, vol, flag);
    }
    inline bool set_emitter_radio_station(Entity ent, uint32_t station_hash, BOOL flag = TRUE) {
        return vh::invoke<BOOL>(hash::kSetEmitterRadioStation, ent, static_cast<int>(station_hash), flag) != FALSE;
    }
    inline uint64_t get_entity_model_key(Entity ent) {
        return vh::invoke<uint64_t>(hash::kGetEntityModelKey64, ent);
    }
    inline void get_model_dimensions_64(uint64_t model_key, float min_out4[4], float max_out4[4]) {
        vh::invoke<void>(hash::kGetModelDimensions64, model_key, reinterpret_cast<Any>(min_out4), reinterpret_cast<Any>(max_out4));
    }
    inline bool is_object_carriable(Entity obj) {
        return vh::invoke<BOOL>(hash::kIsObjectCarriable, obj) != FALSE;
    }
    inline void apply_ped_gore_damage_overlay(Entity ped, int zone, float a, float b, float c) {
        vh::invoke<void>(hash::kApplyPedGoreDamageOverlay, ped, zone, a, b, c);
    }
    inline void ui_prompt_set_text(int prompt_id, const char* text) {
        vh::invoke<void>(hash::kUiPromptSetText, prompt_id, text);
    }
    inline void ui_prompt_set_text_hash(int prompt_id, uint32_t label_hash) {
        vh::invoke<void>(hash::kUiPromptSetTextHash, prompt_id, label_hash);
    }
    inline void ui_prompt_set_hold_mode(int prompt_id, int duration_ms) {
        vh::invoke<void>(hash::kUiPromptSetHoldMode, prompt_id, duration_ms);
    }
#endif

} // namespace natives

// ------------------------------------------------------------------------------------------------
// 8. Runner Overlay IPC Channel Registry
// ------------------------------------------------------------------------------------------------
namespace ipc {
    enum class ShmChannel : uint8_t {
        Bridge = 0,
        Input,
        Artist,
        WpList,
        Wp,
        Logo,
        Art,
    };
    const wchar_t* shm_name(ShmChannel ch);
} // namespace ipc

} // namespace fm::adapter
