// radio_engine.cpp  --  Custom Radio: decoding + playback thread.
//
// PS5 -> PC changes: the PS5 build decoded in a separate payload and pushed PCM over UDP
// to a ShellUI audio stub. Here the plugin already lives in the game process, so it simply
// opens a waveOut device at the source's own sample rate (no resampler needed) and plays.
// Streams use WinHTTP, so both http:// and https:// station URLs work.

#include "radio_engine.hpp"
#include "tags.hpp"
#include "spotify.hpp"
#include "game_audio.hpp"
#include "spotify_capture.hpp"
#include "level.hpp"
#include "mf_audio.hpp"
#include "loudness.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <winhttp.h>
#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>

extern "C" {
#include "../third_party/dr_flac.h"
#include "../third_party/dr_mp3.h"
#include "../third_party/dr_wav.h"
}
#define STB_VORBIS_HEADER_ONLY
#include "../third_party/stb_vorbis.c"

namespace fm {
namespace {

std::string narrow(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring lower(std::wstring s)
{
    for (auto& c : s)
        c = (wchar_t)towlower(c);
    return s;
}

// ------------------------------------------------------------------------------------------
// Sources
// ------------------------------------------------------------------------------------------
struct Source {
    virtual ~Source() = default;
    unsigned channels = 0;
    unsigned rate = 0;
    std::string title;          // now-playing text (stream metadata or file name)
    std::string song;           // title alone (tag title, or the file name)
    std::string artist;         // artist tag; empty when unknown
    uint64_t qid = 0;           // explicit queue ID if popped from Up Next queue
    bool title_changed = false;
    // Returns frames written (interleaved s16). 0 = end of source / error.
    virtual size_t read(int16_t* out, size_t frames) = 0;
    // Jump to a PCM frame (local files only). Length in frames, 0 = unknown.
    virtual bool seek(uint64_t) { return false; }
    virtual uint64_t length() { return 0; }
    // True while the sound hasn't started yet (a YouTube song downloading): don't wait in read().
    virtual bool waiting() { return false; }
    std::string level_key;      // for evening out loudness (level.hpp); empty = not leveled (streams)
    TrackTags tags;             // a file's tags (ReplayGain values)
    bool has_tags = false;
};

struct Mp3File : Source {
    drmp3 mp3{};
    bool ok = false;
    explicit Mp3File(const std::wstring& p)
    {
        ok = drmp3_init_file_w(&mp3, p.c_str(), nullptr) != 0;
        if (ok) { channels = mp3.channels; rate = mp3.sampleRate; }
    }
    ~Mp3File() override { if (ok) drmp3_uninit(&mp3); }
    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drmp3_read_pcm_frames_s16(&mp3, f, o) : 0; }
    std::vector<drmp3_seek_point> points;
    uint64_t len = 0;
    bool indexed = false;
    void index()
    {
        // Built on first seek: lets later jumps go straight to the right spot instead of decoding from the start.
        if (indexed || !ok) return;
        indexed = true;
        const drmp3_uint64 cur = mp3.currentPCMFrame;
        len = drmp3_get_pcm_frame_count(&mp3);
        points.resize(1024);
        drmp3_uint32 n = (drmp3_uint32)points.size();
        if (drmp3_calculate_seek_points(&mp3, &n, points.data())) {
            points.resize(n);
            drmp3_bind_seek_table(&mp3, n, points.data());
        }
        drmp3_seek_to_pcm_frame(&mp3, cur);
    }
    bool seek(uint64_t f) override { index(); return ok && drmp3_seek_to_pcm_frame(&mp3, f); }
    uint64_t length() override { index(); return len; }
};

struct FlacFile : Source {
    drflac* fl = nullptr;
    explicit FlacFile(const std::wstring& p)
    {
        fl = drflac_open_file_w(p.c_str(), nullptr);
        if (fl) { channels = fl->channels; rate = fl->sampleRate; }
    }
    ~FlacFile() override { if (fl) drflac_close(fl); }
    size_t read(int16_t* o, size_t f) override { return fl ? (size_t)drflac_read_pcm_frames_s16(fl, f, o) : 0; }
    bool seek(uint64_t f) override { return fl && drflac_seek_to_pcm_frame(fl, f); }
    uint64_t length() override { return fl ? fl->totalPCMFrameCount : 0; }
};

struct WavFile : Source {
    drwav wav{};
    bool ok = false;
    explicit WavFile(const std::wstring& p)
    {
        ok = drwav_init_file_w(&wav, p.c_str(), nullptr) != 0;
        if (ok) { channels = wav.channels; rate = wav.sampleRate; }
    }
    ~WavFile() override { if (ok) drwav_uninit(&wav); }
    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drwav_read_pcm_frames_s16(&wav, f, o) : 0; }
    bool seek(uint64_t f) override { return ok && drwav_seek_to_pcm_frame(&wav, f); }
    uint64_t length() override { return ok ? wav.totalPCMFrameCount : 0; }
};

struct OggFile : Source {
    stb_vorbis* v = nullptr;
    explicit OggFile(const std::wstring& p)
    {
        FILE* fp = _wfopen(p.c_str(), L"rb");
        if (!fp)
            return;
        int err = 0;
        v = stb_vorbis_open_file(fp, 1, &err, nullptr);   // closes fp on stb_vorbis_close
        if (!v) { fclose(fp); return; }
        const stb_vorbis_info info = stb_vorbis_get_info(v);
        channels = (unsigned)info.channels;
        rate = info.sample_rate;
    }
    ~OggFile() override { if (v) stb_vorbis_close(v); }
    bool seek(uint64_t f) override { return v && stb_vorbis_seek(v, (unsigned)f); }
    uint64_t length() override { return v ? stb_vorbis_stream_length_in_samples(v) : 0; }
    size_t read(int16_t* o, size_t f) override
    {
        if (!v) return 0;
        return (size_t)stb_vorbis_get_samples_short_interleaved(v, (int)channels, o, (int)(f * channels));
    }
};

// MP4 / M4A / AAC: decoded by Windows (Media Foundation, mf_audio.cpp).
struct Mp4File : Source {
    MfAudioFile mf;
    bool ok = false;
    explicit Mp4File(const std::wstring& p)
    {
        ok = mf.open(p);
        if (ok) { channels = mf.channels(); rate = mf.rate(); }
    }
    size_t read(int16_t* o, size_t f) override { return ok ? mf.read(o, f) : 0; }
    bool seek(uint64_t f) override { return ok && mf.seek(f); }
    uint64_t length() override { return ok ? mf.length() : 0; }
};

// A YouTube or SoundCloud song: ffmpeg decodes cached file, direct HLS/MP3 stream URL, or yt-dlp fallback to 48 kHz stereo.
struct YtSource : Source {
    PcmProcess proc;
    YtTrack track_meta;
    std::string id, input;
    bool is_page = false;
    bool retried_stream = false;
    double duration = 0;
    bool ok = false;
    uint64_t pos = 0;    // frames given out (or skipped) so far
    uint64_t skip = 0;   // frames still to skip (a jump ahead while the song downloads)
    YtSource(YtTrack meta, std::string in, bool page)
        : track_meta(std::move(meta)), id(track_meta.id), input(std::move(in)), is_page(page), duration(track_meta.duration)
    {
        channels = 2;
        rate = 48000;
        ok = proc.start(input, 0, is_page);
    }
    size_t read(int16_t* o, size_t f) override
    {
        size_t n = ok ? proc.read(o, f) : 0;
        // If a cached/pre-warmed direct stream URL expired before byte 0, re-mint a fresh stream URL (or fall back) immediately!
        if (n == 0 && pos == 0 && !retried_stream && !is_page &&
            (input.rfind("http://", 0) == 0 || input.rfind("https://", 0) == 0)) {
            retried_stream = true;
            if (yt_warm_stream_url(track_meta, nullptr, true) && !track_meta.stream_url.empty()) {
                input = track_meta.stream_url;
                ok = proc.start(input, 0, false);
                n = ok ? proc.read(o, f) : 0;
            }
            if (n == 0 && id.size() == 11) {
                input = "https://www.youtube.com/watch?v=" + id;
                is_page = true;
                ok = proc.start(input, 0, true);
                n = ok ? proc.read(o, f) : 0;
            }
        }
        pos += n;
        return n;
    }
    bool seek(uint64_t f) override
    {
        // Downloaded meanwhile: jump inside the file (at once).
        std::wstring cached;
        if (!id.empty() && id.rfind("sc:", 0) != 0 && yt_cached(id, cached)) {
            input = narrow(cached);
            is_page = false;
        } else if (!is_page && (input.rfind("http://", 0) == 0 || input.rfind("https://", 0) == 0)) {
            if (yt_warm_stream_url(track_meta, nullptr, false) && !track_meta.stream_url.empty()) {
                input = track_meta.stream_url;
            }
        }
        // Still downloading on pipe: a jump ahead skips the sound as it arrives.
        if (is_page && f >= pos) {
            skip = f - pos;
            pos = f;
            return true;
        }
        skip = 0;
        ok = proc.start(input, (double)f / rate, is_page);
        pos = f;
        return ok;
    }
    uint64_t length() override { return (uint64_t)(duration * rate); }
    bool waiting() override
    {
        if (!ok) return false;
        if (skip) {
            if (!proc.discard(skip)) skip = 0;   // ended: read() says so
            return skip > 0;
        }
        return !proc.ready();
    }
};

std::unique_ptr<Source> open_youtube(YtTrack t, LogFn log)
{
    std::wstring cached;
    std::unique_ptr<YtSource> s;
    if (!t.id.empty() && t.id.rfind("sc:", 0) != 0 && yt_cached(t.id, cached)) {
        s = std::make_unique<YtSource>(t, narrow(cached), false);
    } else if (yt_warm_stream_url(t, log)) {
        s = std::make_unique<YtSource>(t, t.stream_url, false);
    } else if (t.id.size() == 11) {
        s = std::make_unique<YtSource>(t, "https://www.youtube.com/watch?v=" + t.id, true);
    }
    if (!s || !s->ok) return nullptr;
    s->song = t.title;
    s->artist = t.artist;
    s->title = t.artist.empty() ? t.title : t.artist + " - " + t.title;
    s->qid = t.qid;
    s->title_changed = true;
    if (t.id.size() == 11) s->level_key = level_key_youtube(t.id);
    return s;
}

std::string trim_ascii(std::string s)
{
    size_t a = 0;
    while (a < s.size() && (unsigned char)s[a] <= ' ') ++a;
    size_t b = s.size();
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

std::string lower_ascii(std::string s)
{
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = char(ch + ('a' - 'A'));
    }
    return s;
}

std::string clean_filename_meta(std::string s)
{
    if (s.find(' ') == std::string::npos && s.find('_') != std::string::npos) {
        for (char& ch : s) if (ch == '_') ch = ' ';
    }
    // Strip leading track numbers like "01 - ", "01. ", "1. "
    size_t p = 0;
    while (p < s.size() && s[p] >= '0' && s[p] <= '9') ++p;
    if (p > 0 && p <= 3 && p < s.size()) {
        size_t q = p;
        while (q < s.size() && s[q] == ' ') ++q;
        if (q < s.size() && (s[q] == '.' || s[q] == '-')) {
            ++q;
            while (q < s.size() && (s[q] == ' ' || s[q] == '-')) ++q;
            if (q < s.size()) s = s.substr(q);
        }
    }
    auto strip_tag = [&](const char* open_c, const char* close_c) {
        for (;;) {
            const std::string ls = lower_ascii(s);
            size_t i = ls.find(open_c);
            bool removed = false;
            while (i != std::string::npos) {
                size_t j = ls.find(close_c, i + 1);
                if (j == std::string::npos) break;
                const std::string inner = ls.substr(i + 1, j - i - 1);
                if (inner.find("official") != std::string::npos || inner.find("lyric") != std::string::npos ||
                    inner.find("audio") != std::string::npos || inner.find("video") != std::string::npos ||
                    inner.find("visualizer") != std::string::npos || inner.find("kbps") != std::string::npos ||
                    inner.find("explicit") != std::string::npos || inner.find("hq") != std::string::npos) {
                    s.erase(i, j - i + 1);
                    removed = true;
                    break;
                }
                i = ls.find(open_c, j + 1);
            }
            if (!removed) break;
        }
    };
    strip_tag("[", "]");
    strip_tag("(", ")");
    std::string out;
    bool prev_sp = false;
    for (unsigned char c : trim_ascii(s)) {
        if (c == ' ') {
            if (!prev_sp) out.push_back(' ');
            prev_sp = true;
        } else {
            out.push_back((char)c);
            prev_sp = false;
        }
    }
    return trim_ascii(out);
}

std::string smart_title_case(std::string s)
{
    s = trim_ascii(s);
    if (s.empty()) return s;
    bool has_upper = false, has_lower = false;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') has_upper = true;
        else if (c >= 'a' && c <= 'z') has_lower = true;
    }
    if (has_upper && has_lower) return s;
    bool word_start = true;
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'a' && c <= 'z') {
            s[i] = word_start ? char(c - 'a' + 'A') : char(c);
            word_start = false;
        } else if (c >= 'A' && c <= 'Z') {
            s[i] = word_start ? char(c) : char(c - 'A' + 'a');
            word_start = false;
        } else if (c >= '0' && c <= '9') {
            word_start = false;
        } else {
            word_start = (c != '\'' && c != '\x92');
        }
    }
    return s;
}

int score_as_artist(const std::string& part)
{
    const std::string l = " " + lower_ascii(part) + " ";
    int score = 0;
    if (l.find(" & ") != std::string::npos || l.find(", ") != std::string::npos || l.find(" x ") != std::string::npos) score += 3;
    if (l.find(" lil ") != std::string::npos || l.find(" young ") != std::string::npos || l.find(" yung ") != std::string::npos ||
        l.find(" dj ") != std::string::npos || l.find(" mc ") != std::string::npos || l.find(" playboi") != std::string::npos ||
        l.find(" travis ") != std::string::npos || l.find(" future") != std::string::npos || l.find(" drake") != std::string::npos ||
        l.find(" kendrick") != std::string::npos || l.find(" kanye") != std::string::npos || l.find(" carti") != std::string::npos) score += 2;
    if (l.find("feat.") != std::string::npos || l.find(" ft.") != std::string::npos ||
        l.find("(feat") != std::string::npos || l.find("(ft") != std::string::npos ||
        l.find("remix") != std::string::npos || l.find("prod.") != std::string::npos ||
        l.find("slowed") != std::string::npos || l.find("sped up") != std::string::npos ||
        l.find("acoustic") != std::string::npos || l.find("instrumental") != std::string::npos ||
        l.find("interlude") != std::string::npos || l.find("intro") != std::string::npos ||
        l.find("outro") != std::string::npos) score -= 4;
    return score;
}

std::unique_ptr<Source> open_file(const std::wstring& path)
{
    const std::wstring l = lower(path);
    auto ends = [&](const wchar_t* e) { const size_t n = wcslen(e); return l.size() >= n && l.compare(l.size() - n, n, e) == 0; };
    std::unique_ptr<Source> s;
    if (ends(L".mp3")) s = std::make_unique<Mp3File>(path);
    else if (ends(L".flac")) s = std::make_unique<FlacFile>(path);
    else if (ends(L".wav")) s = std::make_unique<WavFile>(path);
    else if (ends(L".ogg")) s = std::make_unique<OggFile>(path);
    else if (ends(L".mp4") || ends(L".m4a") || ends(L".aac")) s = std::make_unique<Mp4File>(path);
    if (!s || s->channels == 0 || s->channels > 2 || s->rate == 0)
        return nullptr;
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) name.resize(dot);

    std::wstring parent_dir;
    if (slash != std::wstring::npos && slash > 0) {
        const size_t pslash = path.find_last_of(L"\\/", slash - 1);
        if (pslash != std::wstring::npos) parent_dir = path.substr(pslash + 1, slash - pslash - 1);
    }

    TrackTags tags;
    if (FILE* tf = _wfopen(path.c_str(), L"rb")) {
        read_tags(tf, tags);
        fclose(tf);
    }

    const std::string raw_stem = clean_filename_meta(narrow(name));
    std::string song = trim_ascii(tags.title);
    std::string artist = trim_ascii(tags.artist);

    if (song.empty() || artist.empty()) {
        std::string a_part, b_part;
        bool split = false;
        for (const char* sep : {" - ", " \xE2\x80\x93 ", " \xE2\x80\x94 "}) {
            const size_t k = raw_stem.find(sep);
            if (k != std::string::npos) {
                a_part = trim_ascii(raw_stem.substr(0, k));
                b_part = trim_ascii(raw_stem.substr(k + std::strlen(sep)));
                split = !a_part.empty() && !b_part.empty();
                break;
            }
        }
        if (split) {
            if (!artist.empty() && song.empty()) {
                const std::string la = lower_ascii(a_part), lb = lower_ascii(b_part), lr = lower_ascii(artist);
                song = (lb == lr || lb.find(lr) != std::string::npos) ? a_part : b_part;
            } else if (!song.empty() && artist.empty()) {
                const std::string la = lower_ascii(a_part), lb = lower_ascii(b_part), ls = lower_ascii(song);
                artist = (la == ls || la.find(ls) != std::string::npos) ? b_part : a_part;
            } else {
                const std::string p_low = lower_ascii(narrow(parent_dir));
                const int sa = score_as_artist(a_part) + (!p_low.empty() && lower_ascii(a_part) == p_low ? 5 : 0);
                const int sb = score_as_artist(b_part) + (!p_low.empty() && lower_ascii(b_part) == p_low ? 5 : 0);
                if (sb > sa) {
                    song = a_part;
                    artist = b_part;
                } else {
                    artist = a_part;
                    song = b_part;
                }
            }
        } else {
            if (song.empty()) song = raw_stem;
            if (artist.empty() && !parent_dir.empty()) {
                const std::string pl = lower_ascii(narrow(parent_dir));
                if (pl != "music" && pl != "customradio" && pl != "songs" && pl != "downloads" && pl != "audio") {
                    artist = trim_ascii(narrow(parent_dir));
                }
            }
        }
    }

    song = smart_title_case(song);
    artist = smart_title_case(artist);
    tags.title = song;
    tags.artist = artist;
    s->song = song;
    s->artist = artist;
    s->title = artist.empty() ? song : (artist + " - " + song);
    s->title_changed = true;
    s->level_key = level_key_file(path);
    s->tags = tags;
    s->has_tags = true;
    return s;
}

// ---- internet radio (WinHTTP, http + https, Shoutcast/Icecast ICY metadata) --------------
class HttpConn {
public:
    ~HttpConn() { close(); }

    void close()
    {
        if (req_) WinHttpCloseHandle(req_);
        if (con_) WinHttpCloseHandle(con_);
        if (ses_) WinHttpCloseHandle(ses_);
        req_ = con_ = ses_ = nullptr;
    }

    // Opens the URL and receives the response headers. Returns HTTP status (0 = failure).
    DWORD open(const std::wstring& url, LogFn log)
    {
        close();
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host[256] = {}, path[2048] = {};
        uc.lpszHostName = host; uc.dwHostNameLength = 255;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
        wchar_t extra[2048] = {};
        uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
            log("custom-radio: bad station URL '%s'", narrow(url).c_str());
            return 0;
        }
        std::wstring full_path = std::wstring(path) + extra;
        if (full_path.empty()) full_path = L"/";

        ses_ = WinHttpOpen(L"iMedia-Custom-Radio/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses_)
            ses_ = WinHttpOpen(L"iMedia-Custom-Radio/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses_) return 0;
        WinHttpSetTimeouts(ses_, 8000, 8000, 8000, 10000);
        con_ = WinHttpConnect(ses_, host, uc.nPort, 0);
        if (!con_) return 0;
        const DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
        req_ = WinHttpOpenRequest(con_, L"GET", full_path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!req_) return 0;
        const wchar_t* hdr = L"Icy-MetaData: 1\r\n";
        if (!WinHttpSendRequest(req_, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req_, nullptr)) {
            log("custom-radio: connect failed for '%s' (error %lu)", narrow(url).c_str(), GetLastError());
            return 0;
        }
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &sz, WINHTTP_NO_HEADER_INDEX);
        return status;
    }

    std::wstring header(const wchar_t* name)
    {
        wchar_t buf[512] = {};
        DWORD sz = sizeof(buf);
        if (!WinHttpQueryHeaders(req_, WINHTTP_QUERY_CUSTOM, name, buf, &sz, WINHTTP_NO_HEADER_INDEX))
            return {};
        return buf;
    }

    std::wstring content_type()
    {
        wchar_t buf[256] = {};
        DWORD sz = sizeof(buf);
        if (!WinHttpQueryHeaders(req_, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, buf, &sz,
                                 WINHTTP_NO_HEADER_INDEX))
            return {};
        return lower(buf);
    }

    // Blocking read of up to n bytes. 0 = closed/error.
    size_t read(void* dst, size_t n)
    {
        DWORD got = 0;
        if (!req_ || !WinHttpReadData(req_, dst, (DWORD)n, &got))
            return 0;
        return got;
    }

private:
    HINTERNET ses_ = nullptr, con_ = nullptr, req_ = nullptr;
};

struct Mp3Stream : Source {
    HttpConn http;
    drmp3 mp3{};
    bool ok = false;
    int metaint = 0;
    int until_meta = 0;
    const std::atomic<int>* gen = nullptr;
    int my_gen = 0;

    // Raw body bytes with ICY metadata blocks removed.
    size_t raw_read(uint8_t* out, size_t n)
    {
        size_t total = 0;
        while (total < n) {
            if (gen && gen->load() != my_gen)
                return total;   // station changed: let the decoder bail out
            if (metaint > 0 && until_meta == 0) {
                uint8_t len = 0;
                if (http.read(&len, 1) != 1) return total;
                const size_t mlen = (size_t)len * 16;
                std::string meta(mlen, '\0');
                size_t got = 0;
                while (got < mlen) {
                    const size_t r = http.read(meta.data() + got, mlen - got);
                    if (!r) return total;
                    got += r;
                }
                parse_meta(meta);
                until_meta = metaint;
                continue;
            }
            size_t want = n - total;
            if (metaint > 0 && want > (size_t)until_meta) want = (size_t)until_meta;
            const size_t r = http.read(out + total, want);
            if (!r) return total;
            total += r;
            if (metaint > 0) until_meta -= (int)r;
        }
        return total;
    }

    void parse_meta(const std::string& m)
    {
        const size_t a = m.find("StreamTitle='");
        if (a == std::string::npos) return;
        const size_t b = m.find("';", a + 13);
        std::string t = m.substr(a + 13, b == std::string::npos ? std::string::npos : b - (a + 13));
        if (!t.empty() && t != title) { title = t; title_changed = true; }
    }

    static size_t on_read(void* user, void* out, size_t n)
    {
        return static_cast<Mp3Stream*>(user)->raw_read(static_cast<uint8_t*>(out), n);
    }

    ~Mp3Stream() override { if (ok) drmp3_uninit(&mp3); }

    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drmp3_read_pcm_frames_s16(&mp3, f, o) : 0; }
};

// Pulls the first stream URL out of an .m3u / .pls playlist body.
std::string playlist_first_url(const std::string& body)
{
    size_t pos = 0;
    while (pos < body.size()) {
        size_t e = body.find_first_of("\r\n", pos);
        if (e == std::string::npos) e = body.size();
        std::string line = body.substr(pos, e - pos);
        pos = e + 1;
        const size_t eq = line.find('=');
        if (line.rfind("File", 0) == 0 && eq != std::string::npos) line = line.substr(eq + 1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.rfind("http://", 0) == 0 || line.rfind("https://", 0) == 0) return line;
    }
    return {};
}

std::unique_ptr<Source> open_stream(std::string url, LogFn log, const std::atomic<int>* gen, int my_gen)
{
    for (int hop = 0; hop < 2; ++hop) {
        auto s = std::make_unique<Mp3Stream>();
        const DWORD status = s->http.open(widen(url), log);
        if (status == 0) return nullptr;
        if (status >= 400) {
            log("custom-radio: station returned HTTP %lu: %s", status, url.c_str());
            return nullptr;
        }
        const std::wstring ct = s->http.content_type();
        const bool is_playlist = ct.find(L"mpegurl") != std::wstring::npos || ct.find(L"scpls") != std::wstring::npos ||
                                 ct.find(L"x-pls") != std::wstring::npos;
        if (is_playlist) {
            std::string body;
            char buf[4096];
            size_t r;
            while (body.size() < 65536 && (r = s->http.read(buf, sizeof buf)) > 0) body.append(buf, r);
            const std::string next = playlist_first_url(body);
            if (next.empty()) { log("custom-radio: playlist had no stream URL: %s", url.c_str()); return nullptr; }
            log("custom-radio: playlist -> %s", next.c_str());
            url = next;
            continue;
        }
        if (ct.find(L"ogg") != std::wstring::npos || ct.find(L"aac") != std::wstring::npos ||
            ct.find(L"mp4") != std::wstring::npos) {
            log("custom-radio: unsupported stream format '%s' (MP3 streams only): %s", narrow(ct).c_str(), url.c_str());
            return nullptr;
        }
        const std::wstring mi = s->http.header(L"icy-metaint");
        s->metaint = mi.empty() ? 0 : _wtoi(mi.c_str());
        s->until_meta = s->metaint;
        s->gen = gen;
        s->my_gen = my_gen;
        const std::wstring icy_name = s->http.header(L"icy-name");
        if (!drmp3_init(&s->mp3, &Mp3Stream::on_read, nullptr, nullptr, nullptr, s.get(), nullptr)) {
            log("custom-radio: could not decode stream (not MP3?): %s", url.c_str());
            return nullptr;
        }
        s->ok = true;
        s->channels = s->mp3.channels;
        s->rate = s->mp3.sampleRate;
        if (s->channels == 0 || s->channels > 2 || s->rate == 0) return nullptr;
        if (s->title.empty() && !icy_name.empty()) { s->title = narrow(icy_name); s->title_changed = true; }
        log("custom-radio: stream connected (%u Hz, %u ch, metaint %d): %s", s->rate, s->channels, s->metaint, url.c_str());
        return s;
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------
// waveOut output
// ------------------------------------------------------------------------------------------
class Output {
public:
    static constexpr int kBuffers = 6;

    ~Output() { close(); }

    bool matches(unsigned ch, unsigned rate) const { return dev_ && ch == ch_ && rate == rate_; }

    bool open(unsigned ch, unsigned rate)
    {
        close();
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)ch;
        wf.nSamplesPerSec = rate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(ch * 2);
        wf.nAvgBytesPerSec = rate * wf.nBlockAlign;
        if (waveOutOpen(&dev_, WAVE_MAPPER, &wf, (DWORD_PTR)event_, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
            dev_ = nullptr;
            return false;
        }
        ch_ = ch;
        rate_ = rate;
        frames_per_buf_ = rate / 20;   // 50 ms per buffer, ~300 ms queued
        for (auto& b : bufs_) {
            b.data.assign((size_t)frames_per_buf_ * ch, 0);
            b.hdr = WAVEHDR{};
            b.hdr.lpData = reinterpret_cast<LPSTR>(b.data.data());
            b.hdr.dwBufferLength = (DWORD)(b.data.size() * 2);
            waveOutPrepareHeader(dev_, &b.hdr, sizeof(WAVEHDR));
            b.hdr.dwFlags |= WHDR_DONE;   // free
        }
        paused_ = false;
        need_reopen_ = false;
        return true;
    }

    bool need_reopen() const { return need_reopen_; }

    void close()
    {
        if (dev_) {
            waveOutReset(dev_);
            for (auto& b : bufs_) waveOutUnprepareHeader(dev_, &b.hdr, sizeof(WAVEHDR));
            waveOutClose(dev_);
            dev_ = nullptr;
        }
        if (event_) { CloseHandle(event_); event_ = nullptr; }
        need_reopen_ = false;
    }

    void pause()
    {
        if (dev_ && !paused_) { waveOutPause(dev_); paused_ = true; }
    }
    void resume()
    {
        if (dev_ && paused_) { waveOutRestart(dev_); paused_ = false; }
    }
    void flush()
    {
        if (dev_) waveOutReset(dev_);   // marks all queued buffers done
        game_feed_flush();              // the game's copy too: play the new audio at once
    }

    // Returns a free buffer's sample pointer, or nullptr after waiting up to wait_ms.
    int16_t* acquire(int wait_ms, size_t* frames)
    {
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (auto& b : bufs_) {
                if (b.hdr.dwFlags & WHDR_DONE) {
                    cur_ = &b;
                    *frames = frames_per_buf_;
                    return b.data.data();
                }
            }
            if (attempt == 0) WaitForSingleObject(event_, (DWORD)wait_ms);
        }
        return nullptr;
    }

    void submit(size_t frames, int volume, float extra = 1.0f, const SpatialParams& sp = {})
    {
        if (!cur_) return;
        // Balanced perceptual taper: avoids v*v crushing mid-slider volumes (-7.5 dB at 65%) to half loudness.
        const float vn = std::clamp(volume, 0, 100) / 100.0f;
        const float g = (vn <= 0.0f) ? 0.0f : vn * (0.38f + 0.62f * vn);
        const size_t n = frames * ch_;
        const float from = last_extra_, step = frames ? (extra - from) / (float)frames : 0.f;
        auto gain_at = [&](size_t f) { return g * (from + step * (float)f); };
        if (ch_ == 2) {
            dsp_.prepare(rate_);
            dsp_.process(cur_->data.data(), frames, sp, gain_at);
        } else {
            for (size_t f = 0; f < frames; ++f)
                for (unsigned c = 0; c < ch_; ++c) cur_->data[f * ch_ + c] = (int16_t)(cur_->data[f * ch_ + c] * gain_at(f));
        }
        last_extra_ = extra;
        cur_->hdr.dwBufferLength = (DWORD)(n * 2);
        cur_->hdr.dwFlags &= ~WHDR_DONE;
        if (waveOutWrite(dev_, &cur_->hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            cur_->hdr.dwFlags |= WHDR_DONE;
            need_reopen_ = true;
        }
        cur_ = nullptr;
    }

private:
    float last_extra_ = 1.0f;
    SpatialDsp dsp_;
    struct Buf {
        std::vector<int16_t> data;
        WAVEHDR hdr{};
    };
    HWAVEOUT dev_ = nullptr;
    HANDLE event_ = nullptr;
    unsigned ch_ = 0, rate_ = 0;
    size_t frames_per_buf_ = 0;
    Buf bufs_[kBuffers];
    Buf* cur_ = nullptr;
    bool paused_ = false;
    bool need_reopen_ = false;
};

// Evens out how loud songs are (level.hpp): the song's gain glides to its target (a measurement can
// arrive while it plays), and a limiter keeps a raised quiet song from clipping. Stereo 16-bit in place.
struct Leveler {
    bool on = false;
    float target = 1.0f, cur = 1.0f, lim = 1.0f;
    unsigned rate = 48000;
    void start(float db, unsigned r)
    {
        on = true;
        rate = r ? r : 48000;
        target = cur = std::pow(10.0f, db / 20.0f);
        lim = 1.0f;
    }
    void change(float db) { target = std::pow(10.0f, db / 20.0f); }
    void process(int16_t* b, size_t frames)
    {
        if (!on) return;
        const float glide = 1.0f - std::exp(-1.0f / (0.2f * rate));     // ~200 ms to a new gain
        const float release = 1.0f - std::exp(-1.0f / (0.25f * rate));  // limiter lets go in ~250 ms
        const float ceiling = 0.95f * 32767.0f;
        for (size_t f = 0; f < frames; ++f) {
            cur += (target - cur) * glide;
            const float l = b[f * 2] * cur, r = b[f * 2 + 1] * cur;
            const float pk = std::max(std::fabs(l), std::fabs(r));
            if (pk * lim > ceiling) lim = ceiling / pk;
            else lim += (1.0f - lim) * release;
            b[f * 2] = (int16_t)std::clamp(l * lim, -32768.0f, 32767.0f);
            b[f * 2 + 1] = (int16_t)std::clamp(r * lim, -32768.0f, 32767.0f);
        }
    }
};

} // namespace

bool level_measure_song(const std::string& key, double* lufs, double* peak, const std::atomic<bool>& stop)
{
    std::unique_ptr<Source> s;
    if (key.rfind("f:", 0) == 0) {
        s = open_file(widen(key.substr(2)));
    } else if (key.rfind("yt:", 0) == 0) {
        std::wstring path;
        const std::string id = key.substr(3);
        if (!yt_cached(id, path)) return false;
        YtTrack tmp;
        tmp.id = id;
        auto y = std::make_unique<YtSource>(std::move(tmp), narrow(path), false);
        if (!y->ok) return false;
        s = std::move(y);
    }
    if (!s || !s->rate || !s->channels) return false;
    LoudnessMeter m;
    m.reset(s->rate, s->channels);
    std::vector<int16_t> buf(4096 * 2);
    for (;;) {
        if (stop) return false;
        const size_t n = s->read(buf.data(), 4096);
        if (!n) break;
        m.add(buf.data(), n);
    }
    if (m.seconds() < 1.0) return false;
    *lufs = m.integrated();
    *peak = m.peak();
    return true;
}

// ------------------------------------------------------------------------------------------
// RadioEngine
// ------------------------------------------------------------------------------------------
void RadioEngine::start(LogFn log, std::vector<Station> stations, std::vector<std::wstring> local_files,
                        bool shuffle, int volume, int start_station)
{
    log_ = log;
    stations_ = std::move(stations);
    files_ = std::move(local_files);
    shuffle_ = shuffle;
    volume_ = std::clamp(volume, 0, 100);
    if (start_station < 0 || start_station >= (int)stations_.size()) start_station = 0;
    station_ = start_station;
    {
        std::lock_guard<std::mutex> lk(yt_mu_);
        yt_.assign(stations_.size(), {});
        yt_state_.assign(stations_.size(), 0);
    }
    quit_ = false;
    thread_ = std::thread([this] { worker(); });
}

void RadioEngine::stop()
{
    quit_ = true;
    station_gen_++;
    if (thread_.joinable()) thread_.join();
}

void RadioEngine::set_playing(bool p) { playing_ = p; }

void RadioEngine::next_station()
{
    if (stations_.empty()) return;
    seek_ms_ = 0;
    station_ = (station_.load() + 1) % (int)stations_.size();
    station_gen_++;
}

void RadioEngine::prev_station()
{
    if (stations_.empty()) return;
    seek_ms_ = 0;
    const int n = (int)stations_.size();
    station_ = (station_.load() + n - 1) % n;
    station_gen_++;
}

void RadioEngine::set_shuffle(bool on)
{
    shuffle_ = on;
    reshuffle_req_ = true;
    if (is_spotify(station_.load())) spotify_set_shuffle(on);
}

void RadioEngine::next_track()
{
    seek_ms_ = 0;
    if (is_spotify(station_.load())) { spotify_next(); return; }
    if (is_stream(station_.load())) { next_station(); return; }
    track_cmd_ = 0;
    station_gen_++;
}

void RadioEngine::prev_track()
{
    seek_ms_ = 0;
    if (is_spotify(station_.load())) { spotify_prev(); return; }
    if (is_stream(station_.load())) { prev_station(); return; }
    track_cmd_ = 2;
    station_gen_++;
}

void RadioEngine::heartbeat() { hb_ms_ = GetTickCount64(); }

void RadioEngine::set_tracks(int station, std::vector<YtTrack> tracks)
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    if (station < 0 || station >= (int)yt_.size()) return;
    yt_state_[station] = tracks.empty() ? 2 : 1;
    std::vector<std::string> ids;
    for (const YtTrack& t : tracks) {
        if (t.id.size() == 11) ids.push_back(t.id);
    }
    if (!ids.empty()) level_note_youtube(ids);
    yt_[station] = std::move(tracks);
    reshuffle_req_ = true;
}

void RadioEngine::play_track_now(int station, YtTrack track)
{
    if (track.id.size() == 11) level_note_youtube({track.id});
    {
        std::lock_guard<std::mutex> lk(yt_mu_);
        if (station < 0 || station >= (int)yt_.size()) return;
        yt_play_now_ = track;
        has_play_now_ = true;
        yt_[station] = {std::move(track)};
        yt_state_[station] = 1;
    }
    hold_queue_.store(false, std::memory_order_release);
    reshuffle_req_ = true;
    seek_ms_ = 0;
    track_cmd_ = 0;
    station_ = station;
    station_gen_.fetch_add(1);
}

void RadioEngine::append_track(int station, YtTrack track)
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    if (station < 0 || station >= (int)yt_.size()) return;
    if (track.id.size() == 11) level_note_youtube({track.id});
    yt_[station].push_back(std::move(track));
    yt_state_[station] = 1;
    yt_append_req_ = true;
}

void RadioEngine::clear_playback()
{
    seek_ms_ = 0;
    {
        std::lock_guard<std::mutex> lk(yt_mu_);
        has_play_now_ = false;
    }
    station_gen_.fetch_add(1);
    np_pos_ = 0;
    np_len_ = 0;
    np_rate_ = 0;
    {
        std::lock_guard<std::mutex> tlk(title_mx_);
        np_ = NowPlaying{};
    }
    title_seq_.fetch_add(1);
}

void RadioEngine::push_queue_track(YtTrack track)
{
    if (track.id.size() == 11) level_note_youtube({track.id});
    std::lock_guard<std::mutex> lk(yt_mu_);
    yt_queue_.push_back(std::move(track));
}

void RadioEngine::set_queue_tracks(std::vector<YtTrack> tracks)
{
    if (!tracks.empty()) {
        std::vector<std::string> ids;
        ids.reserve(tracks.size());
        for (const auto& t : tracks) {
            if (t.id.size() == 11) ids.push_back(t.id);
        }
        if (!ids.empty()) level_note_youtube(ids);
    }
    std::lock_guard<std::mutex> lk(yt_mu_);
    yt_queue_ = std::move(tracks);
}

void RadioEngine::clear_queue_tracks()
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    yt_queue_.clear();
}

void RadioEngine::remove_queue_track(size_t idx)
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    if (idx < yt_queue_.size()) {
        yt_queue_.erase(yt_queue_.begin() + static_cast<ptrdiff_t>(idx));
    }
}

void RadioEngine::move_queue_track(size_t idx, int delta)
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    if (yt_queue_.empty() || idx >= yt_queue_.size()) return;
    if (delta < 0 && idx > 0) {
        std::swap(yt_queue_[idx], yt_queue_[idx - 1]);
    } else if (delta > 0 && idx + 1 < yt_queue_.size()) {
        std::swap(yt_queue_[idx], yt_queue_[idx + 1]);
    }
}

std::vector<YtTrack> RadioEngine::get_tracks(int station)
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    if (station < 0 || station >= (int)yt_.size()) return {};
    return yt_[station];
}

void RadioEngine::seek_by(int ms)
{
    if (is_spotify(station_.load())) spotify_seek_by(ms);
    else seek_ms_ += ms;
}

void RadioEngine::seek_to(int ms)
{
    const int target = std::max(0, ms);
    if (is_spotify(station_.load())) spotify_seek_to(target);
    else {
        seek_ms_.store(0, std::memory_order_relaxed);
        seek_to_ms_.store(target, std::memory_order_release);
    }
}


void RadioEngine::change_volume(int d) { volume_ = std::clamp(volume_.load() + d, 0, 100); }

std::wstring RadioEngine::station_name(int i) const
{
    return (i >= 0 && i < (int)stations_.size()) ? stations_[i].name : L"";
}

void RadioEngine::publish_title(const std::string& text, const std::string& song, const std::string& artist, uint64_t qid)
{
    std::lock_guard<std::mutex> lk(title_mx_);
    if (text == np_.text && song == np_.title && artist == np_.artist && qid == np_.qid) return;
    // Streams only send one line ("Artist - Title" usually): it becomes the title.
    np_.text = text;
    np_.title = song.empty() ? text : song;
    np_.artist = artist;
    np_.qid = qid;
    title_seq_++;
}

NowPlaying RadioEngine::now_playing() const
{
    NowPlaying n;
    {
        std::lock_guard<std::mutex> lk(title_mx_);
        n = np_;
    }
    if (const unsigned r = np_rate_.load()) {
        // ~300 ms of audio is queued in the device ahead of what is heard.
        n.pos_s = std::max(0.0, (double)np_pos_.load() / r - 0.3);
        n.len_s = (double)np_len_.load() / r;
    }
    return n;
}

void RadioEngine::worker()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Output out;
    std::unique_ptr<Source> src;
    int src_gen = -1;
    int src_station = -1;
    unsigned cur_rate_ = 0;

    std::mt19937 rng((unsigned)GetTickCount64());
    std::vector<size_t> order;
    size_t order_pos = 0;
    size_t cur_pos = 0;          // order index of the file now playing
    uint64_t played = 0;         // frames of the current file sent to the device
    int order_station = -1;
    auto track_count = [&](int st) -> size_t {
        if (st < 0 || st >= (int)stations_.size()) return 0;
        if (!stations_[st].youtube) return files_.size();
        std::lock_guard<std::mutex> lk(yt_mu_);
        return yt_[st].size();
    };
    auto reshuffle = [&] {
        order_station = station_.load();
        order.resize(track_count(order_station));
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        if (shuffle_) std::shuffle(order.begin(), order.end(), rng);
        order_pos = 0;
        // A YouTube station starts on a song that is already downloaded, if there is one, so it
        // plays at once (the rest download while it plays).
        if (shuffle_ && order_station >= 0 && order_station < (int)stations_.size() && stations_[order_station].youtube) {
            std::lock_guard<std::mutex> lk(yt_mu_);
            const std::vector<YtTrack>& tr = yt_[order_station];
            std::wstring path;
            for (size_t k = 0; k < order.size() && k < 2000; ++k)
                if (order[k] < tr.size() && yt_cached(tr[order[k]].id, path)) {
                    std::swap(order[0], order[k]);
                    break;
                }
        }
    };
    reshuffle();

    auto paused_since = std::chrono::steady_clock::now();
    bool was_playing = false;
    int fail_streak = 0;
    int yt_fails = 0;   // YouTube songs in a row that gave no sound

    unsigned spot_song = 0;
    int spot_media = 0;
    Leveler lev;
    bool lev_known = true;                // the playing song's gain is known (or it isn't leveled)
    unsigned long long lev_poll = 0;
    while (!quit_) {
        if (stations_.empty()) { Sleep(200); continue; }

        // Spotify plays its own audio: the engine only steers it and reports its song.
        const int cur_st = station_.load();
        const bool spot = is_spotify(cur_st);
        const int media = spot ? stations_[cur_st].media : 0;
        spotify_set_active(media);
        if (media != spot_media) { spot_media = media; spot_song = 0; }   // coming back shows its song again
        if (!spot) spotcap_set(false, 0.0f);
        static bool s_prev_hb_alive = false;
        static bool s_ext_playing_before_hb_loss = false;
        const bool hb_alive = (GetTickCount64() - hb_ms_.load() <= 120ULL);
        if (spot) {
            if (src) { src.reset(); out.flush(); src_gen = -1; src_station = -1; }
            if (was_playing) { out.pause(); was_playing = false; }
            const SpotifyState sp = spotify_state();
            // The game suspends script-thread fibers immediately when the Pause Menu or Pause Map opens; 120 ms heartbeat timeout
            // fires an immediate explicit Pause (0 ms debounce) so zero music plays or leaks in Pause/Map, and resumes
            // on unpause ONLY if playback was active right before Pause/Map opened!
            const bool want_spot_play = playing_ && hb_alive;
            if (s_prev_hb_alive && !hb_alive) {
                s_ext_playing_before_hb_loss = playing_ && (!sp.found || sp.playing);
                if (s_ext_playing_before_hb_loss) {
                    spotify_pause_explicit();
                } else {
                    spotify_set_playing(false);
                }
            } else if (!s_prev_hb_alive && hb_alive) {
                if (s_ext_playing_before_hb_loss && playing_) {
                    spotify_resume_explicit();
                } else {
                    spotify_set_playing(want_spot_play);
                }
                s_ext_playing_before_hb_loss = false;
            } else {
                spotify_set_playing(want_spot_play);
            }
            s_prev_hb_alive = hb_alive;
            const float v = std::clamp(volume_.load(), 0, 100) / 100.0f;
            const float v_gain = (v <= 0.0f) ? 0.0f : v * (0.38f + 0.62f * v);
            // Through the game: Spotify/Apple Music sound is recorded and fed to Custom like local music, and the app
            // itself is kept pre-clamped at kSpotifyQuietVolume (-86 dB) even while paused/loading/cutscene so
            // spotcap_set(false) never restores 100% desktop volume and leaks music before async GSMTC Pause lands.
            const bool feed = game_feed_.load() && (media >= 1 && media <= 3);
            spotcap_set_target(media);
            spotcap_set(feed, v_gain);
            spotify_set_volume(feed && !spotcap_failed() ? kSpotifyQuietVolume : v_gain * gain_.load());
            const char* app = (media == 3) ? "SoundCloud" : (media == 2 ? "Apple Music" : "Spotify");
            if (sp.target != media) {
                // The controller hasn't switched over yet: don't show the last app's song.
                np_len_ = 0; np_pos_ = 0; seek_ms_ = 0;
                Sleep(50);
                continue;
            }
            if (!sp.found && spot_song != ~0u) {
                spot_song = ~0u;
                publish_title(app, app, std::string("Open ") + app + " to play");
            }
            if (sp.found && sp.song_id != spot_song) {
                spot_song = sp.song_id;
                if (sp.title.empty()) {
                    log_("custom-radio: [%s] nothing loaded in the player yet", app);
                    publish_title(app, app, std::string("Play a song in ") + app);
                } else {
                    const std::string text = sp.artist.empty() ? sp.title : sp.artist + " - " + sp.title;
                    log_("custom-radio: [%s] %s", app, text.c_str());
                    publish_title(text, sp.title, sp.artist);
                }
            }
            np_rate_ = 1000;
            np_len_ = (unsigned long long)(sp.len_s * 1000);
            np_pos_ = (unsigned long long)(sp.pos_s * 1000) + 300;   // now_playing() takes the output delay off
            seek_ms_ = 0;
            Sleep(50);
            continue;
        }

        s_prev_hb_alive = hb_alive;
        if (!playing_ || !hb_alive) {
            if (was_playing) {
                out.pause();
                out.flush();
                paused_since = std::chrono::steady_clock::now();
                was_playing = false;
            }
            // Live streams can't really pause: drop the connection after 3 s and reconnect on resume.
            if (src && is_stream(src_station) &&
                std::chrono::steady_clock::now() - paused_since > std::chrono::seconds(3)) {
                src.reset();
                out.flush();
            }
            Sleep(30);
            continue;
        }

        const int gen = station_gen_.load();
        const int st = station_.load();
        if (reshuffle_req_.exchange(false) || st != order_station) reshuffle();
        if (yt_append_req_.exchange(false) && st >= 0 && st < (int)stations_.size() && stations_[st].youtube) {
            std::lock_guard<std::mutex> lk(yt_mu_);
            const size_t ntr = yt_[st].size();
            for (size_t i = 0; i < ntr; ++i) {
                if (std::find(order.begin(), order.end(), i) == order.end()) {
                    order.push_back(i);
                }
            }
        }
        if (!src || gen != src_gen || st != src_station) {
            const bool user_change = src && (gen != src_gen || st != src_station);
            src.reset();
            if (user_change) out.flush();
            const Station& s = stations_[st];
            if (s.youtube) {
                const bool queue_held = hold_queue_.load(std::memory_order_acquire);
                bool have_explicit_q = false;
                bool have_play_now = false;
                int state;
                {
                    std::lock_guard<std::mutex> lk(yt_mu_);
                    have_play_now = has_play_now_;
                    have_explicit_q = !queue_held && !yt_queue_.empty();
                    state = yt_state_[st];
                }
                if (!have_play_now && (queue_held || (state != 1 && !have_explicit_q))) {
                    // Direct track is resolving (typically ~400ms) or playlist loading: wait briefly without touching yt_queue_!
                    for (int i = 0; i < 16 && !quit_ && station_gen_.load() == gen && station_.load() == st &&
                                    (hold_queue_.load(std::memory_order_acquire) || state != 1); ++i) {
                        Sleep(25);
                    }
                    src_gen = -1;
                    continue;
                }
                const bool prev_req = (track_cmd_.exchange(0) == 2 && st == src_station);
                if (prev_req && !have_explicit_q && !have_play_now) {
                    const bool restart = cur_rate_ && played > (uint64_t)cur_rate_ * 3;
                    order_pos = restart ? cur_pos : (cur_pos > 0 ? cur_pos - 1 : 0);
                }
                for (size_t tries = 0; tries < std::max<size_t>(std::min<size_t>(order.size(), 5), 5) && !src && !quit_; ++tries) {
                    YtTrack t, next;
                    bool from_explicit = false;
                    {
                        std::lock_guard<std::mutex> lk(yt_mu_);
                        if (has_play_now_) {
                            t = std::move(yt_play_now_);
                            has_play_now_ = false;
                            if (!yt_queue_.empty()) next = yt_queue_.front();
                            from_explicit = true;
                        } else if (!prev_req && !hold_queue_.load(std::memory_order_acquire) && !yt_queue_.empty()) {
                            t = std::move(yt_queue_.front());
                            yt_queue_.erase(yt_queue_.begin());
                            if (!yt_queue_.empty()) next = yt_queue_.front();
                            from_explicit = true;
                        }
                    }
                    if (!from_explicit) {
                        if (order_pos >= order.size()) reshuffle();
                        if (order.empty()) break;
                        cur_pos = order_pos;
                        bool stale = false;   // the list changed under the play order
                        {
                            std::lock_guard<std::mutex> lk(yt_mu_);
                            if (order[order_pos] >= yt_[st].size()) {
                                stale = true;
                            } else {
                                t = yt_[st][order[order_pos]];
                                if (order_pos + 1 < order.size() && order[order_pos + 1] < yt_[st].size())
                                    next = yt_[st][order[order_pos + 1]];
                            }
                        }
                        if (stale) { reshuffle(); continue; }   // reshuffle() takes yt_mu_ itself
                        ++order_pos;
                    }
                    // Pre-warm the next track's direct stream URL in the background (~180ms pure HTTP, zero yt-dlp CPU spike!)
                    if (!next.id.empty() && next.stream_url.empty()) {
                        std::thread([next]() mutable {
                            yt_warm_stream_url(next);
                        }).detach();
                    }
                    const std::string t_name = t.title;
                    src = open_youtube(std::move(t), log_);
                    if (!src) { log_("custom-radio: skipped %s (couldn't play it)", t_name.c_str()); continue; }
                    np_len_ = src->length();
                    np_rate_ = src->rate;
                    np_pos_ = 0;
                    // Publish immediately once open_youtube starts so title/qid are up-to-date while buffering
                    src->title_changed = false;
                    publish_title(src->title, src->song, src->artist, src->qid);
                }
            } else if (s.url.empty()) {
                // "Previous": restart the current file if it has played > 3 s, else step back one.
                if (track_cmd_.exchange(0) == 2 && st == src_station) {
                    const bool restart = cur_rate_ && played > (uint64_t)cur_rate_ * 3;
                    order_pos = restart ? cur_pos : (cur_pos > 0 ? cur_pos - 1 : 0);
                }
                // Local music: next file in the play order; skip unreadable files.
                for (size_t tries = 0; tries < files_.size() && !src; ++tries) {
                    if (order_pos >= order.size()) reshuffle();
                    cur_pos = order_pos;
                    const std::wstring& f = files_[order[order_pos++]];
                    src = open_file(f);
                    if (!src) { log_("custom-radio: skipped unreadable file %s", narrow(f).c_str()); continue; }
                    np_len_ = src->length();
                    np_rate_ = src->rate;
                    np_pos_ = 0;
                }
            } else {
                src = open_stream(s.url, log_, &station_gen_, gen);
            }
            src_gen = gen;
            src_station = st;
            if (!src) {
                ++fail_streak;
                if (fail_streak == 1 || fail_streak % 10 == 0)
                    log_("custom-radio: station '%s' unavailable, retrying", narrow(s.name).c_str());
                for (int i = 0; i < 60 && !quit_ && station_gen_.load() == gen && station_.load() == st; ++i) Sleep(50);
                src_gen = -1;
                continue;
            }
            fail_streak = 0;
            played = 0;
            seek_ms_ = 0;
            seek_to_ms_ = -1;
            cur_rate_ = src->rate;
            lev.on = false;
            lev_known = true;
            if (level_on() && !src->level_key.empty()) {
                float db = 0.0f;
                std::string why;
                lev_known = level_gain(src->level_key, src->has_tags ? &src->tags : nullptr, &db, &why);
                lev.start(lev_known ? db : 0.0f, src->rate);
                lev_poll = GetTickCount64();
                if (lev_known) log_("level: %s: %s, gain %+.1f dB", src->title.c_str(), why.c_str(), db);
                else log_("level: %s: %s", src->title.c_str(), why.c_str());
            }
            log_("custom-radio: [%s] %s", narrow(s.name).c_str(), src->title.c_str());
            src->title_changed = false;
            publish_title(src->title, src->song, src->artist, src->qid);
            if (!out.matches(2, src->rate) && !out.open(2, src->rate)) {
                log_("custom-radio: could not open audio output (%u Hz, %u ch)", src->rate, src->channels);
                src.reset();
                Sleep(1000);
                continue;
            }
        }

        // A YouTube song still starting: check again shortly, so switching station still works at once.
        if (src->waiting()) {
            Sleep(20);
            continue;
        }

        if (!was_playing) { out.resume(); was_playing = true; }

        // Scrubbing: move through the current song (local files / YouTube).
        const int abs_ms = seek_to_ms_.exchange(-1);
        const int rel_ms = seek_ms_.exchange(0);
        if ((abs_ms >= 0 || rel_ms != 0) && !is_stream(src_station) && src->rate) {
            const int64_t target = (abs_ms >= 0)
                ? ((int64_t)abs_ms * src->rate / 1000)
                : std::max<int64_t>(0, (int64_t)played + ((int64_t)rel_ms * src->rate / 1000));
            const uint64_t len = src->length();
            if (len && (uint64_t)target >= len) {
                src.reset();            // past the end: next song
                out.flush();
                continue;
            }
            if (src->seek((uint64_t)target)) {
                out.flush();
                played = (uint64_t)target;
                np_pos_ = played;
                const unsigned pos = (unsigned)(played / src->rate), tot = (unsigned)(len / src->rate);
                log_("custom-radio: %s to %u:%02u / %u:%02u", (abs_ms >= 0 ? "seek" : (rel_ms > 0 ? "forward" : "back")),
                     pos / 60, pos % 60, tot / 60, tot % 60);
            }
        }

        const bool in_game_feed = game_feed_.load();
        if (in_game_feed && game_audio_custom_heard(1200) && game_audio_ring_lag_ms() > 1450u) {
            Sleep(15);
            continue;
        }
        size_t frames = 0;
        int16_t* buf = out.acquire(100, &frames);
        static thread_local std::vector<int16_t> s_fallback_buf;
        static thread_local int s_acq_stalls = 0;
        bool using_fallback = false;
        if (!buf || out.need_reopen()) {
            if (!buf) ++s_acq_stalls;
            if (out.need_reopen() || s_acq_stalls >= 6) {
                s_acq_stalls = 0;
                if (!out.open(2, src->rate) && in_game_feed) {
                    using_fallback = true;
                }
            }
            if (!buf && !using_fallback) {
                if (in_game_feed && s_acq_stalls >= 2) using_fallback = true;
                else continue;
            }
        } else {
            s_acq_stalls = 0;
        }
        if (using_fallback) {
            frames = src->rate / 20;
            s_fallback_buf.resize(frames * 2);
            buf = s_fallback_buf.data();
        }
        size_t got = 0;
        while (got < frames) {
            const size_t r = src->read(buf + got * src->channels, frames - got);
            if (r == 0) break;
            got += r;
        }
        // The device is always stereo (so the sound can be placed left/right): widen a mono source.
        if (src->channels == 1)
            for (size_t f = got; f-- > 0;) buf[f * 2] = buf[f * 2 + 1] = buf[f];
        // Loudness: a measurement that arrives while the song plays glides in.
        if (!lev_known && GetTickCount64() - lev_poll > 500) {
            lev_poll = GetTickCount64();
            float db = 0.0f;
            std::string why;
            if (level_gain(src->level_key, src->has_tags ? &src->tags : nullptr, &db, &why)) {
                lev_known = true;
                lev.change(db);
                log_("level: %s: %s, gain now %+.1f dB", src->title.c_str(), why.c_str(), db);
            }
        }
        lev.process(buf, got);
        if (src->title_changed) {
            src->title_changed = false;
            log_("custom-radio: [%s] %s", narrow(stations_[src_station].name).c_str(), src->title.c_str());
            publish_title(src->title, src->song, src->artist, src->qid);
        }
        if (got > 0) {
            if (in_game_feed) {
                const float v = std::clamp(volume_.load(), 0, 100) / 100.0f;
                const float v_gain = (v <= 0.0f) ? 0.0f : v * (0.38f + 0.62f * v);
                game_feed_push(buf, got, src->rate, v_gain);
                if (using_fallback) {
                    Sleep(35);
                } else if (game_audio_custom_heard(1200) && game_audio_ring_lag_ms() < 820u) {
                    // Keep >=820ms buffered ahead of the game's ~550ms XApu prefetch bursts so local/YT tracks never starve.
                } else {
                    out.submit(got, 0, 0.0f);   // silent: the output keeps time
                }
            } else {
                const float v = std::clamp(volume_.load(), 0, 100) / 100.0f;
                static thread_local std::vector<float> s_pc_bass;
                s_pc_bass.resize(got * 2);
                constexpr float kInvI16 = 1.0f / 32768.0f;
                for (size_t bi = 0; bi < got * 2; ++bi) s_pc_bass[bi] = buf[bi] * kInvI16;
                game_audio_feed_bass_pcm(s_pc_bass.data(), got, src->rate, (0.42f + 0.48f * v) * std::clamp(gain_.load(), 0.0f, 1.05f));
                out.submit(got, volume_.load(), gain_.load(), spatial());
            }
            played += got;
            np_pos_ = played;
        }
        if (got < frames && station_gen_.load() == src_gen) {
            // A YouTube song that gave no sound at all: say so, and don't race through the playlist.
            if (stations_[src_station].youtube && played == 0) {
                log_("custom-radio: [%s] %s didn't play (YouTube refused it, or it's unavailable)",
                     narrow(stations_[src_station].name).c_str(), src->title.c_str());
                if (++yt_fails % 5 == 0) {
                    log_("custom-radio: %d YouTube songs in a row didn't play; waiting 10 s", yt_fails);
                    for (int i = 0; i < 200 && !quit_ && station_gen_.load() == src_gen && station_.load() == src_station; ++i)
                        Sleep(50);
                }
            } else if (played > 0) {
                yt_fails = 0;
            }
            // Track finished (local) or stream dropped: open the next one.
            if (is_stream(src_station)) {
                log_("custom-radio: stream ended, reconnecting");
                Sleep(500);
            }
            src.reset();
        }
    }
    src.reset();
    out.close();
    CoUninitialize();
}

} // namespace fm
