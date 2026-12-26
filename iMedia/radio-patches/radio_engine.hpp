// radio_engine.hpp  --  Custom Radio: audio side (no game code here).
//
// Owns one worker thread that decodes the current station and feeds it to the
// Windows waveOut device. The game thread only sends commands through the
// thread-safe methods below; nothing here touches game memory.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "spatial_dsp.hpp"
#include "youtube.hpp"

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

struct Station {
    std::wstring name;   // shown in the log
    std::string  url;    // empty = local music station
    bool youtube = false;   // url is a YouTube / YouTube Music link (songs come from set_tracks)
    int  media = 0;         // 1 = Spotify, 2 = Apple Music, 3 = SoundCloud: steered through Windows' media controls
};

struct NowPlaying {
    std::string text;     // "Artist - Title" (or the title / file name / stream title alone)
    std::string title;    // song title alone
    std::string artist;   // empty when the file has no artist tag
    double pos_s = 0, len_s = 0;   // position / length of the current song in seconds (0 = unknown)
    uint64_t qid = 0;     // unique queue item ID if active track came from explicit queue
};

class RadioEngine {
public:
    void start(LogFn log, std::vector<Station> stations, std::vector<std::wstring> local_files,
               bool shuffle, int volume, int start_station);
    void stop();

    // Commands (any thread).
    void set_playing(bool playing);   // false = paused (device paused, stream dropped after a while)
    void next_station();
    void prev_station();
    void next_track();                // local music: next file; stream: next station
    void prev_track();                // local music: previous file (restart if >3 s in); stream: previous station
    void change_volume(int delta);
    void set_gain(float g) { gain_ = g; }
    // true: the music goes to the game's sound engine (game_audio.cpp) and this engine's own output is silent.
    void set_game_feed(bool on) { game_feed_ = on; }   // extra 0..1 factor (e.g. distance to the car), smoothed
    // Where the sound comes from, for playback heard from outside (see spatial_dsp.hpp); smoothed.
    void set_spatial(const SpatialParams& p) { std::lock_guard<std::mutex> lk(spatial_mx_); spatial_ = p; }
    void seek_by(int ms);             // scrub the current song (local files); negative = back
    void seek_to(int ms);             // jump to an absolute position in ms
    void set_shuffle(bool on);
    void heartbeat();                 // called every game tick; audio pauses if ticks stop (game paused)
    void set_tracks(int station, std::vector<YtTrack> tracks);   // a YouTube station's songs (any thread)
    void play_track_now(int station, YtTrack track);              // immediately play a specific track ahead of Up Next queue
    void set_hold_queue(bool hold) { hold_queue_.store(hold, std::memory_order_release); }
    void append_track(int station, YtTrack track);                // append single track to queue without restarting current song
    void clear_playback();                                        // immediately silence & reset active track
    void push_queue_track(YtTrack track);                         // push explicit Up Next track
    void set_queue_tracks(std::vector<YtTrack> tracks);           // replace explicit Up Next queue in exact order
    void clear_queue_tracks();                                    // clear all explicit Up Next tracks
    void remove_queue_track(size_t idx);                          // remove queued track at idx
    void move_queue_track(size_t idx, int delta);                 // move queued track up (-1) or down (+1)
    std::vector<YtTrack> get_tracks(int station);                 // snapshot of station's current tracks

    bool         is_playing() const { return playing_.load(); }
    int          volume() const { return volume_.load(); }
    int          station_index() const { return station_.load(); }
    size_t       station_count() const { return stations_.size(); }
    std::wstring station_name(int i) const;

    // Now playing, from the file's tags (or the file name / stream title).
    // now_playing_seq() changes every time it changes, so callers can poll cheaply.
    NowPlaying   now_playing() const;
    unsigned     now_playing_seq() const { return title_seq_.load(); }

private:
    void worker();
    void publish_title(const std::string& text, const std::string& song, const std::string& artist, uint64_t qid = 0);

    mutable std::mutex title_mx_;
    NowPlaying np_;
    std::atomic<unsigned> title_seq_{0};

    LogFn log_ = nullptr;
    std::vector<Station> stations_;
    std::vector<std::wstring> files_;
    std::mutex yt_mu_;
    std::vector<std::vector<YtTrack>> yt_;   // per station
    std::vector<int> yt_state_;              // 0 = still loading, 1 = loaded, 2 = failed / empty
    std::vector<YtTrack> yt_queue_;          // explicit priority Up Next queue
    YtTrack yt_play_now_;                    // direct user-picked track that plays BEFORE yt_queue_
    bool has_play_now_ = false;
    std::atomic<bool> hold_queue_{false};    // true while resolving a direct user-picked track so worker won't pop yt_queue_
    std::atomic<bool> shuffle_{true};
    std::atomic<bool> reshuffle_req_{false};
    std::atomic<bool> yt_append_req_{false};

    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::atomic<bool> playing_{false};
    std::atomic<int>  volume_{35};
    std::atomic<float> gain_{1.0f};
    std::atomic<bool> game_feed_{false};
    mutable std::mutex spatial_mx_;
    SpatialParams spatial_{};
    SpatialParams spatial() const { std::lock_guard<std::mutex> lk(spatial_mx_); return spatial_; }
    std::atomic<int>  station_{0};
    std::atomic<int>  station_gen_{0};   // bumped on station change / skip
    std::atomic<unsigned long long> hb_ms_{0};
    std::atomic<int>  track_cmd_{0};
    std::atomic<int>  seek_ms_{0};
    std::atomic<int>  seek_to_ms_{-1};
    std::atomic<unsigned long long> np_pos_{0}, np_len_{0};   // frames
    std::atomic<unsigned> np_rate_{0};
    bool is_stream(int i) const { return i >= 0 && i < (int)stations_.size() && !stations_[i].url.empty() && !stations_[i].youtube; }
    bool is_spotify(int i) const { return i >= 0 && i < (int)stations_.size() && stations_[i].media != 0; }
};

} // namespace fm
