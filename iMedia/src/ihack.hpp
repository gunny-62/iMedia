#pragma once

#include "types.h"
#include <cstdint>
#include <string>
#include <vector>

namespace fm {

using IHackLogFn = void(*)(const char* fmt, ...);

// Initialize iHack resources (generates/loads scanner music-note PNG icons via ViceHook).
void ihack_init(IHackLogFn log, const std::wstring& mod_dir);
void ihack_shutdown();

// Called when the user selects iHack from the native phone homescreen (or quick double-taps D-Pad Up).
void ihack_activate(bool from_phone);
void ihack_deactivate(bool close_phone = true);
bool ihack_is_active();
bool ihack_is_camera_open(uintptr_t game_base);
bool ihack_is_intercepting_waink();
bool ihack_wants_hold_up();
uint64_t ihack_ms_since_activate();
void ihack_set_detonation_seconds(uint32_t sec);
uint32_t ihack_get_detonation_seconds();
void ihack_set_phone_blast_type(uint32_t type); // 0=Heavy, 1=Tactical, 2=Compact, 3=Firework
uint32_t ihack_get_phone_blast_type();
void ihack_set_virus_mode(bool enabled);
bool ihack_get_virus_mode();
// 0 = none, 1 = small radio prop, 2 = hijacked vehicle stereo, 3 = store/shop (1..3 speakers), 4 = large club/bar PA (4+ speakers)
int ihack_active_speaker_profile();
float ihack_active_speaker_distance();
bool ihack_is_game_paused();
bool ihack_write_rgba_png(const std::wstring& path, int w, int h, const std::vector<uint8_t>& rgba);

// Handles quick double-press of D-Pad Up (0x0001) to toggle scanner mode, renders the Waink-style
// camera scanner HUD & 3D music markers, processes Hold RB/R1 hijack progression, and reports
// whether a hijacked world emitter/speaker/vehicle is currently within hearing range.
// `game_base` is find_game_base(), `ped` is PLAYER_PED_ID(), `phone_up` is native phone open state.
bool ihack_tick(uintptr_t game_base,
                Entity ped,
                bool in_veh,
                bool phone_up,
                bool block_quick_launch,
                uint16_t pad_buttons,
                double dt,
                uint64_t* out_hijacked_ent_lo,
                uint64_t* out_hijacked_ent_hi);

} // namespace fm
