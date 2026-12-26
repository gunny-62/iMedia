// apple_uia.hpp  --  reads and steers the Apple Music app (Microsoft Store) through its window,
// using Windows' accessibility interface (UI Automation). The Apple Music app doesn't reliably
// give Windows' media controls its song info, so this reads what the app itself shows: the song
// line, the "Artist — Album" line, the play / pause button and the progress slider.
#pragma once

#include <string>

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

struct AppleUiaState {
    bool window = false;         // the app's player bar was found
    bool has_song = false;
    bool has_live_clock = false; // true only when live elapsed clock text (e.g. MiniPlayer) is visible
    bool playing = false;
    bool known_play = false;     // the play / pause button gave a readable state
    std::wstring title, artist;
    double pos_s = 0, len_s = 0;
    unsigned long long updated_ms = 0;
    unsigned long long song_changed_ms = 0;
};

struct SoundCloudUiaState {
    bool window = false;     // SoundCloud window / CoreWindow was found
    bool has_times = false;  // live elapsed + duration TextBlocks read (e.g. "0:40" / "3:03")
    bool has_song = false;
    bool playing = false;
    bool known_play = false; // Play / Pause button readable
    std::wstring title, artist;
    double pos_s = 0, len_s = 0;
    unsigned long long updated_ms = 0;
};

struct SpotifyUiaState {
    bool window = false;     // Spotify Desktop main window found
    bool has_slider = false; // Spotify progress slider found
    bool has_times = false;  // live pos_s & len_s read from progress slider
    double pos_s = 0, len_s = 0;
    unsigned long long updated_ms = 0;
};

void apple_uia_init(LogFn log);
void apple_uia_set_game_pid(unsigned long pid);
void apple_uia_shutdown();
bool apple_uia_running();                 // AppleMusic.exe is running
bool apple_uia_is_foreground();           // AppleMusic.exe currently owns the foreground window
void apple_uia_set_bg_poll(bool enable);  // only poll Apple Music UIA when GSMTC session is absent (prevents WinUI3 UI freezes)
bool apple_uia_poll(AppleUiaState& st);   // false = no player bar found
bool apple_uia_get_cached(AppleUiaState& st);         // non-blocking background snapshot
bool soundcloud_uia_get_cached(SoundCloudUiaState& st); // non-blocking background snapshot
bool spotify_uia_running();               // Spotify.exe is running
void spotify_uia_set_active(bool active); // enables low-cost background polling only while Spotify is active source
bool spotify_uia_get_cached(SpotifyUiaState& st);     // non-blocking background snapshot
bool spotify_uia_seek(double target_s, double len_s); // seeks Spotify Desktop progress slider via UIA (non-blocking)
void apple_uia_play_pause();              // presses the play / pause button (non-blocking)
void apple_uia_next();
void apple_uia_prev();
bool apple_uia_seek(double target_s, double len_s);
void apple_uia_reset();
// Moves the app's progress slider, searching all its windows (works without the player bar).
bool apple_uia_seek_any(double target_s, double len_s);
void soundcloud_uia_play_pause();
void soundcloud_uia_next();
void soundcloud_uia_prev();
void apple_uia_tick();   // call often: lifts the focus lock a moment after a scrub
bool apple_uia_guard_active();

} // namespace fm
