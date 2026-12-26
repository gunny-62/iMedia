// game_audio.hpp  --  Custom heard through the game's own sound engine.
//
// With the copied station's songs kept (silence_clone=0), the game plays real songs on Custom: in the
// car, from portable speakers, anywhere. The game decodes every song through the Xbox audio chip's
// interface (xapu.dll, emulated by the runner): XApuEnqueueCommand(PROCESS) turns one Opus packet into
// 20 ms of PCM in the game's buffer, and XApuDequeueResult hands the finished result back. Some runners
// (vodka, LARP_AUDIO_ASYNC) decode on their own threads after the enqueue returns, so this module
// fingerprints each packet at enqueue time and changes the decoded sound only when the game dequeues it,
// which works whether the runner decodes synchronously or not. A stream whose packets
// belong to the song Custom is playing right now (found by packet fingerprints, research index
// custom-index.lsix, and the song's length, which the game reports per station) gets your music written
// over the decoded sound, before the game places it in the world. Distance, direction, walls, rooms and the
// car's own sound then come from the game, exactly as for its stations.
#pragma once

#include "radio_engine.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace fm {

// Loads the fingerprint index and wraps the decoder import. False (and logs why) if it can't.
bool game_audio_install(LogFn log, const std::wstring& index_path);
void game_audio_uninstall();
bool game_audio_installed();

// The stations whose current song length is checked (Custom's song must not match any of them).
size_t game_audio_station_count();
uint32_t game_audio_station_hash(size_t i);
// Song lengths in seconds (0 = none), from AUDIO::_GET_CURRENT_TRACK_DURATION, every game tick.
void game_audio_set_lengths(float custom, const float* stations, size_t n);

// Your music, from the radio engine's worker: interleaved stereo at `rate`, already at its volume.
void game_feed_push(const int16_t* stereo, size_t frames, unsigned rate, float gain);
void game_feed_push_float(const float* stereo, size_t frames, unsigned rate, float gain);
// Extra loudness for everything fed to the game (dB), with a soft limiter so peaks don't clip.
void game_feed_set_boost_db(float db);
// Song change / skip: streams drop what they have not played yet and go straight to the new audio.
void game_feed_flush();
// Custom is heard right now (your car on Custom, or a speaker near you): its DJ voice is silenced.
void game_audio_set_custom_playing(bool on);
// True while wanted/chase/panic interactive score is active and Custom radio should play uninterrupted.
void game_audio_set_wanted_score_suppress(bool on);
// True while iHack has an active hijacked speaker/store/vehicle near the player.
void game_audio_set_ihack_near(bool on);
void game_audio_set_volume(float vol);
// Heartbeat & live pause/map state from script_main: XApu output mutes instantly if paused or script ticks stop.
void game_audio_set_game_paused(bool paused);
void game_audio_heartbeat();
// Feed raw PCM into the bass/kick transient detector (for PC-earbuds fallback when XApu stream isn't driving it)
// and poll normalized [0..1] kick/bass rumble strength for CControl::ShakePadFromAudio.
void game_audio_feed_bass_pcm(const float* stereo, size_t frames, unsigned rate, float vol_scale);
float game_audio_poll_bass_rumble();
// True if a Custom stream got your music within the last `ms` milliseconds.
bool game_audio_custom_heard(unsigned ms);
// Approximate queued lead in the XApu ring buffer (ms).
uint32_t game_audio_ring_lag_ms();
// Exact un-clamped live audio cushion currently available in g_ring ahead of the active XApu read cursor (ms).
uint32_t game_audio_ring_avail_ms();
// Total end-to-end audible delay from g_written to speaker output (g_ring cushion + the game XApu internal prefetch + WASAPI out, ms).
uint32_t game_audio_audible_lag_ms();
// For the log: streams replaced and packets of Custom's song that went through unchanged.
void game_audio_stats(long long* replaced, long long* missed);

} // namespace fm
