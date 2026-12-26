#pragma once
// Spotify through the game's own sound: Windows records the Spotify app's audio (process loopback,
// Windows 10 2004+ / 11), its mixer volume is turned down to almost nothing so it isn't heard directly,
// and the recording, turned back up, goes into Custom's game feed like local music (car, speakers,
// direction, muffling, distance). Only the Spotify desktop app; a browser player plays directly.

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

// App mixer volume while recorded (-68.0 dB: completely imperceptible directly while staying +18 dB cleaner
// above Windows Audio Engine / APO dither & noise floor so makeup gain never adds background static!).
constexpr float kSpotifyQuietVolume = 0.0004f;

void spotcap_start(LogFn log);
void spotcap_stop(bool quick_detach = false);
void spotcap_restore_volumes();
// on: record Spotify into the game feed now; gain: Custom's volume factor (0..1).
void spotcap_set(bool on, float gain);
void spotcap_set_target(int target);
// True once a recording of Spotify works (false: not available, Spotify plays directly instead).
bool spotcap_ok();
// Extra loudness for Spotify through the game, in dB (Spotify evens out loudness, so it is quieter).
void spotcap_set_boost_db(float db);
// True if recording Spotify was tried and doesn't work here: Spotify then plays directly (full volume).
bool spotcap_failed();
// Tick (GetTickCount64) of the first non-silent audio packet captured for `song_id` (0 while buffering silence).
unsigned long long spotcap_song_first_audio_ms(unsigned song_id);
// Notify capture loop immediately when Next/Prev skip is issued so post-skip frames are counted from sample 0.
void spotcap_notify_skip();
// Notify capture loop when an in-song seek completes (short rebuffer window so later beat drops never wipe elapsed frames).
void spotcap_notify_seek();
// Reset sample-counted elapsed song frames on explicit seek.
void spotcap_reset_song_elapsed();
// Exact WASAPI 48 kHz non-silent elapsed seconds pushed into g_ring for `song_id`.
bool spotcap_get_song_elapsed_s(unsigned song_id, double& out_elapsed_s);

} // namespace fm
