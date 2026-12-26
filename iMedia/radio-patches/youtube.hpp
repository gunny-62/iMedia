// youtube.hpp  --  YouTube / YouTube Music playlists for the Custom station (no game code here).
//
// Uses three free tools the mod downloads on first use into mods\iMedia\tools:
//   yt-dlp  (lists playlists, finds a song's audio)   github.com/yt-dlp/yt-dlp
//   deno    (JavaScript runtime yt-dlp needs for YouTube)   github.com/denoland/deno
//   ffmpeg  (decodes the audio to PCM for the player)   github.com/yt-dlp/FFmpeg-Builds
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

struct YtTrack {
    std::string id;                 // YouTube 11-char videoId, or "sc:<id>" for SoundCloud
    std::string title;
    std::string artist;             // channel, without " - Topic"
    std::string stream_url;         // Pre-warmed direct HLS / MP3 stream URL
    std::string sc_transcoding_url; // SoundCloud API v2 transcoding endpoint (re-mintable anytime)
    std::string sc_track_auth;      // SoundCloud track_authorization token
    std::string art_url;            // Track cover URL when known
    uint64_t stream_url_tick_ms = 0;// GetTickCount64() when stream_url was minted
    double duration = 0;            // seconds, 0 = unknown
    uint64_t qid = 0;               // unique queue entry ID when queued explicitly
};

struct ScAlbumInfo {
    uint64_t sc_playlist_id = 0;
    std::string title;
    std::string year;
    uint32_t track_count = 0;
    std::string artwork_url;
};

struct YtConfig {
    std::wstring dir;           // mods\iMedia
    bool auto_download = true;  // fetch missing tools
    bool auto_update = true;    // run yt-dlp -U once per start
    int cache_mb = 2048;        // song cache size limit (0 = don't cache)
};

// Starts a background thread: makes sure the tools are there, then lists every link and calls
// on_list(index, tracks) for each (an empty list = the link failed; see radio.log).
void yt_start(LogFn log, const YtConfig& cfg, std::vector<std::string> urls,
              std::function<void(int, std::vector<YtTrack>)> on_list);
void yt_resolve_query(LogFn log, const YtConfig& cfg, const std::string& query,
                      std::function<void(std::vector<YtTrack>)> on_done, bool fast_single = false);
void yt_stop();

bool yt_tools_ready();
// A finished cached copy of the song, if there is one.
bool yt_cached(const std::string& id, std::wstring& path);
// Queue songs for the disk cache (the current one first). Ignored when caching is off.
void yt_prefetch(const std::vector<std::string>& ids);

// Pure-HTTP sub-second stream & catalog helpers (YouTube Music WEB_REMIX + VISIONOS HLS + SoundCloud API v2).
void yt_init_fast_clients(LogFn log, const std::wstring& dir);
std::string sc_get_client_id(bool force_refresh = false);
bool yt_warm_stream_url(YtTrack& track, LogFn log = nullptr, bool force_refresh = false);
bool sc_search_track_http(LogFn log, const std::string& artist, const std::string& title, double hint_dur_s, YtTrack& out_track);
bool sc_fetch_artist_catalog(LogFn log, const std::string& artist_query, std::string& out_canonical_artist,
                             std::vector<YtTrack>& out_top_tracks, std::vector<ScAlbumInfo>& out_albums);
bool sc_fetch_album_tracks(LogFn log, uint64_t sc_playlist_id, std::string& out_album_title,
                           std::string& out_art_url, std::vector<YtTrack>& out_tracks);
bool sc_resolve_playlist_url(LogFn log, const std::string& url, std::string& out_title,
                             std::string& out_art_url, std::vector<YtTrack>& out_tracks);

// ffmpeg decoding a cached file, or a YouTube page (yt-dlp downloads it into ffmpeg), to 48 kHz
// stereo s16 PCM on a pipe. YouTube refuses ffmpeg fetching the audio URL by itself (403).
class PcmProcess {
public:
    ~PcmProcess() { stop(); }
    bool start(const std::string& input, double start_seconds, bool is_page);
    // False while a download is starting and there is no sound yet (read() would wait for it).
    bool ready();
    // Throws away up to `frames` frames that have already arrived, without waiting (counts them off).
    // False when the sound has ended.
    bool discard(uint64_t& frames);
    size_t read(int16_t* out, size_t frames);   // 0 = ended / failed
    void stop();

private:
    void* job_ = nullptr;    // yt-dlp and ffmpeg (and their children): ended together
    void* proc_ = nullptr;   // ffmpeg
    void* pipe_ = nullptr;
    unsigned long long started_ms_ = 0;
    bool has_sound_ = false;
};

} // namespace fm
