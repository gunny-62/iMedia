// world_mix.hpp  --  Custom in the world's station picks (passing cars, shops, bars, parked cars).
//
// The game gives every station a genre and picks stations for others by genre: a driver's taste
// (game+0x195F6C0) or a place's weighted genre list (game+0x7AF4E0); drivers with no taste, and the
// "any station" hash (game+0x9C9040), draw a random wheel station whatever its genre. A station suits a
// taste (game+0x7AF9A0) if it has the same genre or a sub-genre of it. wheel_inject.cpp gives Custom
// the genre from radio.ini (world_genre); this file applies world_genre=none / any to the game's picks.
#pragma once

#include "radio_engine.hpp"

#include <cstdint>
#include <vector>

namespace fm {

// joaat("RADIO_GENRE_<name>"), case-insensitive.
uint32_t world_genre_hash(const char* name);

struct WorldEmitterInfo {
    uint64_t key = 0;
    uint64_t env_key = 0;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    bool has_pos = false;
    uint32_t orig_station = 0;
    uint64_t orig_station_ptr = 0;
    uint32_t active_station = 0;
    bool hijacked = false;
    uint64_t last_seen_ms = 0;
};

// What the mod does with the game's station picks for cars and places, from radio.ini:
//   world_genre=<a genre>  nothing: the game picks Custom by its genre (and at random, like any station)
//   world_genre=none       never: a pick that lands on Custom is picked again
//   world_genre=any        a share: picks landing on Custom are picked again, then share percent of the
//                          picks become Custom (a place that keeps asking keeps its answer)
// hooks: whether the mod may hook the game (wheel mode on). Hooks the game's three pickers when the
// mode needs them; safe to call again.
void world_mix_set_policy(LogFn log, const char* world_genre, int share, bool hooks);
void world_mix_set_custom_radio_active(bool active);
void world_mix_set_scanner_active(bool active);
void world_mix_set_emitter_hijacked(uint64_t key, bool hijacked);
void world_mix_set_interior_hijack(bool active);
void world_mix_set_player_pos(float x, float y, float z);
bool world_mix_is_emitter_hijacked(uint64_t key);
void world_mix_mute_emitter(uint64_t key, uint64_t duration_ms = 60000);
bool world_mix_is_emitter_muted(uint64_t key);
void world_mix_clear_hijacked_emitters();
std::vector<WorldEmitterInfo> world_mix_active_emitters(uint64_t max_age_ms = 2500);
bool world_mix_any_hijacked_emitter_active(uint64_t max_age_ms = 1200);
void world_mix_uninstall();

} // namespace fm
