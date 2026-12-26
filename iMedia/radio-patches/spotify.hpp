// spotify.hpp  --  Spotify / Apple Music / SoundCloud (desktop app or web player) as a music source on Custom.
//
// External players run their own audio; the mod steers them through Windows' media controls (SMTC)
// and sets/ducks the player's volume through Windows' per-app volume mixer while recording WASAPI loopback.
#pragma once

#include <string>
#include <vector>

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

struct SpotifyConfig {
    std::string player = "auto";            // Spotify: auto | app | browser
    bool launch = true;                     // start the Spotify app if no player is open
    std::string apple_player = "auto";      // Apple Music: auto | app | browser
    bool apple_launch = true;
    std::string soundcloud_player = "auto"; // SoundCloud: auto | app | browser
    bool soundcloud_launch = true;
};

struct SpotifyState {
    bool found = false;            // a player session is open
    bool playing = false;
    bool can_seek = false;         // true if player supports exact position seeking (Apple Music UIA / SMTC IsPlaybackPositionEnabled)
    std::string title, artist;
    double pos_s = 0, len_s = 0;
    unsigned song_id = 0;          // changes with every new song
    int target = 0;                // which app this state belongs to (1 Spotify, 2 Apple Music, 3 SoundCloud)
    int passive_target = 0;        // background Playing detection when active target != cand
    unsigned passive_seq = 0;
};

void spotify_start(LogFn log, const SpotifyConfig& cfg);
void spotify_stop(bool quick_detach = false);
void spotify_restore_volumes();
void vol_watch_track(const std::wstring& exe_lower, float orig_vol);
void vol_watch_untrack(const std::wstring& exe_lower);

// Called by the engine while an external player is Custom's source.
// Which app is Custom's source: 0 = none (the last one is paused, volume restored), 1 = Spotify,
// 2 = Apple Music (app or music.apple.com), 3 = SoundCloud (Microsoft Store app soundcouch.exe or soundcloud.com).
void spotify_set_active(int target);
void spotify_set_playing(bool playing);   // pause / resume with the game, radio, car
void spotify_resume_explicit();
void spotify_pause_explicit();
void spotify_next();
void spotify_prev();
void spotify_seek_by(int ms);
void spotify_seek_to(int ms);
void spotify_set_shuffle(bool on);
void spotify_set_volume(float v);         // 0..1, the player's volume in the Windows mixer
SpotifyState spotify_state();
bool spotify_thumbnail(std::string& key_out, std::vector<uint8_t>& out, unsigned* seq_out = nullptr);

} // namespace fm
