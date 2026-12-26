// spotify.cpp  --  Spotify through Windows' media controls (SMTC) and the per-app volume mixer.
#include "spotify.hpp"
#include "spotify_capture.hpp"
#include "apple_uia.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <shellapi.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace fm {
namespace {

using namespace winrt::Windows::Media::Control;

LogFn g_log = nullptr;
std::mutex g_thumb_mu;
std::string g_thumb_key;
std::vector<uint8_t> g_thumb_bytes;
std::atomic<unsigned> g_thumb_seq{0};
bool g_in_helper = false;
SpotifyConfig g_cfg;
std::thread g_thread;
std::atomic<bool> g_quit{false};
std::mutex g_mu;
SpotifyState g_state;
enum : LONG { kCmdNext = 1, kCmdPrev = 2, kCmdShuffleOn = 3, kCmdShuffleOff = 4, kCmdResume = 5, kCmdPause = 6 };
std::deque<LONG> g_cmds;
std::atomic<int> g_target{0};          // 0 = none, 1 = Spotify, 2 = Apple Music, 3 = SoundCloud
std::atomic<bool> g_want_play{false};
std::string g_player[4] = {"auto", "auto", "auto", "auto"};
bool g_launch[4] = {true, true, true, true};
const char* const kName[4] = {"", "Spotify", "Apple Music", "SoundCloud"};
std::atomic<float> g_volume{1.0f};
std::atomic<int> g_seek_ms{0};
std::atomic<int> g_seek_to_ms{-1};
std::atomic<DWORD> g_game_pid{0};
std::mutex g_saved_vol_mu;
std::unordered_map<std::wstring, float> g_saved_mixer_vols;
std::unordered_map<std::wstring, float> read_watch_state_file();

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring lower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

bool is_spotify_app(const std::wstring& aumid) { return lower(aumid).find(L"spotify") != std::wstring::npos; }
bool is_apple_app(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    return a.find(L"applemusic") != std::wstring::npos || a.find(L"itunes") != std::wstring::npos;
}
bool is_soundcloud_app(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    return a.find(L"soundcloud") != std::wstring::npos || a.find(L"soundcouch") != std::wstring::npos;
}
bool is_app(int target, const std::wstring& aumid)
{
    if (target == 1) return is_spotify_app(aumid);
    if (target == 2) return is_apple_app(aumid);
    if (target == 3) return is_soundcloud_app(aumid);
    return false;
}

bool is_browser(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    // Apps that show web pages inside themselves (OBS, Discord, Teams, ...) use Edge's web view
    // (msedgewebview2.exe): those aren't a browser with the web player open.
    if (a.find(L"webview") != std::wstring::npos) return false;
    for (const wchar_t* b : {L"chrome", L"msedge", L"firefox", L"opera", L"brave", L"vivaldi", L"308046b0af4a39cb"})
        if (a.find(b) != std::wstring::npos) return true;
    return false;
}

// The player's process names in the Windows volume mixer.
std::vector<std::wstring> mixer_names(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    if (is_spotify_app(a)) return {L"spotify.exe", L"spotifyxboxgamebarwebview.exe"};
    if (is_apple_app(a)) return {L"amplibraryagent.exe", L"applemusic.exe", L"itunes.exe"};
    if (is_soundcloud_app(a)) return {L"soundcouch.exe", L"soundcloud.exe"};
    if (a.find(L"msedge") != std::wstring::npos) return {L"msedge.exe"};
    if (a.find(L"firefox") != std::wstring::npos || a.find(L"308046b0af4a39cb") != std::wstring::npos) return {L"firefox.exe"};
    if (a.find(L"opera") != std::wstring::npos) return {L"opera.exe"};
    if (a.find(L"brave") != std::wstring::npos) return {L"brave.exe"};
    if (a.find(L"vivaldi") != std::wstring::npos) return {L"vivaldi.exe"};
    return {L"chrome.exe"};
}

bool match_mixer_pid_or_exe(DWORD pid, const std::wstring& exe, const std::vector<std::wstring>& names, std::wstring& out_key)
{
    if (std::find(names.begin(), names.end(), exe) != names.end()) {
        out_key = exe;
        return true;
    }
    if (!pid || exe != L"msedgewebview2.exe") return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    struct PInfo { DWORD parent; std::wstring name; };
    std::unordered_map<DWORD, PInfo> procs;
    PROCESSENTRY32W pe{sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        procs[pe.th32ProcessID] = {pe.th32ParentProcessID, lower(pe.szExeFile)};
    }
    CloseHandle(snap);
    DWORD cur = pid;
    for (int hop = 0; hop < 5 && cur != 0; ++hop) {
        auto it = procs.find(cur);
        if (it == procs.end()) break;
        if (hop > 0 && std::find(names.begin(), names.end(), it->second.name) != names.end()) {
            out_key = it->second.name + L":webview";
            return true;
        }
        if (it->second.parent == cur) break;
        cur = it->second.parent;
    }
    return false;
}

// Sets (or, when v < 0, restores saved pre-mod volume / 1.0f) across all active render endpoints.
void set_mixer_volume(const std::vector<std::wstring>& names, float v, bool unmute = false)
{
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return;
    IMMDeviceCollection* devs = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs)) && devs) {
        UINT dc = 0;
        devs->GetCount(&dc);
        std::vector<std::wstring> restored_keys;
        for (UINT di = 0; di < dc; ++di) {
            IMMDevice* dev = nullptr;
            if (FAILED(devs->Item(di, &dev)) || !dev) continue;
            IAudioSessionManager2* mgr = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr))) && mgr) {
                IAudioSessionEnumerator* list = nullptr;
                if (SUCCEEDED(mgr->GetSessionEnumerator(&list)) && list) {
                    int count = 0;
                    list->GetCount(&count);
                    for (int i = 0; i < count; ++i) {
                        IAudioSessionControl* ctl = nullptr;
                        if (FAILED(list->GetSession(i, &ctl)) || !ctl) continue;
                        IAudioSessionControl2* ctl2 = nullptr;
                        if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&ctl2))) && ctl2) {
                            DWORD pid = 0;
                            ctl2->GetProcessId(&pid);
                            wchar_t path[MAX_PATH] = {};
                            if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                                DWORD n = MAX_PATH;
                                QueryFullProcessImageNameW(h, 0, path, &n);
                                CloseHandle(h);
                            }
                            std::wstring exe = lower(path);
                            exe = exe.substr(exe.find_last_of(L'\\') + 1);
                            std::wstring mix_key;
                            if (match_mixer_pid_or_exe(pid, exe, names, mix_key)) {
                                ISimpleAudioVolume* vol = nullptr;
                                if (SUCCEEDED(ctl->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&vol))) && vol) {
                                    float cur_v = 0.f;
                                    BOOL mute = FALSE;
                                    vol->GetMasterVolume(&cur_v);
                                    vol->GetMute(&mute);
                                    if (v < 0.0f) {
                                        float want = -1.0f;
                                        {
                                            std::lock_guard<std::mutex> lk(g_saved_vol_mu);
                                            auto it = g_saved_mixer_vols.find(mix_key);
                                            if (it != g_saved_mixer_vols.end()) want = it->second;
                                        }
                                        if (want < 0.0f) {
                                            auto disk = read_watch_state_file();
                                            auto dit = disk.find(mix_key);
                                            if (dit != disk.end()) want = dit->second;
                                            else if (cur_v <= 0.02f || mute) want = 1.0f;
                                        }
                                        if (want >= 0.0f && (cur_v <= 0.02f || cur_v < want - 0.005f || mute)) {
                                            vol->SetMasterVolume(std::clamp(want, 0.0f, 1.0f), nullptr);
                                            vol->SetMute(FALSE, nullptr);
                                            restored_keys.push_back(mix_key);
                                        } else if (unmute) {
                                            vol->SetMute(FALSE, nullptr);
                                        }
                                    } else {
                                        if (v < 0.99f) {
                                            float saved = 1.0f;
                                            {
                                                std::lock_guard<std::mutex> lk(g_saved_vol_mu);
                                                auto it = g_saved_mixer_vols.find(mix_key);
                                                if (it == g_saved_mixer_vols.end()) {
                                                    if (cur_v > 0.02f && !mute) {
                                                        g_saved_mixer_vols[mix_key] = cur_v;
                                                        saved = cur_v;
                                                    }
                                                } else {
                                                    saved = it->second;
                                                }
                                            }
                                            vol_watch_track(mix_key, saved);
                                        }
                                        const float target_v = std::clamp(v, 0.0f, 1.0f);
                                        if (std::fabs(cur_v - target_v) > 0.00001f) {
                                            vol->SetMasterVolume(target_v, nullptr);
                                        }
                                        if (unmute && mute) vol->SetMute(FALSE, nullptr);
                                    }
                                    vol->Release();
                                }
                            }
                            ctl2->Release();
                        }
                        ctl->Release();
                    }
                    list->Release();
                }
                mgr->Release();
            }
            dev->Release();
        }
        if (!restored_keys.empty()) {
            std::lock_guard<std::mutex> lk(g_saved_vol_mu);
            for (const auto& k : restored_keys) {
                g_saved_mixer_vols.erase(k);
                vol_watch_untrack(k);
            }
        }
        devs->Release();
    }
    en->Release();
}

std::vector<std::wstring> all_tracked_mixer_names()
{
    std::vector<std::wstring> out = {
        L"spotify.exe", L"spotifyxboxgamebarwebview.exe",
        L"applemusic.exe", L"amplibraryagent.exe", L"itunes.exe",
        L"soundcouch.exe", L"soundcloud.exe",
        L"chrome.exe", L"msedge.exe", L"brave.exe", L"firefox.exe", L"opera.exe", L"vivaldi.exe"
    };
    auto add_key = [&](const std::wstring& raw) {
        std::wstring k = raw;
        const size_t col = k.find(L":webview");
        if (col != std::wstring::npos) k.resize(col);
        if (!k.empty() && std::find(out.begin(), out.end(), k) == out.end()) out.push_back(k);
    };
    {
        std::lock_guard<std::mutex> lk(g_saved_vol_mu);
        for (const auto& kv : g_saved_mixer_vols) add_key(kv.first);
    }
    for (const auto& kv : read_watch_state_file()) add_key(kv.first);
    return out;
}

bool browser_has_service_tab(int target)
{
    struct SearchCtx {
        const wchar_t* needle;
        bool found;
    } ctx{target == 3 ? L"soundcloud" : (target == 2 ? L"apple music" : L"spotify"), false};
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<SearchCtx*>(lp);
        if (!IsWindowVisible(hw)) return TRUE;
        wchar_t title[512]{};
        if (GetWindowTextW(hw, title, 511) <= 0) return TRUE;
        if (lower(title).find(c->needle) != std::wstring::npos) {
            c->found = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

bool has_desktop_app_running(int target)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof pe};
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (target == 3) {
            if (!_wcsicmp(pe.szExeFile, L"soundcouch.exe") ||
                !_wcsicmp(pe.szExeFile, L"SoundCloud.exe")) {
                found = true;
                break;
            }
        } else if (target == 2) {
            if (!_wcsicmp(pe.szExeFile, L"AppleMusic.exe") ||
                !_wcsicmp(pe.szExeFile, L"AMPLibraryAgent.exe") ||
                !_wcsicmp(pe.szExeFile, L"iTunes.exe")) {
                found = true;
                break;
            }
        } else if (target == 1) {
            if (!_wcsicmp(pe.szExeFile, L"Spotify.exe")) {
                found = true;
                break;
            }
        }
    }
    CloseHandle(snap);
    return found;
}

// Picks the player session for the target: its app first (unless player=browser), preferring a Playing session.
GlobalSystemMediaTransportControlsSession pick(GlobalSystemMediaTransportControlsSessionManager const& mgr, int target)
{
    GlobalSystemMediaTransportControlsSession app{nullptr}, app_play{nullptr}, browser{nullptr}, browser_play{nullptr};
    if (target < 1 || target > 3) return app;
    for (auto const& s : mgr.GetSessions()) {
        std::wstring id;
        bool is_play = false;
        try {
            id = std::wstring{s.SourceAppUserModelId()};
            if (auto pb = s.GetPlaybackInfo()) {
                is_play = (pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
            }
        } catch (...) { continue; }
        if (is_app(target, id)) {
            if (!app) app = s;
            if (is_play && !app_play) app_play = s;
        } else if (is_browser(id)) {
            if (!browser) browser = s;
            if (is_play && !browser_play) browser_play = s;
        }
    }
    GlobalSystemMediaTransportControlsSession best_app = app_play ? app_play : app;
    GlobalSystemMediaTransportControlsSession best_br = browser_play ? browser_play : browser;
    if (g_player[target] == "app") return best_app;
    if (g_player[target] == "browser") return best_br;
    if (best_app) return best_app;
    // Never fall back to browser tabs (YouTube/videos) when the native Apple Music / Spotify / SoundCloud app is running.
    if (has_desktop_app_running(target)) return GlobalSystemMediaTransportControlsSession{nullptr};
    return (best_br && browser_has_service_tab(target)) ? best_br : GlobalSystemMediaTransportControlsSession{nullptr};
}

void launch_app(int target)
{
    if (target == 1) ShellExecuteW(nullptr, L"open", L"spotify:", nullptr, nullptr, SW_SHOWMINNOACTIVE);
    else if (target == 3) ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:AppsFolder\\SoundcloudLtd.SoundCloud-MusicAudio_2xc63xn306dnw!App", nullptr,
                                        SW_SHOWMINNOACTIVE);
    else ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:AppsFolder\\AppleInc.AppleMusicWin_nzyj5cx40ttqa!App", nullptr,
                       SW_SHOWMINNOACTIVE);
}

bool start_helper();

void queue(LONG c)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_cmds.push_back(c);
}

// One step of steering the Apple Music app through its window (see apple_uia.hpp).
struct AppleApp {
    bool on = false;              // the window reader is steering the app
    AppleUiaState ua;
    bool have = false;
    ULONGLONG next_poll = 0, next_press = 0;
    int pending = -1, presses = 0;
    float applied_vol = -1.f;
    bool last_want = false, first = true;
    std::wstring key;
    unsigned song_id = 0;
    double base_pos = 0;
    double last_ua_pos = -1.0;
    ULONGLONG base_tick = 0;
    ULONGLONG switch_grace_until = 0;
    bool logged_missing = false, said_shuffle = false;
};

void apple_leave(AppleApp& a)
{
    if (!a.on) return;
    if (a.have && a.ua.known_play && a.ua.playing) { apple_uia_play_pause(); Sleep(350); }
    set_mixer_volume({L"applemusic.exe", L"amplibraryagent.exe", L"itunes.exe"}, -1.0f);
    apple_uia_reset();
    const unsigned id = a.song_id;
    a = AppleApp{};
    a.song_id = id;
}

void apple_step(AppleApp& a, GlobalSystemMediaTransportControlsSessionManager const& mgr)
{
    const ULONGLONG now = GetTickCount64();
    if (!a.on) {
        a.on = true;
        L("media: Apple Music: steering the app through its window");
    }
    if (now >= a.next_poll) {
        a.next_poll = now + 250;
        a.have = apple_uia_poll(a.ua);
    }
    if (!a.have) {
        if (!a.logged_missing) {
            a.logged_missing = true;
            L("media: Apple Music is running but its player bar wasn't found yet (open the app's window once)");
        }
        std::lock_guard<std::mutex> lk(g_mu);
        g_state.target = 2;
        g_state.found = false;
        g_cmds.clear();
        return;
    }
    a.logged_missing = false;

    // Commands from the game.
    std::deque<LONG> cmds;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        cmds.swap(g_cmds);
    }
    for (const LONG c : cmds) {
        if (c == kCmdNext) apple_uia_next();
        else if (c == kCmdPrev) apple_uia_prev();
        else if (c == kCmdResume) {
            if (a.ua.known_play && !a.ua.playing) apple_uia_play_pause();
            else if (!a.ua.known_play) {
                bool ok_p = false;
                try {
                    for (auto const& s : mgr.GetSessions())
                        if (is_apple_app(std::wstring{s.SourceAppUserModelId()})) { ok_p = s.TryPlayAsync().get(); break; }
                } catch (...) {}
                if (!ok_p) apple_uia_play_pause();
            }
            a.last_want = true;
            a.pending = 1;
            a.presses = 0;
        } else if (c == kCmdPause) {
            if (a.ua.known_play && a.ua.playing) apple_uia_play_pause();
            else if (!a.ua.known_play) {
                try {
                    for (auto const& s : mgr.GetSessions())
                        if (is_apple_app(std::wstring{s.SourceAppUserModelId()})) { s.TryPauseAsync().get(); break; }
                } catch (...) {}
            }
            a.last_want = false;
            a.pending = 0;
            a.presses = 0;
        } else if (!a.said_shuffle) {
            a.said_shuffle = true;
            L("media: shuffle isn't available for the Apple Music app (use its own shuffle)");
        }
        a.next_poll = 0;
    }

    // Play / pause with the game, the car and the radio. Pressed until the app agrees (a few tries).
    const bool want = g_want_play.load();
    if (a.first || want != a.last_want) {
        a.first = false;
        a.last_want = want;
        a.pending = want ? 1 : 0;
        a.presses = 0;
    } else if (!want && a.pending < 0 && a.ua.has_song && a.ua.known_play && a.ua.playing && now >= a.next_press) {
        // Re-pause if the user skips songs in Apple Music while out of car / no earbuds (!want)
        a.pending = 0;
        a.presses = 0;
    }
    if (a.pending >= 0 && a.ua.has_song && now >= a.switch_grace_until) {
        if (a.ua.known_play) {
            if (a.ua.playing == (a.pending == 1)) a.pending = -1;
            else if (now >= a.next_press && a.presses < 3) {
                apple_uia_play_pause();
                ++a.presses;
                a.next_press = now + 1500;
                a.next_poll = now + 400;
            }
        } else {
            // The button's name isn't English: use Windows' media controls for this one.
            try {
                for (auto const& s : mgr.GetSessions())
                    if (is_apple_app(std::wstring{s.SourceAppUserModelId()})) {
                        if (a.pending == 1) s.TryPlayAsync().get(); else s.TryPauseAsync().get();
                        break;
                    }
            } catch (...) {}
            a.pending = -1;
        }
    }

    // Scrubbing.
    if (const int to_ms = g_seek_to_ms.exchange(-1); to_ms >= 0) {
        const double to_s = std::clamp(to_ms / 1000.0, 0.0, a.ua.len_s > 0 ? a.ua.len_s : 1e9);
        if (!apple_uia_seek(to_s, a.ua.len_s)) L("media: couldn't move the Apple Music slider");
        else {
            a.base_pos = to_s;
            a.last_ua_pos = a.ua.pos_s;
            a.base_tick = now;
            a.switch_grace_until = now + 2500;
        }
        a.next_poll = 0;
    } else if (const int ms = g_seek_ms.exchange(0)) {
        const double t = a.base_pos + (a.ua.playing ? (now - a.base_tick) / 1000.0 : 0) + ms / 1000.0;
        if (a.ua.len_s > 0 && t >= a.ua.len_s) apple_uia_next();
        else if (!apple_uia_seek(std::max(0.0, t), a.ua.len_s)) L("media: couldn't move the Apple Music slider");
        else {
            a.base_pos = std::max(0.0, t);
            a.last_ua_pos = a.ua.pos_s;
            a.base_tick = now;
            a.switch_grace_until = now + 2500;
        }
        a.next_poll = 0;
    }

    // Volume.
    const float v = g_volume.load();
    static ULONGLONG apple_vol_reapply_at = 0; if (std::fabs(v - a.applied_vol) > 0.004f || (v <= 0.01f && now >= apple_vol_reapply_at)) { apple_vol_reapply_at = now + 1000;
        a.applied_vol = v;
        set_mixer_volume({L"applemusic.exe", L"amplibraryagent.exe", L"itunes.exe"}, v);
    }

    // Song info. The app shows whole seconds: run a smooth clock and re-lock on each whole-second tick.
    const std::wstring key = a.ua.title + L"\n" + a.ua.artist;
    if (key != a.key) {
        const double prev_ua = a.last_ua_pos;
        const bool stale_slider = !a.key.empty() && a.ua.pos_s > 3.5 && std::fabs(a.ua.pos_s - prev_ua) < 0.25;
        if (!a.key.empty()) {
            a.switch_grace_until = now + 1500;
            a.pending = -1;
        }
        a.key = key;
        ++a.song_id;
        a.base_pos = stale_slider ? 0.0 : a.ua.pos_s;
        a.last_ua_pos = a.ua.pos_s;
        a.base_tick = now;
    }
    double pos = a.base_pos + (a.ua.playing ? (now - a.base_tick) / 1000.0 : 0);
    const bool waiting_slider_reset = (now < a.switch_grace_until) && a.ua.pos_s > 3.5 && std::fabs(a.ua.pos_s - a.last_ua_pos) < 0.25;
    const bool slider_moved = (a.last_ua_pos < 0.0) || (std::fabs(a.ua.pos_s - a.last_ua_pos) > 0.25);
    if (!a.ua.playing) {
        if (!waiting_slider_reset && slider_moved) {
            a.base_pos = pos = a.ua.pos_s;
            a.last_ua_pos = a.ua.pos_s;
        } else {
            a.base_pos = pos;
        }
        a.base_tick = now;
    } else if (!waiting_slider_reset && slider_moved) {
        a.last_ua_pos = a.ua.pos_s;
        if (std::fabs(pos - a.ua.pos_s) > 1.5) {
            a.base_pos = pos = a.ua.pos_s;
            a.base_tick = now;
        } else {
            const double target_pos = a.ua.pos_s + 0.25;
            if (target_pos - pos > 0.35) {
                a.base_pos = pos + (target_pos - pos) * 0.65;
                a.base_tick = now;
                pos = a.base_pos;
            }
        }
    }
    double eff_len_s = a.ua.len_s;
    if (eff_len_s <= 0.5 && mgr && !a.ua.title.empty()) {
        try {
            for (auto const& s : mgr.GetSessions()) {
                if (is_apple_app(std::wstring{s.SourceAppUserModelId()})) {
                    auto op = s.TryGetMediaPropertiesAsync();
                    const auto props = op ? op.get() : nullptr;
                    if (props && std::wstring{props.Title()} == a.ua.title) {
                        if (const auto tl = s.GetTimelineProperties()) {
                            const double sl = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                            if (sl > 1.0) eff_len_s = sl;
                        }
                    }
                    break;
                }
            }
        } catch (...) {}
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_state.target = 2;
    g_state.found = true;
    g_state.playing = a.ua.has_song ? a.ua.playing : false;
    g_state.can_seek = a.ua.has_song;
    g_state.title = a.ua.has_song ? narrow(a.ua.title) : "Apple Music";
    g_state.artist = a.ua.has_song ? narrow(a.ua.artist) : "Play a song in Apple Music";
    g_state.len_s = a.ua.has_song ? eff_len_s : 0.0;
    g_state.pos_s = !a.ua.has_song ? 0.0 : (eff_len_s > 0.0 ? std::clamp(pos, 0.0, eff_len_s) : std::max(0.0, pos));
    g_state.song_id = a.song_id + 1000000;   // never equal to the media-controls song ids
}

void clear_pending_seeks_internal();

void run()
{
    apple_uia_init(g_log);
    GlobalSystemMediaTransportControlsSessionManager mgr{nullptr};
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    } catch (winrt::hresult_error const& e) {
        L("spotify: Windows media controls unavailable in this process (0x%08X)", (unsigned)e.code().value);
    } catch (...) {
        L("spotify: Windows media controls unavailable in this process");
    }
    if (!mgr && g_in_helper) {
        // Error 0x80070422 = a Windows service this needs is disabled: list the disabled services.
        if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE)) {
            DWORD need = 0, count = 0, resume = 0;
            EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32 | SERVICE_USER_SERVICE, SERVICE_STATE_ALL, nullptr, 0,
                                  &need, &count, &resume, nullptr);
            std::vector<BYTE> buf(need + 4096);
            resume = 0;
            if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32 | SERVICE_USER_SERVICE, SERVICE_STATE_ALL,
                                      buf.data(), (DWORD)buf.size(), &need, &count, &resume, nullptr)) {
                auto* e = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buf.data());
                std::string off;
                for (DWORD i = 0; i < count; ++i) {
                    SC_HANDLE sv = OpenServiceW(scm, e[i].lpServiceName, SERVICE_QUERY_CONFIG);
                    if (!sv) continue;
                    DWORD n2 = 0;
                    QueryServiceConfigW(sv, nullptr, 0, &n2);
                    std::vector<BYTE> cb(n2 + 16);
                    auto* qc = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cb.data());
                    if (QueryServiceConfigW(sv, qc, (DWORD)cb.size(), &n2) && qc->dwStartType == SERVICE_DISABLED) {
                        std::string n = narrow(e[i].lpServiceName);
                        if (off.size() + n.size() > 150) { L("spotify: disabled services: %s", off.c_str()); off.clear(); }
                        off += (off.empty() ? "" : ", ") + n;
                    }
                    CloseServiceHandle(sv);
                }
                if (!off.empty()) L("spotify: disabled services: %s", off.c_str());
            }
            CloseServiceHandle(scm);
        }
    }
    if (!mgr) {
        // The game runner blocks them here: run the controller in a small helper process instead.
        if (!g_in_helper && start_helper()) return;
        L("media: Windows media controls aren't available, so Spotify / Apple Music can't be controlled");
        return;
    }
    std::wstring last_key, last_aumid, last_logged_aumid;
    ULONGLONG last_logged_aumid_ms = 0;
    unsigned song_id = 0;
    bool launched = false, logged_none = false;
    float applied_vol = -1.f;
    int last_play = -1, cur_target = 0, last_status = -1;
    ULONGLONG thumb_refresh_at = 0;
    int thumb_retries = 0;
    std::vector<uint8_t> prev_thumb_bytes;
    std::vector<uint8_t> prev_song_thumb_bytes;
    std::wstring prev_song_album, last_album;
    bool thumb_got_distinct = false;
    GlobalSystemMediaTransportControlsSession cur{nullptr};   // the player being steered
    bool you_paused = false;      // you paused the player in its app while Custom played it
    bool seen_playing = false;    // playing at the last look
    bool unmute_next = false;     // unmute it with the next volume change
    ULONGLONG next_poll = 0, next_passive_poll = 0;
    std::wstring cand_sig[4];
    bool cand_playing[4]{};
    bool cand_primed[4]{};
    ULONGLONG cand_ignore_until[4]{};
    int passive_last_tgt = 0;
    unsigned passive_seq = 0;
    AppleApp apple;
    std::vector<std::wstring> restore_names;   // a player that just stopped being the source
    ULONGLONG restore_at = 0;                  // when to give its mixer volume back (0 = nothing pending)
    int restore_target = 0;                    // the source it was (1 Spotify, 2 Apple Music)
    double seek_pos = 0;                 // Apple Music: where the last scrub sent it
    ULONGLONG seek_tick = 0, seek_hold_until = 0;
    ULONGLONG last_skip_cmd_ms = 0;      // Suppresses stray relative seek_by packets racing with kCmdNext/kCmdPrev
    double wall_pos_s = 0.0;             // Smooth real-time playhead phase-locked to UIA / GSMTC
    double song_base_pos_s = 0.0;        // Base song position at start/seek/attach before adding 48 kHz WASAPI sample counter
    double frozen_cap_pos_s = 0.0;       // Freezes sample playhead cleanly while GSMTC reports Paused
    bool has_frozen_cap_pos = false;
    int play_retry_left = 0;             // Retries TryPlayAsync up to 3x if WinUI3 AppleMusic ignores initial resume
    ULONGLONG play_retry_at = 0;
    ULONGLONG wall_last_ms = 0;
    double last_uia_raw_pos = -1.0;      // Last distinct whole-second UIA timestamp / slider value
    ULONGLONG last_uia_move_ms = 0;      // Tick when UIA pos_s last stepped (detects minimized-window UI freeze)
    double uia_prev_obs_pos = -1.0;      // Tracks natural forward steps of Apple Music's UIA slider
    int uia_natural_ticks = 0;           // >=2 only when Apple Music window is unminimized & actively ticking slider
    std::wstring uia_obs_song;
    bool apple_seeked_this_song = false; // Prevents stale pre-seek GSMTC timeline from snapping back after UIA scrub
    winrt::Windows::Foundation::DateTime apple_seek_tl_upd{};
    ULONGLONG seek_gsmtc_guard_until = 0; // Prevents lagging GSMTC from yanking song_base_pos_s backwards after an in-game seek
    ULONGLONG song_change_wall_ms = 0;
    bool song_audio_anchored = false;
    bool stale_tl_active = false;        // Rejects previous track's frozen GSMTC TimelineProperties after track skip
    winrt::Windows::Foundation::DateTime stale_tl_upd{};
    double stale_tl_len_s = 0.0, stale_tl_pos_s = 0.0;
    bool have_prev_poll_tl = false;
    winrt::Windows::Foundation::DateTime prev_poll_tl_upd{};
    double prev_poll_tl_len_s = 0.0, prev_poll_tl_pos_s = 0.0;
    bool had_fresh_tl_this_song = false;
    bool needs_initial_mid_lock = false; // True ONLY on initial mid-song attach; never let stale GSMTC teleport a freshly started song!
    winrt::Windows::Foundation::DateTime prev_fresh_tl_upd{};
    double prev_fresh_tl_pos_s = 0.0;
    ULONGLONG prev_fresh_tl_wall_ms = 0;
    int tl_consistent_drift_ticks = 0;
    double tl_last_drift_s = 0.0;
    auto same_title_ci = [](const std::wstring& a, const std::wstring& b) -> bool {
        size_t a0 = 0, a1 = a.size(), b0 = 0, b1 = b.size();
        while (a0 < a1 && a[a0] <= L' ') ++a0;
        while (a1 > a0 && a[a1 - 1] <= L' ') --a1;
        while (b0 < b1 && b[b0] <= L' ') ++b0;
        while (b1 > b0 && b[b1 - 1] <= L' ') --b1;
        if (a1 == a0 || (a1 - a0) != (b1 - b0)) return false;
        for (size_t i = 0; i < (a1 - a0); ++i) {
            if (towlower(a[a0 + i]) != towlower(b[b0 + i])) return false;
        }
        return true;
    };

    while (!g_quit) {
        Sleep(apple_uia_guard_active() ? 8 : 50);
        apple_uia_tick();
        if (restore_at && GetTickCount64() >= restore_at) {
            // The player left as the source a moment ago: its own volume back (unless it's the source again).
            restore_at = 0;
            // Back on the same app as the source (sources flicked through quickly): keep its volume ours.
            bool again = (g_target.load() == restore_target);
            if (!again && cur) {
                try { again = (mixer_names(std::wstring{cur.SourceAppUserModelId()}) == restore_names); } catch (...) {}
            }
            if (!again) try { Sleep(250); set_mixer_volume(restore_names, -1.0f); } catch (...) {}
            restore_names.clear();
            applied_vol = -1.f;   // whatever plays now gets its volume set again
        }
        const int target = g_target.load();
        spotify_uia_set_active(target == 1 && g_player[1] != "browser");
        // Leaving a player (other source, other app, or none): pause it and give it its volume back.
        if (target != cur_target) {
            if (cur) {
                // Pause it, and give its mixer volume back only once it has gone quiet: pausing takes a moment,
                // and full volume before then was heard as a short burst when switching sources.
                try {
                    cur.TryPauseAsync().get();
                    restore_names = mixer_names(std::wstring{cur.SourceAppUserModelId()});
                    restore_target = cur_target;
                    restore_at = GetTickCount64() + 1200;
                } catch (...) {}
            }
            apple_leave(apple);
            if (cur_target >= 1 && cur_target <= 3) {
                cand_ignore_until[cur_target] = GetTickCount64() + 1800;
                cand_primed[cur_target] = false;
                cand_playing[cur_target] = false;
            }
            if (target >= 1 && target <= 3) {
                cand_primed[target] = false;
                cand_playing[target] = false;
                cand_sig[target].clear();
            }
            cur = nullptr;
            cur_target = target;
            launched = logged_none = false;
            applied_vol = -1.f;
            unmute_next = target != 0;   // picked as the source: a player muted in the mixer gets unmuted
            prev_thumb_bytes.clear();
            prev_song_thumb_bytes.clear();
            prev_song_album.clear();
            last_album.clear();
            thumb_got_distinct = false;
            last_play = -1;
            last_status = -1;
            last_key.clear();
            last_aumid.clear();
            last_logged_aumid.clear();
            last_logged_aumid_ms = 0;
            wall_pos_s = 0.0;
            song_base_pos_s = 0.0;
            frozen_cap_pos_s = 0.0;
            has_frozen_cap_pos = false;
            play_retry_left = 0;
            play_retry_at = 0;
            wall_last_ms = 0;
            last_uia_raw_pos = -1.0;
            last_uia_move_ms = 0;
            uia_prev_obs_pos = -1.0;
            uia_natural_ticks = 0;
            uia_obs_song.clear();
            apple_seeked_this_song = false;
            seek_gsmtc_guard_until = 0;
            song_change_wall_ms = 0;
            song_audio_anchored = false;
            stale_tl_active = false;
            have_prev_poll_tl = false;
            had_fresh_tl_this_song = false;
            tl_consistent_drift_ticks = 0;
            tl_last_drift_s = 0.0;
            std::lock_guard<std::mutex> lk(g_mu);
            g_state = SpotifyState{};
            g_state.target = target;
            g_state.passive_target = passive_last_tgt;
            g_state.passive_seq = passive_seq;
            g_cmds.clear();
        }
        {
            const ULONGLONG now_p = GetTickCount64();
            if (now_p >= next_passive_poll) {
                next_passive_poll = now_p + 450;
                for (int cand : {3, 2, 1}) {
                    if (cand == target) {
                        cand_primed[cand] = false;
                        cand_playing[cand] = false;
                        continue;
                    }
                    bool is_p = false;
                    std::wstring sig;
                    bool has_ps = false;
                    try {
                        auto ps = pick(mgr, cand);
                        if (ps) {
                            has_ps = true;
                            if (auto pb = ps.GetPlaybackInfo()) {
                                is_p = (pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                            }
                            auto op = ps.TryGetMediaPropertiesAsync();
                            auto props = op ? op.get() : nullptr;
                            if (props) {
                                sig = std::wstring{props.Title()} + L" - " + std::wstring{props.Artist()};
                            }
                        }
                    } catch (...) {}
                    if (cand == 2 && (!has_ps || !is_p || sig.empty() || sig == L" - ")) {
                        AppleUiaState ua{};
                        if (apple_uia_get_cached(ua) && ua.window && ua.has_song) {
                            has_ps = true;
                            if (ua.known_play) is_p = ua.playing;
                            if (sig.empty() || sig == L" - ") sig = ua.title + L" - " + ua.artist;
                        }
                    } else if (cand == 3 && (!has_ps || !is_p || sig.empty() || sig == L" - ")) {
                        SoundCloudUiaState sc{};
                        if (soundcloud_uia_get_cached(sc) && sc.window && sc.has_song) {
                            has_ps = true;
                            if (sc.known_play) is_p = sc.playing;
                            if (sig.empty() || sig == L" - ") sig = sc.title + L" - " + sc.artist;
                        }
                    }
                    if (now_p < cand_ignore_until[cand]) {
                        cand_playing[cand] = is_p;
                        if (has_ps && !sig.empty()) cand_sig[cand] = sig;
                    } else if (!cand_primed[cand]) {
                        cand_primed[cand] = true;
                        cand_playing[cand] = is_p;
                        if (has_ps) cand_sig[cand] = sig;
                    } else {
                        if (is_p && (!cand_playing[cand] || (!sig.empty() && sig != cand_sig[cand]))) {
                            passive_last_tgt = cand;
                            ++passive_seq;
                            L("media: external %s activity detected -> switching station", kName[cand]);
                        }
                        cand_playing[cand] = is_p;
                        if (!has_ps) cand_sig[cand].clear();
                        else if (!sig.empty()) cand_sig[cand] = sig;
                    }
                }
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.passive_target = passive_last_tgt;
                g_state.passive_seq = passive_seq;
            }
        }
        if (!target) {
            apple_uia_set_bg_poll(false);
            continue;
        }
        // The Apple Music app: read and steer its window (its media-controls info is unreliable).
        if (target == 2 && g_player[2] == "window") {
            const bool up = apple_uia_running();
            apple_uia_set_bg_poll(up);
            if (up) {
                if (cur) { try { set_mixer_volume(mixer_names(last_aumid), -1.0f); } catch (...) {} cur = nullptr; last_aumid.clear(); }
                apple_step(apple, mgr);
                continue;
            }
            apple_leave(apple);
            {
                if (!logged_none) { logged_none = true; L("media: the Apple Music app isn't running"); }
                if (g_launch[2] && !launched) { launched = true; launch_app(2); L("media: starting the Apple Music app"); }
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = 2;
                g_state.found = false;
                g_cmds.clear();
                continue;
            }
        }
        const bool active = true;
        GlobalSystemMediaTransportControlsSession s{nullptr};
        try { s = pick(mgr, target); } catch (...) {}

        if (!s) {
            // Windows GSMTC frequently drops paused/idle sessions for Microsoft Store Apple Music & SoundCloud!
            // Fall back seamlessly to our non-blocking UIAutomation background snapshot so already-open Apple Music
            // & SoundCloud stay detected with live song metadata, progress bar, and instant Play/Pause/Next/Prev control!
            if (target == 2 && g_player[2] != "browser") {
                apple_uia_set_bg_poll(apple_uia_running());
                AppleUiaState ua_chk{};
                if (apple_uia_get_cached(ua_chk) && ua_chk.window) {
                    logged_none = false;
                    apple_step(apple, mgr);
                    continue;
                }
            } else {
                apple_uia_set_bg_poll(false);
            }
            if (target == 3 && g_player[3] != "browser") {
                SoundCloudUiaState sc{};
                if (soundcloud_uia_get_cached(sc) && sc.window && sc.has_song) {
                    logged_none = false;
                    const float v = g_volume.load();
                    if (std::fabs(v - applied_vol) > 0.004f || unmute_next) {
                        applied_vol = v;
                        set_mixer_volume({L"soundcouch.exe", L"soundcloud.exe"}, v, unmute_next);
                        unmute_next = false;
                    }
                    std::deque<LONG> cmds;
                    {
                        std::lock_guard<std::mutex> lk(g_mu);
                        cmds.swap(g_cmds);
                    }
                    for (const LONG c : cmds) {
                        if (c == kCmdNext) soundcloud_uia_next();
                        else if (c == kCmdPrev) soundcloud_uia_prev();
                        else if (c == kCmdResume) {
                            you_paused = false;
                            last_play = 1;
                            if (!sc.known_play || !sc.playing) soundcloud_uia_play_pause();
                        } else if (c == kCmdPause) {
                            you_paused = false;
                            last_play = 0;
                            if (sc.known_play && sc.playing) soundcloud_uia_play_pause();
                        }
                    }
                    const ULONGLONG now_sc = GetTickCount64();
                    if (sc.playing && wall_last_ms != 0 && now_sc > wall_last_ms) {
                        wall_pos_s += std::min<double>((now_sc - wall_last_ms) / 1000.0, 0.75);
                    }
                    wall_last_ms = now_sc;
                    const std::wstring skey = sc.title + L"\n" + sc.artist;
                    if (skey != last_key) {
                        last_key = skey;
                        ++song_id;
                        wall_pos_s = sc.has_times ? sc.pos_s : 0.0;
                        last_uia_raw_pos = sc.has_times ? sc.pos_s : -1.0;
                        last_uia_move_ms = now_sc;
                    } else if (sc.has_times) {
                        if (last_uia_raw_pos < 0.0 || std::fabs(sc.pos_s - last_uia_raw_pos) >= 0.25) {
                            last_uia_raw_pos = sc.pos_s;
                            last_uia_move_ms = now_sc;
                            if (!sc.playing || std::fabs(wall_pos_s - sc.pos_s) > 1.15) wall_pos_s = sc.pos_s;
                            else wall_pos_s = std::clamp(wall_pos_s, sc.pos_s, sc.pos_s + 0.85);
                        } else if (!sc.playing && (now_sc - last_uia_move_ms) < 2000ULL) {
                            wall_pos_s = sc.pos_s;
                        } else if (sc.playing && (now_sc - last_uia_move_ms) < 1500ULL) {
                            wall_pos_s = std::clamp(wall_pos_s, sc.pos_s, sc.pos_s + 1.15);
                        }
                    }
                    std::lock_guard<std::mutex> lk(g_mu);
                    g_state.target = 3;
                    g_state.found = true;
                    g_state.playing = sc.known_play ? sc.playing : false;
                    g_state.title = narrow(sc.title);
                    g_state.artist = narrow(sc.artist);
                    g_state.len_s = sc.has_times ? sc.len_s : 0.0;
                    g_state.pos_s = (g_state.len_s > 0.0) ? std::clamp(wall_pos_s, 0.0, g_state.len_s) : std::max(0.0, wall_pos_s);
                    g_state.song_id = song_id;
                    continue;
                }
            }
            if (!logged_none) {
                logged_none = true;
                L("media: no %s player is open (start the %s app, or play something in the web player)", kName[target],
                  kName[target]);
            }
            if (g_launch[target] && !launched && g_player[target] != "browser" && !has_desktop_app_running(target)) {
                launched = true;
                launch_app(target);
                L("media: starting the %s app", kName[target]);
            }
            std::lock_guard<std::mutex> lk(g_mu);
            g_state.target = target;
            g_state.found = false;
            g_cmds.clear();
            last_status = -1;
            last_key.clear();
            wall_pos_s = 0.0;
            song_base_pos_s = 0.0;
            frozen_cap_pos_s = 0.0;
            has_frozen_cap_pos = false;
            play_retry_left = 0;
            play_retry_at = 0;
            wall_last_ms = 0;
            last_uia_raw_pos = -1.0;
            last_uia_move_ms = 0;
            uia_prev_obs_pos = -1.0;
            uia_natural_ticks = 0;
            uia_obs_song.clear();
            apple_seeked_this_song = false;
            seek_gsmtc_guard_until = 0;
            song_change_wall_ms = 0;
            song_audio_anchored = false;
            stale_tl_active = false;
            have_prev_poll_tl = false;
            had_fresh_tl_this_song = false;
            tl_consistent_drift_ticks = 0;
            tl_last_drift_s = 0.0;
            continue;
        }
        // GSMTC session is active: disable Apple Music background UIA polling so WinUI3's XAML UI thread
        // is completely untouched while the user opens Apple Music and browses playlists/songs!
        apple_uia_set_bg_poll(false);
        if (apple.on) {
            apple.on = false;
            apple.pending = -1;
        }
        logged_none = false;
        std::wstring aumid;
        try { aumid = std::wstring{s.SourceAppUserModelId()}; } catch (...) { cur = nullptr; continue; }
        if (aumid != last_aumid) {
            // Switched to another player of the same app (e.g. app -> browser): restore the old one.
            if (cur && !last_aumid.empty()) {
                try { set_mixer_volume(mixer_names(last_aumid), -1.0f); } catch (...) {}
            }
            last_aumid = aumid;
            const ULONGLONG now_au = GetTickCount64();
            if (aumid != last_logged_aumid || (now_au - last_logged_aumid_ms) >= 5000ULL) {
                last_logged_aumid = aumid;
                last_logged_aumid_ms = now_au;
                L("media: %s: using the player '%s'", kName[target], narrow(aumid).c_str());
            }
            applied_vol = -1.f;
            last_play = -1;
        }
        cur = s;
        const auto names = mixer_names(aumid);

        try {
            if (active) {
                // Volume first (Custom's volume and the distance fade when you're out of the car), so a player
                // that is about to start never plays a moment at its old (full) mixer volume.
                const float v = g_volume.load();
                static ULONGLONG spot_vol_reapply_at = 0; ULONGLONG tnow = GetTickCount64(); if (std::fabs(v - applied_vol) > 0.004f || unmute_next || (v <= 0.01f && tnow >= spot_vol_reapply_at)) { spot_vol_reapply_at = tnow + 1000;
                    applied_vol = v;
                    set_mixer_volume(names, v, unmute_next);
                    unmute_next = false;
                }
                // Commands from the game (next, previous, shuffle).
                std::deque<LONG> cmds;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    cmds.swap(g_cmds);
                }
                for (const LONG c : cmds) {
                    if (c == kCmdNext || c == kCmdPrev) {
                        // Flush any queued seek_by / seek_to before & after skipping so a pre-skip scrub input never
                        // reads the old track's GetTimelineProperties().Position() and jumps the new track mid-song!
                        clear_pending_seeks_internal();
                        if (c == kCmdNext) {
                            if (auto op = s.TrySkipNextAsync()) op.get();
                        } else {
                            if (auto op = s.TrySkipPreviousAsync()) op.get();
                        }
                        clear_pending_seeks_internal();
                        last_skip_cmd_ms = GetTickCount64();
                        // Reset playhead & WASAPI elapsed immediately so same-song restarts (PREV -> 0:00 where song_key
                        // stays identical) and rapid skips never retain a mid-song base offset or old WASAPI frame count!
                        song_base_pos_s = 0.0;
                        frozen_cap_pos_s = 0.0;
                        has_frozen_cap_pos = true;
                        wall_pos_s = 0.0;
                        seek_hold_until = 0;
                        had_fresh_tl_this_song = false;
                        needs_initial_mid_lock = false;
                        apple_seeked_this_song = false;
                        seek_gsmtc_guard_until = last_skip_cmd_ms + 3000ULL;
                        if (have_prev_poll_tl) {
                            stale_tl_active = true;
                            stale_tl_upd = prev_poll_tl_upd;
                            stale_tl_len_s = prev_poll_tl_len_s;
                            stale_tl_pos_s = prev_poll_tl_pos_s;
                        }
                        tl_consistent_drift_ticks = 0;
                        tl_last_drift_s = 0.0;
                        spotcap_reset_song_elapsed();
                        spotcap_notify_skip();
                        next_poll = 0;
                    } else if (c == kCmdShuffleOn || c == kCmdShuffleOff) {
                        if (auto op = s.TryChangeShuffleActiveAsync(c == kCmdShuffleOn)) op.get();
                    } else if (c == kCmdResume) {
                        you_paused = false;
                        last_play = 1;
                        play_retry_left = 2;
                        play_retry_at = GetTickCount64() + 500ULL;
                        auto pb = s.GetPlaybackInfo();
                        const bool already_p = pb && pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                        if (!already_p) {
                            bool ok_p = false;
                            if (auto op = s.TryPlayAsync()) ok_p = op.get();
                            if (!ok_p && target == 2 && is_apple_app(aumid) && apple_uia_running()) {
                                apple_uia_play_pause();
                            }
                        }
                        next_poll = 0;
                    } else if (c == kCmdPause) {
                        // System/iMedia pause (e.g. stepping out of car / turning radio off; manual user pause already holds g_want_play=0):
                        // never latch `you_paused=true` here or re-entering a car won't auto-resume!
                        you_paused = false;
                        last_play = 0;
                        play_retry_left = 0;
                        auto pb = s.GetPlaybackInfo();
                        const bool already_p = pb && pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                        if (already_p) {
                            bool ok_p = false;
                            if (auto op = s.TryPauseAsync()) ok_p = op.get();
                            if (!ok_p && target == 2 && is_apple_app(aumid) && apple_uia_running()) {
                                apple_uia_play_pause();
                            }
                        }
                        next_poll = 0;
                    }
                }
                // Play / pause with the game, the car and the radio. Picking the source (or Custom becoming heard)
                // starts it; Custom stopping being heard (car radio off, out of range, game paused) pauses it.
                // A pause you make in the player's app while Custom plays it is kept until you press play there.
                static ULONGLONG s_want_zero_since = 0;
                static ULONGLONG s_re_pause_at = 0;
                const ULONGLONG now_pb_ms = GetTickCount64();
                const int raw_want = g_want_play ? 1 : 0;
                if (raw_want) {
                    s_want_zero_since = 0;
                    s_re_pause_at = 0;
                } else if (s_want_zero_since == 0) {
                    s_want_zero_since = now_pb_ms;
                }
                // Debounce 1 -> 0 pause transitions by 180ms so 1-2 frame portal/wheel ticks never stutter,
                // while Pause Menu & car-exit pause external players almost immediately!
                const int want = (raw_want == 0 && last_play == 1 && (now_pb_ms - s_want_zero_since) < 180ULL) ? 1 : raw_want;
                const auto pb_state = s.GetPlaybackInfo();
                const bool is_playing = pb_state &&
                    pb_state.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                if (is_playing && !seen_playing && !want) {
                    s_re_pause_at = 0;
                }
                auto pause_session_now = [&]() {
                    bool ok_p = false;
                    if (auto op = s.TryPauseAsync()) ok_p = op.get();
                    if (!ok_p && target == 2 && is_apple_app(aumid) && apple_uia_running()) {
                        apple_uia_play_pause();
                    }
                    s_re_pause_at = GetTickCount64() + 550ULL;
                };
                auto play_session_now = [&]() {
                    bool ok_p = false;
                    if (auto op = s.TryPlayAsync()) ok_p = op.get();
                    if (!ok_p && target == 2 && is_apple_app(aumid) && apple_uia_running()) {
                        apple_uia_play_pause();
                    }
                };
                if (last_play == -1) {
                    // Just became the source: never pause an already-playing song before want_play=1 propagates!
                    you_paused = false;
                    if (want) {
                        last_play = 1;
                        if (!is_playing) {
                            play_session_now();
                            play_retry_left = 2;
                            play_retry_at = now_pb_ms + 500ULL;
                        }
                    } else if (!is_playing) {
                        last_play = 0;
                    } else if ((now_pb_ms - s_want_zero_since) >= 650ULL) {
                        last_play = 0;
                        pause_session_now();
                    }
                } else if (want != last_play) {
                    last_play = want;
                    if (!want) {
                        play_retry_left = 0;
                        if (is_playing) pause_session_now();
                    } else if (want && !is_playing && !you_paused) {
                        play_session_now();
                        play_retry_left = 2;
                        play_retry_at = now_pb_ms + 500ULL;
                    }
                } else if (want && !is_playing && !you_paused && play_retry_left > 0 && now_pb_ms >= play_retry_at) {
                    --play_retry_left;
                    play_retry_at = now_pb_ms + 550ULL;
                    play_session_now();
                } else if (!want && is_playing && s_want_zero_since != 0 &&
                           (now_pb_ms - s_want_zero_since) >= 200ULL && now_pb_ms >= s_re_pause_at) {
                    // Out of car / no earbuds / Pause Menu: if external track skip starts playback, pause immediately!
                    pause_session_now();
                } else if (want && seen_playing && !is_playing) {
                    play_retry_left = 0;
                    you_paused = true;   // you paused it in the app while Custom played it
                }
                if (is_playing) {
                    you_paused = false;
                    play_retry_left = 0;
                }
                seen_playing = is_playing;
                // Scrubbing.
                const int to_ms = g_seek_to_ms.exchange(-1);
                int raw_ms = g_seek_ms.exchange(0);
                if (raw_ms != 0 && last_skip_cmd_ms != 0 && (GetTickCount64() - last_skip_cmd_ms) < 850ULL) {
                    // Discard stray relative seek_by inputs arriving right alongside a track skip so we never
                    // compute from_s from the previous track's GSMTC timeline and jump the new song mid-track!
                    raw_ms = 0;
                }
                if (to_ms >= 0 || raw_ms != 0) {
                    const auto tl = s.GetTimelineProperties();
                    const auto pb = s.GetPlaybackInfo();
                    if (tl && pb) {
                        const bool is_playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                        const double len_s = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                        auto pos = tl.Position();
                        const auto upd = tl.LastUpdatedTime();
                        if (is_playing && (len_s > 0.5 || pos.count() > 0) && upd.time_since_epoch().count() > 0) {
                            const auto dt_upd = winrt::clock::now() - upd;
                            if (dt_upd >= std::chrono::milliseconds(0) && dt_upd <= std::chrono::hours(6)) {
                                pos += dt_upd;
                            }
                        }
                        double to_s = 0.0;
                        if (to_ms >= 0) {
                            to_s = std::clamp(to_ms / 1000.0, 0.0, len_s > 0 ? len_s : 1e9);
                        } else {
                            const int ms = std::clamp(raw_ms, -600000, 600000);
                            double from_s = std::chrono::duration<double>(pos - tl.StartTime()).count();
                            if (len_s <= 0.5 && from_s <= 0.05) from_s = wall_pos_s;
                            if (cur_target == 2 && is_apple_app(aumid) && seek_hold_until > GetTickCount64())
                                from_s = seek_pos + (is_playing ? (GetTickCount64() - seek_tick) / 1000.0 : 0);
                            to_s = std::clamp(from_s + ms / 1000.0, 0.0, len_s > 0 ? len_s : 1e9);
                        }
                        if (cur_target == 2 && is_apple_app(aumid)) {
                            const double eff_seek_len = (len_s > 0.5) ? len_s : g_state.len_s;
                            auto target_tp = tl.StartTime() + std::chrono::milliseconds((long long)(to_s * 1000.0));
                            if (target_tp < tl.StartTime()) target_tp = tl.StartTime();
                            if (eff_seek_len > 0 && to_s >= eff_seek_len) {
                                if (auto op = s.TrySkipNextAsync()) op.get();
                            } else {
                                bool apple_seek_ok = apple_uia_seek_any(to_s, eff_seek_len);
                                if (!apple_seek_ok) {
                                    if (auto sop = s.TryChangePlaybackPositionAsync(target_tp.count()); sop && sop.get()) {
                                        apple_seek_ok = true;
                                    }
                                }
                                if (apple_seek_ok) {
                                    // Clicking a lyric line while paused should jump AND immediately resume playback in one click!
                                    if (to_ms >= 0 && !is_playing) {
                                        you_paused = false;
                                        last_play = 1;
                                        if (auto pop = s.TryPlayAsync()) pop.get();
                                    }
                                    seek_pos = to_s;
                                    song_base_pos_s = to_s;
                                    frozen_cap_pos_s = to_s;
                                    has_frozen_cap_pos = true;
                                    wall_pos_s = to_s;
                                    spotcap_reset_song_elapsed();
                                    spotcap_notify_seek();
                                    wall_last_ms = GetTickCount64();
                                    seek_tick = wall_last_ms;
                                    seek_hold_until = seek_tick + 2200ULL;
                                    seek_gsmtc_guard_until = seek_tick + 6500ULL;
                                    uia_natural_ticks = 0;
                                    uia_prev_obs_pos = to_s;
                                    last_uia_raw_pos = -1.0;
                                    apple_seeked_this_song = true;
                                    apple_seek_tl_upd = upd;
                                    // Keep had_fresh_tl_this_song = true anchored at to_s so WinUI3's ~1.7s lagging
                                    // GSMTC TimelineProperties never yanks song_base_pos_s backwards after a lyric seek!
                                    had_fresh_tl_this_song = true;
                                    needs_initial_mid_lock = false;
                                    prev_fresh_tl_upd = upd;
                                    prev_fresh_tl_pos_s = to_s;
                                    prev_fresh_tl_wall_ms = seek_tick;
                                    tl_consistent_drift_ticks = 0;
                                    tl_last_drift_s = 0.0;
                                    next_poll = 0;
                                } else {
                                    L("media: couldn't move Apple Music's progress slider");
                                }
                            }
                        } else {
                            const double eff_seek_len = (len_s > 0.5) ? len_s : g_state.len_s;
                            auto target_tp = tl.StartTime() + std::chrono::milliseconds((long long)(to_s * 1000.0));
                            if (target_tp < tl.StartTime()) target_tp = tl.StartTime();
                            if (eff_seek_len > 0 && to_s >= eff_seek_len) {
                                if (auto op = s.TrySkipNextAsync()) op.get();
                            } else {
                                bool smtc_seek_ok = false;
                                bool smtc_pos_enabled = false;
                                try {
                                    if (auto ctrls = pb.Controls()) smtc_pos_enabled = ctrls.IsPlaybackPositionEnabled();
                                } catch (...) {}
                                if (smtc_pos_enabled) {
                                    if (auto sop = s.TryChangePlaybackPositionAsync(target_tp.count()); sop && sop.get()) {
                                        smtc_seek_ok = true;
                                    }
                                }
                                if (!smtc_seek_ok && cur_target == 1 && is_spotify_app(aumid) && spotify_uia_running()) {
                                    smtc_seek_ok = spotify_uia_seek(to_s, eff_seek_len);
                                }
                                if (!smtc_seek_ok && !smtc_pos_enabled) {
                                    if (auto sop = s.TryChangePlaybackPositionAsync(target_tp.count()); sop && sop.get()) {
                                        smtc_seek_ok = true;
                                    }
                                }
                                if (smtc_seek_ok) {
                                    if (to_ms >= 0 && !is_playing) {
                                        you_paused = false;
                                        last_play = 1;
                                        if (auto pop = s.TryPlayAsync()) pop.get();
                                    }
                                    seek_pos = to_s;
                                    song_base_pos_s = to_s;
                                    frozen_cap_pos_s = to_s;
                                    has_frozen_cap_pos = true;
                                    wall_pos_s = to_s;
                                    spotcap_reset_song_elapsed();
                                    spotcap_notify_seek();
                                    wall_last_ms = GetTickCount64();
                                    seek_tick = wall_last_ms;
                                    seek_hold_until = seek_tick + 1800ULL;
                                    seek_gsmtc_guard_until = seek_tick + 5000ULL;
                                    had_fresh_tl_this_song = true;
                                    prev_fresh_tl_upd = upd;
                                    prev_fresh_tl_pos_s = to_s;
                                    prev_fresh_tl_wall_ms = seek_tick;
                                    tl_consistent_drift_ticks = 0;
                                    tl_last_drift_s = 0.0;
                                    next_poll = 0;
                                } else {
                                    L("media: this player doesn't allow scrubbing");
                                }
                            }
                        }
                    }
                }
            }

            // Song info and progress for the wheel (10 Hz for tight track-start & lyrics sync).
            if (GetTickCount64() >= next_poll) {
                next_poll = GetTickCount64() + 100;
                auto props_op = s.TryGetMediaPropertiesAsync();
                const auto props = props_op ? props_op.get() : nullptr;
                const auto tl = s.GetTimelineProperties();
                const auto pb = s.GetPlaybackInfo();
                if (!props || !tl || !pb) {
                    continue;
                }
                bool playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                double tl_len_s = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                const double raw_tl_len_s = tl_len_s;
                const double raw_tl_pos_only_s = std::chrono::duration<double>(tl.Position() - tl.StartTime()).count();
                auto pos = tl.Position();
                const auto upd = tl.LastUpdatedTime();
                if (playing && (raw_tl_len_s > 0.5 || raw_tl_pos_only_s > 0.05) && upd.time_since_epoch().count() > 0) {
                    const auto dt_upd = winrt::clock::now() - upd;
                    if (dt_upd >= std::chrono::milliseconds(0) && dt_upd <= std::chrono::hours(6)) {
                        pos += dt_upd;
                    }
                }
                std::wstring title{props.Title()}, artist{props.Artist()}, album{props.AlbumTitle()};
                // Apple Music puts "Artist \u2014 Album" in the artist line: extract album if empty, then keep the artist.
                if (target == 2) {
                    const size_t d = artist.find(L" \u2014 ");
                    if (d != std::wstring::npos) {
                        if (album.empty() && d + 3 < artist.size()) album = artist.substr(d + 3);
                        artist.resize(d);
                    }
                }
                // Non-blocking live UIA snapshot for AppleMusic.exe & SoundCloud Store App:
                // - CRITICAL: When GSMTC session `s` is active, NEVER overwrite GSMTC's `playing` (`pb.PlaybackStatus()`)
                //   with `ua.playing`! WinUI3 freezes XAML UIAutomation properties when AppleMusic.exe is minimized,
                //   which previously overwrote live `playing=true` with stale `ua.playing=false` (breaking widget icon,
                //   widget Play/Pause toggle, and lyrics RichSync prefill!).
                // - Only merge UIA timeline (`pos_s` / `len_s`) when UIA's song title matches GSMTC's current song title!
                bool have_uia_pos = false;
                bool apple_uia_scrub_detected = false;
                double uia_pos_s = 0.0;
                double uia_len_s = 0.0;
                ULONGLONG uia_song_changed_ms = 0;
                const ULONGLONG poll_now_ms = GetTickCount64();
                if (target == 2 && is_apple_app(aumid)) {
                    AppleUiaState ua{};
                    if (apple_uia_get_cached(ua) && ua.window && ua.has_song) {
                        if (title.empty() && !ua.title.empty()) title = ua.title;
                        if (artist.empty() && !ua.artist.empty()) artist = ua.artist;
                        if (!title.empty() && same_title_ci(ua.title, title)) {
                            uia_song_changed_ms = ua.song_changed_ms;
                            if (ua.len_s > 0.5) {
                                uia_len_s = ua.len_s;
                            }
                            if (uia_obs_song != ua.title) {
                                uia_obs_song = ua.title;
                                uia_prev_obs_pos = ua.pos_s;
                                uia_natural_ticks = 0;
                            } else if (playing && seek_hold_until <= poll_now_ms) {
                                const double d_uia = ua.pos_s - uia_prev_obs_pos;
                                if (uia_prev_obs_pos >= 0.0 && d_uia >= 0.35 && d_uia <= 2.6) {
                                    if (uia_natural_ticks < 8) ++uia_natural_ticks;
                                    uia_prev_obs_pos = ua.pos_s;
                                } else if (std::fabs(d_uia) > 2.6) {
                                    // User manually dragged slider in foreground Apple Music window
                                    if (uia_prev_obs_pos >= 0.0 && apple_uia_is_foreground()) {
                                        apple_uia_scrub_detected = true;
                                    }
                                    uia_prev_obs_pos = ua.pos_s;
                                    uia_natural_ticks = 2;
                                }
                            } else {
                                uia_prev_obs_pos = ua.pos_s;
                            }
                            // CRITICAL: Minimized WinUI3 AppleMusic.exe freezes LCDScrubber.Value at 0.0 (or at the last
                            // SetValue after a seek) with times -1 / --1! Only treat ua.pos_s as live when MiniPlayer's
                            // live clock is visible OR the slider is genuinely ticking forward on its own.
                            if (ua.has_live_clock || uia_natural_ticks >= 2) {
                                uia_pos_s = (ua.len_s > 0.5) ? std::clamp(ua.pos_s, 0.0, ua.len_s) : std::max(0.0, ua.pos_s);
                                have_uia_pos = true;
                            }
                        }
                    }
                } else if (target == 1 && is_spotify_app(aumid)) {
                    SpotifyUiaState spu{};
                    if (spotify_uia_get_cached(spu) && spu.has_times && spu.len_s > 5.0) {
                        uia_len_s = spu.len_s;
                        const double cur_sp_pos = std::clamp(spu.pos_s, 0.0, spu.len_s);
                        static double s_sp_uia_prev = -1.0;
                        static ULONGLONG s_sp_uia_moved_ms = 0;
                        static std::wstring s_sp_uia_song;
                        if (s_sp_uia_song != title) {
                            s_sp_uia_song = title;
                            s_sp_uia_prev = cur_sp_pos;
                            s_sp_uia_moved_ms = (last_key.empty() && cur_sp_pos > 0.5) ? poll_now_ms : 0ULL;
                        } else if (std::fabs(cur_sp_pos - s_sp_uia_prev) >= 0.25) {
                            s_sp_uia_prev = cur_sp_pos;
                            s_sp_uia_moved_ms = poll_now_ms;
                        }
                        // Only trust Spotify's UIA slider position while it is actively ticking (or on initial mid-song attach);
                        // if Chromium freezes the slider while minimized, fall back seamlessly to the 48 kHz WASAPI clock!
                        if (s_sp_uia_moved_ms != 0 && (poll_now_ms - s_sp_uia_moved_ms) < 2200ULL) {
                            uia_pos_s = cur_sp_pos;
                            have_uia_pos = true;
                        }
                    }
                } else if (target == 3 && is_soundcloud_app(aumid)) {
                    SoundCloudUiaState sc{};
                    if (soundcloud_uia_get_cached(sc) && sc.window) {
                        if (title.empty() && !sc.title.empty()) title = sc.title;
                        if (artist.empty() && !sc.artist.empty()) artist = sc.artist;
                        if (sc.has_times && (sc.title.empty() || title.empty() || same_title_ci(sc.title, title))) {
                            if (sc.len_s > 0.5) uia_len_s = sc.len_s;
                            uia_pos_s = (sc.len_s > 0.5) ? std::clamp(sc.pos_s, 0.0, sc.len_s) : std::max(0.0, sc.pos_s);
                            have_uia_pos = true;
                        }
                    }
                }

                const std::wstring cur_song_key = title + L"\n" + artist;
                if (cur_song_key != last_key && !last_key.empty()) {
                    // Microsoft Store AppleMusic.exe updates GSMTC Title/Artist/Thumbnail on track skip, but leaves
                    // GetTimelineProperties() (EndTime, Position, LastUpdatedTime) frozen from Track 1! Detect unchanged
                    // GSMTC timeline across a song change and reject it until GSMTC emits a fresh timeline update.
                    const bool tl_unchanged = have_prev_poll_tl &&
                        (upd == prev_poll_tl_upd ||
                         (raw_tl_len_s > 0.5 && std::fabs(raw_tl_len_s - prev_poll_tl_len_s) < 0.02 &&
                          std::fabs(raw_tl_pos_only_s - prev_poll_tl_pos_s) < 0.05));
                    const bool recent_skip_mid_tl =
                        (last_skip_cmd_ms != 0 && (poll_now_ms - last_skip_cmd_ms) < 2200ULL && raw_tl_pos_only_s > 2.5);
                    if (tl_unchanged || recent_skip_mid_tl || (have_prev_poll_tl && upd <= prev_poll_tl_upd && raw_tl_pos_only_s > 2.5)) {
                        stale_tl_active = true;
                        stale_tl_upd = upd;
                        stale_tl_len_s = raw_tl_len_s;
                        stale_tl_pos_s = raw_tl_pos_only_s;
                    } else {
                        stale_tl_active = false;
                    }
                } else if (stale_tl_active) {
                    if (upd != stale_tl_upd &&
                        (std::fabs(raw_tl_len_s - stale_tl_len_s) >= 0.05 ||
                         std::fabs(raw_tl_pos_only_s - stale_tl_pos_s) >= 0.25 ||
                         raw_tl_pos_only_s < 1.5)) {
                        stale_tl_active = false;
                    }
                }
                have_prev_poll_tl = true;
                prev_poll_tl_upd = upd;
                prev_poll_tl_len_s = raw_tl_len_s;
                prev_poll_tl_pos_s = raw_tl_pos_only_s;

                tl_len_s = stale_tl_active ? 0.0 : raw_tl_len_s;
                if (uia_len_s > 0.5) tl_len_s = uia_len_s;

                const ULONGLONG now_wall = GetTickCount64();
                if (playing && wall_last_ms != 0 && now_wall > wall_last_ms) {
                    wall_pos_s += std::min<double>((now_wall - wall_last_ms) / 1000.0, 0.75);
                }
                wall_last_ms = now_wall;

                double gsmtc_at_s = std::chrono::duration<double>(pos - tl.StartTime()).count();
                if (!std::isfinite(gsmtc_at_s) || gsmtc_at_s < 0.0 || gsmtc_at_s > 86400.0) gsmtc_at_s = 0.0;
                const bool gsmtc_has_timeline = !stale_tl_active && (raw_tl_len_s > 0.5 || raw_tl_pos_only_s > 0.05);
                // Spotify Desktop often reports EndTime > 0 with Position == 0 and LastUpdatedTime == 0 (duration-only timeline).
                // Only treat GSMTC as providing a real playback timestamp when Position > 0 or LastUpdatedTime is valid & advancing!
                const bool gsmtc_has_live_pos = !stale_tl_active &&
                    (raw_tl_pos_only_s > 0.05 || (upd.time_since_epoch().count() > 0 && gsmtc_at_s > 0.05));

                const int status = (int)pb.PlaybackStatus();
                if (cur_song_key != last_key || status != last_status) {
                    if (cur_song_key != last_key) {
                        const bool first_lock_on_source = last_key.empty();
                        const bool stale_prev_uia = !first_lock_on_source && have_uia_pos && uia_pos_s > 3.5 &&
                                                    last_uia_raw_pos >= 0.0 && std::fabs(uia_pos_s - last_uia_raw_pos) < 0.25;
                        ++song_id;
                        seek_hold_until = 0;
                        seek_gsmtc_guard_until = 0;
                        uia_natural_ticks = 0;
                        apple_seeked_this_song = false;
                        had_fresh_tl_this_song = false;
                        needs_initial_mid_lock = first_lock_on_source;
                        tl_consistent_drift_ticks = 0;
                        tl_last_drift_s = 0.0;
                        song_change_wall_ms = first_lock_on_source ? 0ULL : now_wall;
                        song_audio_anchored = first_lock_on_source;
                        const bool is_apple_smtc_init = (target == 2 && is_apple_app(aumid));
                        if (have_uia_pos && !stale_prev_uia) {
                            song_base_pos_s = uia_pos_s + (playing ? 0.05 : 0.0);
                            frozen_cap_pos_s = song_base_pos_s;
                            has_frozen_cap_pos = true;
                            wall_pos_s = song_base_pos_s;
                            last_uia_raw_pos = uia_pos_s;
                            last_uia_move_ms = now_wall;
                            song_audio_anchored = true;
                            needs_initial_mid_lock = false;
                        } else if (gsmtc_has_live_pos && first_lock_on_source) {
                            // Note: main.cpp ALREADY subtracts the exact live XApu + g_ring pipeline lag (~560 ms) via
                            // game_audio_audible_lag_ms(), and gsmtc_at_s ALREADY extrapolates tl.Position() by
                            // (winrt::clock::now() - tl.LastUpdatedTime()). Keep WASAPI lead tight (~0.05s) so lyrics never race ahead!
                            const double apple_wasapi_lead = (is_apple_smtc_init && playing) ? 0.05 : 0.0;
                            song_base_pos_s = (tl_len_s > 0.5)
                                ? std::clamp((playing ? gsmtc_at_s : raw_tl_pos_only_s) + apple_wasapi_lead, 0.0, tl_len_s)
                                : ((playing ? gsmtc_at_s : raw_tl_pos_only_s) + apple_wasapi_lead);
                            frozen_cap_pos_s = song_base_pos_s;
                            has_frozen_cap_pos = true;
                            wall_pos_s = song_base_pos_s;
                            last_uia_raw_pos = -1.0;
                            song_audio_anchored = true;
                            needs_initial_mid_lock = false;
                        } else if (!first_lock_on_source && playing) {
                            double lead_s = 0.0;
                            if (g_in_helper || !spotcap_ok() || spotcap_failed()) {
                                lead_s = 0.05;
                                if (uia_song_changed_ms != 0 && now_wall >= uia_song_changed_ms &&
                                    (now_wall - uia_song_changed_ms) <= 2000ULL) {
                                    lead_s = (now_wall - uia_song_changed_ms) / 1000.0 + 0.05;
                                }
                                song_audio_anchored = true;
                            }
                            song_base_pos_s = lead_s;
                            frozen_cap_pos_s = lead_s;
                            has_frozen_cap_pos = true;
                            wall_pos_s = lead_s;
                            last_uia_raw_pos = -1.0;
                        } else {
                            song_base_pos_s = 0.0;
                            frozen_cap_pos_s = 0.0;
                            has_frozen_cap_pos = true;
                            wall_pos_s = 0.0;
                            if (!stale_prev_uia) last_uia_raw_pos = -1.0;
                        }
                        // Preserve the previous track's exact JPEG bytes so we NEVER publish lagging stale artwork
                        // from Song A under Song B's key while Apple Music/Spotify is still swapping GSMTC Thumbnail!
                        if (!prev_thumb_bytes.empty()) {
                            prev_song_thumb_bytes = prev_thumb_bytes;
                        }
                        prev_song_album = last_album;
                        last_album = album;
                        thumb_got_distinct = false;
                        prev_thumb_bytes.clear();
                        {
                            std::lock_guard<std::mutex> tlk(g_thumb_mu);
                            g_thumb_bytes.clear();
                            g_thumb_key.clear();
                        }
                        thumb_refresh_at = now_wall + 100;
                        thumb_retries = 18;
                    } else {
                        if (status == 2 || status == 3) {
                            wall_pos_s = 0.0;
                        } else if (status == 4 && last_status != 4) {
                            // Resumed from Paused/Opened -> Playing: re-evaluate GSMTC timeline UNLESS we just performed
                            // an in-game lyric/scrubber seek (otherwise WinUI3's 1.5s lagging GSMTC yanks us backwards!).
                            if (!apple_seeked_this_song && now_wall >= seek_gsmtc_guard_until) {
                                had_fresh_tl_this_song = false;
                                tl_consistent_drift_ticks = 0;
                            }
                        }
                        bool have_thumb = false;
                        {
                            std::lock_guard<std::mutex> tlk(g_thumb_mu);
                            have_thumb = !g_thumb_bytes.empty();
                        }
                        if (!have_thumb && status == 4) {
                            thumb_retries = std::max(thumb_retries, 8);
                            thumb_refresh_at = now_wall + 100;
                        }
                    }
                    if (!playing && seek_hold_until > now_wall) {
                        seek_pos += (now_wall - seek_tick) / 1000.0;
                        seek_tick = now_wall;
                    } else if (playing && seek_hold_until > now_wall) {
                        seek_tick = now_wall;
                    }
                    last_key = cur_song_key;
                    last_status = status;
                    static const char* const kStatus[] = {"closed", "opened", "changing", "stopped", "playing", "paused"};
                    L("media: %s reports %s, song '%s', artist '%s', length %.0f s", kName[target],
                      status >= 0 && status <= 5 ? kStatus[status] : "?", narrow(title).c_str(), narrow(artist).c_str(),
                      tl_len_s);
                }

                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = target;
                g_state.found = true;
                g_state.playing = playing;
                bool session_can_seek = (target == 2 && is_apple_app(aumid)) ||
                                        (target == 1 && is_spotify_app(aumid) && spotify_uia_running());
                if (!session_can_seek) {
                    try {
                        if (auto ctrls = pb.Controls()) {
                            session_can_seek = ctrls.IsPlaybackPositionEnabled();
                        }
                    } catch (...) {}
                }
                g_state.can_seek = session_can_seek;
                g_state.title = narrow(title);
                g_state.artist = narrow(artist);
                g_state.len_s = tl_len_s;
                const bool is_apple_smtc = (target == 2 && is_apple_app(aumid));
                double cap_elapsed_s = 0.0;
                const bool have_cap_clock = !g_in_helper && spotcap_ok() && !spotcap_failed() &&
                                            spotcap_get_song_elapsed_s(song_id, cap_elapsed_s);
                double at_s = wall_pos_s;
                if (seek_hold_until > now_wall) {
                    if (have_cap_clock) {
                        at_s = song_base_pos_s + cap_elapsed_s;
                    } else {
                        at_s = seek_pos + (playing ? (now_wall - seek_tick) / 1000.0 : 0.0);
                    }
                    wall_pos_s = at_s;
                    if (have_uia_pos && (now_wall - seek_tick) >= 400ULL && std::fabs(uia_pos_s - at_s) <= 1.25) {
                        last_uia_raw_pos = uia_pos_s;
                        last_uia_move_ms = now_wall;
                        seek_hold_until = 0;
                    }
                } else if (have_cap_clock) {
                    // Drive playhead directly from our exact 48 kHz WASAPI sample counter across ALL captured players
                    // (Spotify, Apple Music, SoundCloud), immune to Spotify's zero-position SMTC timeline and
                    // Apple Music WinUI3's 1.5-1.9s lagging GSMTC bursts! Re-anchor ONLY on real desktop scrubs or mid-song attaches.
                    double sample_pos_s = song_base_pos_s + cap_elapsed_s;
                    if (!playing && has_frozen_cap_pos) {
                        sample_pos_s = frozen_cap_pos_s;
                    }
                    const bool apple_desktop_fg = is_apple_smtc && apple_uia_is_foreground();
                    if (have_uia_pos) {
                        const double live_uia_s = uia_pos_s + (playing ? 0.05 : 0.0);
                        // On Apple Music while playing, ONLY let UIA re-anchor on initial mid-song attach OR when the
                        // user actually dragged the slider in the foreground Apple Music window (never on passive lag!).
                        const bool allow_uia_reanchor = !is_apple_smtc || !playing || needs_initial_mid_lock ||
                                                        (apple_desktop_fg && apple_uia_scrub_detected);
                        const double uia_snap_thresh = is_apple_smtc ? 3.5 : 3.2;
                        if (allow_uia_reanchor && now_wall >= seek_gsmtc_guard_until && std::fabs(live_uia_s - sample_pos_s) > uia_snap_thresh) {
                            L("media: re-anchored playhead via UIA %.2fs -> %.2fs (init=%d fg=%d scrub=%d)",
                              sample_pos_s, live_uia_s, (int)needs_initial_mid_lock, (int)apple_desktop_fg, (int)apple_uia_scrub_detected);
                            song_base_pos_s = live_uia_s;
                            spotcap_reset_song_elapsed();
                            sample_pos_s = song_base_pos_s;
                            frozen_cap_pos_s = sample_pos_s;
                            has_frozen_cap_pos = true;
                            needs_initial_mid_lock = false;
                        }
                    } else if (gsmtc_has_live_pos) {
                        if (apple_seeked_this_song && now_wall >= seek_gsmtc_guard_until && upd != apple_seek_tl_upd) {
                            apple_seeked_this_song = false;
                            // Re-baseline GSMTC delta tracker cleanly after the guard window so the next tick never sees a fake jump!
                            had_fresh_tl_this_song = true;
                            prev_fresh_tl_upd = upd;
                            prev_fresh_tl_pos_s = raw_tl_pos_only_s;
                            prev_fresh_tl_wall_ms = now_wall;
                            tl_consistent_drift_ticks = 0;
                        }
                        if (!apple_seeked_this_song && now_wall >= seek_gsmtc_guard_until) {
                            const double dt_since_upd_s = (upd.time_since_epoch().count() > 0)
                                ? std::chrono::duration<double>(winrt::clock::now() - upd).count()
                                : 99.0;
                            // Note: gsmtc_at_s already extrapolates tl.Position() by (winrt::clock::now() - upd) when playing,
                            // and WinUI3 AppleMusic.exe frequently delivers GSMTC IPC 0.4s-2.5s after stamping LastUpdatedTime!
                            const bool valid_tl_age = (dt_since_upd_s >= -0.5 && dt_since_upd_s <= 15.0);
                            if (!playing) {
                                // While paused, if GSMTC exposes a real non-zero paused timestamp that differs from our
                                // frozen position (e.g. attached while app was minimized & paused mid-song), lock to it!
                                if (needs_initial_mid_lock && raw_tl_pos_only_s > 0.05 && std::fabs(raw_tl_pos_only_s - sample_pos_s) > 1.05) {
                                    song_base_pos_s = (tl_len_s > 0.5)
                                        ? std::clamp(raw_tl_pos_only_s, 0.0, tl_len_s)
                                        : raw_tl_pos_only_s;
                                    spotcap_reset_song_elapsed();
                                    sample_pos_s = song_base_pos_s;
                                    frozen_cap_pos_s = sample_pos_s;
                                    has_frozen_cap_pos = true;
                                    needs_initial_mid_lock = false;
                                }
                            } else if (!had_fresh_tl_this_song) {
                                if (raw_tl_pos_only_s > 0.05 || (valid_tl_age && dt_since_upd_s < 1.5)) {
                                    had_fresh_tl_this_song = true;
                                    prev_fresh_tl_upd = upd;
                                    prev_fresh_tl_pos_s = raw_tl_pos_only_s;
                                    prev_fresh_tl_wall_ms = now_wall;
                                    tl_consistent_drift_ticks = 0;
                                    // CRITICAL: On Apple Music, ONLY snap to GSMTC on initial mid-song attach (needs_initial_mid_lock)!
                                    // WinUI3 AppleMusic.exe frequently flushes the PREVIOUS track's old Position (e.g. 18.8s)
                                    // 3-5 seconds after a song skip; snapping a freshly started track to that stale packet
                                    // teleports lyrics forward mid-song! Trust our exact 48 kHz WASAPI clock instead.
                                    const bool allow_first_tl_lock = (!is_apple_smtc || needs_initial_mid_lock);
                                    if (allow_first_tl_lock && valid_tl_age && raw_tl_pos_only_s > 0.05) {
                                        const double est_wasapi_s = (tl_len_s > 0.5)
                                            ? std::clamp(gsmtc_at_s + 0.05, 0.0, tl_len_s)
                                            : (gsmtc_at_s + 0.05);
                                        const double lock_thresh_s = (song_base_pos_s < 0.05 && sample_pos_s < 6.0) ? (is_apple_smtc ? 2.85 : 1.85) : 1.05;
                                        if (std::fabs(est_wasapi_s - sample_pos_s) > lock_thresh_s) {
                                            L("media: initial GSMTC playhead lock %.2fs -> %.2fs (apple=%d)",
                                              sample_pos_s, est_wasapi_s, (int)is_apple_smtc);
                                            song_base_pos_s = est_wasapi_s;
                                            spotcap_reset_song_elapsed();
                                            sample_pos_s = song_base_pos_s;
                                            frozen_cap_pos_s = sample_pos_s;
                                            has_frozen_cap_pos = true;
                                            needs_initial_mid_lock = false;
                                        }
                                    }
                                    if (is_apple_smtc && needs_initial_mid_lock) {
                                        needs_initial_mid_lock = false;
                                    }
                                }
                            } else if (upd != prev_fresh_tl_upd) {
                                const double dt_tl_s = (now_wall > prev_fresh_tl_wall_ms)
                                    ? ((now_wall - prev_fresh_tl_wall_ms) / 1000.0)
                                    : 0.0;
                                const double expected_tl_s = prev_fresh_tl_pos_s + (playing ? dt_tl_s : 0.0);
                                const double tl_jump_s = raw_tl_pos_only_s - expected_tl_s;
                                prev_fresh_tl_upd = upd;
                                prev_fresh_tl_pos_s = raw_tl_pos_only_s;
                                prev_fresh_tl_wall_ms = now_wall;
                                const bool desktop_restart = (raw_tl_pos_only_s < 1.2 && sample_pos_s > 8.0);
                                const double est_wasapi_s = (tl_len_s > 0.5)
                                    ? std::clamp(gsmtc_at_s + (playing ? 0.05 : 0.0), 0.0, tl_len_s)
                                    : (gsmtc_at_s + (playing ? 0.05 : 0.0));
                                // On Apple Music while actively playing:
                                //  - When in-game (!apple_desktop_fg): NEVER let GSMTC yank our exact 48 kHz WASAPI clock!
                                //  - When Apple Music IS focused (apple_desktop_fg): ONLY re-anchor on a true discontinuous
                                //    scrub jump (|tl_jump_s| > 3.5s or restart), NEVER on passive WinUI3 1.7-2.4s GSMTC lag!
                                const bool allow_mid_gsmtc_jump = (!is_apple_smtc || !playing || apple_desktop_fg);
                                const double jump_thresh_s = is_apple_smtc ? 3.5 : 2.8;
                                if (allow_mid_gsmtc_jump && (desktop_restart || std::fabs(tl_jump_s) > jump_thresh_s)) {
                                    const double new_pos_s = desktop_restart
                                        ? std::clamp(gsmtc_at_s + (playing ? 0.04 : 0.0), 0.0, est_wasapi_s)
                                        : est_wasapi_s;
                                    L("media: re-anchored playhead via GSMTC jump %.2fs -> %.2fs (tl_jump=%.2fs restart=%d fg=%d)",
                                      sample_pos_s, new_pos_s, tl_jump_s, (int)desktop_restart, (int)apple_desktop_fg);
                                    song_base_pos_s = new_pos_s;
                                    spotcap_reset_song_elapsed();
                                    sample_pos_s = song_base_pos_s;
                                    frozen_cap_pos_s = sample_pos_s;
                                    has_frozen_cap_pos = true;
                                    tl_consistent_drift_ticks = 0;
                                } else if (!is_apple_smtc && playing && valid_tl_age) {
                                    const double drift_s = est_wasapi_s - sample_pos_s;
                                    if (std::fabs(drift_s) > 2.65) {
                                        // Large >2.65s discrepancy (e.g. delayed first post-resume timeline update): snap immediately!
                                        song_base_pos_s = est_wasapi_s;
                                        spotcap_reset_song_elapsed();
                                        sample_pos_s = song_base_pos_s;
                                        frozen_cap_pos_s = sample_pos_s;
                                        has_frozen_cap_pos = true;
                                        tl_consistent_drift_ticks = 0;
                                    } else if (std::fabs(drift_s) > 2.35) {
                                        if (tl_consistent_drift_ticks > 0 && (drift_s * tl_last_drift_s) > 0.0) {
                                            ++tl_consistent_drift_ticks;
                                        } else {
                                            tl_consistent_drift_ticks = 1;
                                        }
                                        tl_last_drift_s = drift_s;
                                        if (tl_consistent_drift_ticks >= 2) {
                                            song_base_pos_s = est_wasapi_s;
                                            spotcap_reset_song_elapsed();
                                            sample_pos_s = song_base_pos_s;
                                            frozen_cap_pos_s = sample_pos_s;
                                            has_frozen_cap_pos = true;
                                            tl_consistent_drift_ticks = 0;
                                        }
                                    } else {
                                        tl_consistent_drift_ticks = 0;
                                    }
                                }
                            }
                        }
                    }
                    if (playing) {
                        frozen_cap_pos_s = sample_pos_s;
                        has_frozen_cap_pos = true;
                    }
                    song_audio_anchored = true;
                    wall_pos_s = sample_pos_s;
                    at_s = wall_pos_s;
                } else if (have_uia_pos) {
                    song_audio_anchored = true;
                    const bool is_float_uia = std::fabs(uia_pos_s - std::round(uia_pos_s)) > 0.005;
                    const double live_uia_s = uia_pos_s + (playing ? (is_float_uia ? 0.04 : 0.14) : 0.0);
                    if (last_uia_raw_pos < 0.0 || std::fabs(uia_pos_s - last_uia_raw_pos) >= 0.25) {
                        // UIA ticked a whole second or user scrubbed in the desktop app: lock with +180ms poll/floor compensation!
                        last_uia_raw_pos = uia_pos_s;
                        last_uia_move_ms = now_wall;
                        if (!playing || std::fabs(wall_pos_s - live_uia_s) > 1.15) {
                            wall_pos_s = live_uia_s;
                        } else {
                            wall_pos_s = std::clamp(wall_pos_s, live_uia_s, live_uia_s + 0.85);
                        }
                    } else if (!playing) {
                        if ((now_wall - last_uia_move_ms) < 2000ULL || wall_pos_s <= 0.05) {
                            wall_pos_s = uia_pos_s;
                        }
                    } else if ((now_wall - last_uia_move_ms) < 1500ULL) {
                        // UIA is actively updating every second: keep sub-second glide bounded within [live_uia_s, live_uia_s+1.05]
                        wall_pos_s = std::clamp(wall_pos_s, live_uia_s, live_uia_s + 1.05);
                    }
                    // If (now_wall - last_uia_move_ms) >= 1500ULL while playing, the app window is minimized and
                    // Windows froze its UI controls: wall_pos_s continues gliding smoothly at 1.0x real-time!
                    at_s = wall_pos_s;
                } else if (gsmtc_has_timeline) {
                    const bool waiting_cdn_first_sample =
                        playing && !apple_seeked_this_song && song_change_wall_ms != 0 &&
                        now_wall >= song_change_wall_ms && (now_wall - song_change_wall_ms) < 1600ULL &&
                        !g_in_helper && spotcap_ok() && !spotcap_failed() &&
                        raw_tl_pos_only_s <= 0.05 && spotcap_song_first_audio_ms(song_id) == 0ULL;
                    if (waiting_cdn_first_sample) {
                        // Hold playhead at 0.0s while CDN buffers initial silence before frame 0 arrives
                        wall_pos_s = 0.0;
                    } else if ((is_apple_smtc && apple_seeked_this_song && upd == apple_seek_tl_upd) ||
                               now_wall < seek_gsmtc_guard_until) {
                        // Keep post-seek glide while guarded
                        song_audio_anchored = true;
                    } else {
                        song_audio_anchored = true;
                        if (is_apple_smtc && apple_seeked_this_song && upd != apple_seek_tl_upd) {
                            apple_seeked_this_song = false;
                        }
                        // CRITICAL: Only overwrite wall_pos_s when GSMTC actually reports a live position!
                        // Spotify Desktop publishes EndTime > 0 with Position == 0 & LastUpdatedTime == 0:
                        // previously `wall_pos_s > 0.35` was NEVER met on 100ms polls (0.10 < 0.35), pinning pos_s at 0:00 forever!
                        if (gsmtc_has_live_pos) {
                            wall_pos_s = gsmtc_at_s;
                        }
                    }
                    at_s = wall_pos_s;
                } else {
                    // Minimized zero-timeline GSMTC session (e.g. minimized AppleMusic.exe / SoundCloud):
                    // Lock t=0 to the exact hardware timestamp when spotcap receives the new track's first non-zero PCM sample!
                    if (!playing && !song_audio_anchored && song_change_wall_ms != 0) {
                        // Track was paused (e.g. skipped while out of car): keep wall_pos_s as-is so later car resume doesn't jump.
                        song_audio_anchored = true;
                    } else if (!song_audio_anchored && !apple_seeked_this_song && playing &&
                               !g_in_helper && spotcap_ok() && !spotcap_failed() &&
                               song_change_wall_ms != 0 && now_wall >= song_change_wall_ms) {
                        const unsigned long long first_ms = spotcap_song_first_audio_ms(song_id);
                        if (first_ms != 0 && now_wall >= first_ms) {
                            const ULONGLONG gap_after_title_ms = (first_ms > song_change_wall_ms) ? (first_ms - song_change_wall_ms) : 0ULL;
                            // If audio was already streaming when GSMTC delivered the title update (gap <= 90 ms), compensate +0.18 s
                            // for GSMTC's async MediaProperties notification latency; if CDN buffered silence first (gap > 90 ms),
                            // first_ms is genuine frame 0 (+0.02 s packet duration).
                            const double onset_comp_s = (gap_after_title_ms <= 90ULL) ? 0.18 : 0.02;
                            wall_pos_s = (now_wall - first_ms) / 1000.0 + onset_comp_s;
                            song_audio_anchored = true;
                        } else if ((now_wall - song_change_wall_ms) < 1100ULL) {
                            // Still receiving digital-zero silence during CDN track load
                            wall_pos_s = 0.0;
                        } else {
                            song_audio_anchored = true;
                        }
                    }
                    at_s = wall_pos_s;
                }
                g_state.pos_s = (g_state.len_s > 0.0) ? std::clamp(at_s, 0.0, g_state.len_s) : std::max(0.0, at_s);
                g_state.song_id = song_id;
                if (thumb_refresh_at && GetTickCount64() >= thumb_refresh_at) {
                    thumb_refresh_at = 0;
                    bool got_new_thumb = false;
                    size_t got_thumb_sz = 0;
                    try {
                        if (auto tref = props.Thumbnail()) {
                            auto rop = tref.OpenReadAsync();
                            auto st = rop ? rop.get() : nullptr;
                            const uint64_t sz = st ? st.Size() : 0;
                            if (sz > 0 && sz <= 4u * 1024u * 1024u) {
                                auto inp = st.GetInputStreamAt(0);
                                if (inp) {
                                    winrt::Windows::Storage::Streams::DataReader dr(inp);
                                    if (auto lop = dr.LoadAsync(static_cast<uint32_t>(sz))) lop.get();
                                    std::vector<uint8_t> buf(static_cast<size_t>(sz));
                                    dr.ReadBytes(buf);
                                    const bool same_as_prev_song =
                                        !prev_song_thumb_bytes.empty() && (buf == prev_song_thumb_bytes);
                                    const bool same_album =
                                        !album.empty() && !prev_song_album.empty() && (album == prev_song_album);
                                    // Reject stale previous-song GSMTC bytes when switching tracks/albums; allow
                                    // identical bytes ONLY if GSMTC confirms the exact same album after a brief wait.
                                    const bool accept_buf = !buf.empty() && buf != prev_thumb_bytes &&
                                        (!same_as_prev_song || (same_album && thumb_retries <= 14));
                                    if (accept_buf) {
                                        got_thumb_sz = buf.size();
                                        prev_thumb_bytes = buf;
                                        if (!same_as_prev_song) thumb_got_distinct = true;
                                        std::lock_guard<std::mutex> tlk(g_thumb_mu);
                                        g_thumb_key = narrow(artist) + "|" + narrow(title);
                                        g_thumb_bytes = std::move(buf);
                                        g_thumb_seq.fetch_add(1);
                                        got_new_thumb = true;
                                    }
                                }
                            }
                        }
                    } catch (...) {}
                    if (got_new_thumb && got_thumb_sz >= 7500) {
                        if (thumb_got_distinct && thumb_retries > 1) {
                            // Do one follow-up check in case GSMTC pushed a preview before the final cover
                            thumb_retries = 1;
                            thumb_refresh_at = GetTickCount64() + 500;
                        } else {
                            thumb_retries = 0;
                        }
                    } else if (--thumb_retries > 0) {
                        // Retry while Apple Music / Spotify finishes updating GSMTC thumbnail after a skip
                        thumb_refresh_at = GetTickCount64() + (got_new_thumb ? 400 : 165);
                    }
                }
            }
        } catch (...) {
            // The player closed or is busy; clear cached session and try again next round.
            cur = nullptr;
            last_aumid.clear();
            next_poll = 0;
        }
    }
    apple_leave(apple);
    LockSetForegroundWindow(LSFW_UNLOCK);
    try {
        if (restore_at) set_mixer_volume(restore_names, -1.0f);
        if (cur) {
            cur.TryPauseAsync().get();
            Sleep(400);   // let it go quiet before its full volume comes back
            set_mixer_volume(mixer_names(std::wstring{cur.SourceAppUserModelId()}), -1.0f);
        }
        set_mixer_volume(all_tracked_mixer_names(), -1.0f);
    } catch (...) {}
}


// ---- helper process (rundll32 "<this .asi>",SpotifyHelper <game pid>) ----------------------
// Shared memory: the game writes the wishes and commands, the helper writes the player state.
struct Shared {
    volatile LONG active, want_play, seek_ms;
    volatile float volume;
    volatile LONG cmd_w, cmd_r;
    LONG cmds[16];
    volatile LONG state_seq;          // odd while the helper writes the state
    LONG found, playing;
    unsigned song_id;
    double pos_s, len_s;
    char title[256], artist[256];
    volatile LONG log_w;
    char log[16][200];
    volatile ULONGLONG helper_ms;     // helper heartbeat
    LONG target;                      // which app the state belongs to
    LONG passive_target;
    unsigned passive_seq;
    volatile LONG seek_to_ms;
    LONG can_seek;
};
Shared* g_shm = nullptr;
HANDLE g_map = nullptr;

void clear_pending_seeks_internal() {
    g_seek_ms.store(0);
    g_seek_to_ms.store(-1);
    if (g_shm) {
        InterlockedExchange(&g_shm->seek_ms, 0);
        InterlockedExchange(&g_shm->seek_to_ms, -1);
    }
}
std::thread g_pump;
LONG g_log_r = 0;

std::wstring shm_name(DWORD pid) { return L"Local\\iMediaCustomRadio_Spotify_" + std::to_wstring(pid); }

bool map_shared(DWORD pid, bool create)
{
    g_map = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), shm_name(pid).c_str())
                   : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name(pid).c_str());
    if (!g_map) return false;
    g_shm = static_cast<Shared*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (g_shm && create) { memset(g_shm, 0, sizeof(Shared)); g_shm->volume = 1.0f; g_shm->seek_to_ms = -1; }
    return g_shm != nullptr;
}

bool start_helper()
{
    if (!map_shared(GetCurrentProcessId(), true)) return false;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&start_helper), &self);
    wchar_t path[MAX_PATH * 2] = {}, sys[MAX_PATH] = {};
    GetModuleFileNameW(self, path, MAX_PATH * 2);
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(sys) + L"\\rundll32.exe\" \"" + path + L"\",SpotifyHelper " +
                       std::to_wstring(GetCurrentProcessId());
    for (int t = 1; t <= 3; ++t)
        cmd += L" " + std::wstring(g_player[t].begin(), g_player[t].end()) + L" " + (g_launch[t] ? L"1" : L"0");
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    // Do NOT bind SpotifyHelper to a KILL_ON_JOB_CLOSE job: SpotifyHelperW already waits on
    // WaitForSingleObject(game) and needs ~500ms after game exit to pause media & restore mixer volumes!
    BOOL spawned = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                                  CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
    if (!spawned) {
        spawned = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    }
    if (!spawned) {
        L("spotify: could not start the helper (%lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    L("media: controlling Spotify / Apple Music through a helper process");
    // Pump: pass the helper's log lines on to radio.log.
    g_pump = std::thread([] {
        while (!g_quit) {
            Sleep(100);
            while (g_log_r < g_shm->log_w) {
                char line[201];
                memcpy(line, g_shm->log[g_log_r % 16], 200);
                line[200] = 0;
                ++g_log_r;
                L("%s", line);
            }
        }
    });
    return true;
}

void helper_log(const char* fmt, ...)
{
    if (!g_shm) return;
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    const LONG i = g_shm->log_w;
    memcpy(g_shm->log[i % 16], buf, sizeof buf);
    InterlockedIncrement(&g_shm->log_w);
}

} // namespace

void spotify_start(LogFn log, const SpotifyConfig& cfg)
{
    if (g_thread.joinable()) return;
    g_game_pid.store(GetCurrentProcessId());
    g_log = log;
    g_cfg = cfg;
    g_player[1] = cfg.player;
    g_launch[1] = cfg.launch;
    g_player[2] = cfg.apple_player;
    g_launch[2] = cfg.apple_launch;
    g_player[3] = cfg.soundcloud_player;
    g_launch[3] = cfg.soundcloud_launch;
    g_quit = false;
    g_thread = std::thread(run);
}

namespace {
std::mutex g_watch_mu;
std::unordered_map<std::wstring, float> g_watch_vols;
bool g_watch_spawned = false;

DWORD effective_game_pid()
{
    const DWORD gp = g_game_pid.load();
    return gp ? gp : GetCurrentProcessId();
}

std::wstring watch_state_path()
{
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    return std::wstring(tmp) + L"imedia_vol_" + std::to_wstring(effective_game_pid()) + L".txt";
}

struct WatchFileLock {
    HANDLE mtx = nullptr;
    WatchFileLock()
    {
        const std::wstring name = L"Local\\iMediaVolState_" + std::to_wstring(effective_game_pid());
        mtx = CreateMutexW(nullptr, FALSE, name.c_str());
        if (mtx) WaitForSingleObject(mtx, 500);
    }
    ~WatchFileLock()
    {
        if (mtx) {
            ReleaseMutex(mtx);
            CloseHandle(mtx);
        }
    }
};

std::unordered_map<std::wstring, float> read_watch_state_file_nolock()
{
    std::unordered_map<std::wstring, float> out;
    const std::wstring p = watch_state_path();
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    char buf[8192];
    DWORD rd = 0;
    std::string raw;
    while (ReadFile(h, buf, sizeof(buf), &rd, nullptr) && rd > 0) raw.append(buf, rd);
    CloseHandle(h);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = raw.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq != std::string::npos && eq > 0) {
            const std::string ks = line.substr(0, eq);
            const float fv = std::strtof(line.c_str() + eq + 1, nullptr);
            if (fv >= 0.02f && fv <= 1.0f) {
                const int wn = MultiByteToWideChar(CP_UTF8, 0, ks.c_str(), (int)ks.size(), nullptr, 0);
                if (wn > 0) {
                    std::wstring kw(wn, L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, ks.c_str(), (int)ks.size(), kw.data(), wn);
                    out[lower(kw)] = fv;
                }
            }
        }
        pos = eol + 1;
    }
    return out;
}

std::unordered_map<std::wstring, float> read_watch_state_file()
{
    WatchFileLock fl;
    return read_watch_state_file_nolock();
}

void merge_write_watch_state_locked(const std::wstring* remove_key = nullptr)
{
    WatchFileLock fl;
    auto merged = read_watch_state_file_nolock();
    if (remove_key) merged.erase(*remove_key);
    for (const auto& kv : g_watch_vols) {
        auto it = merged.find(kv.first);
        if (it == merged.end() || it->second >= 0.999f) merged[kv.first] = kv.second;
    }
    const std::wstring p = watch_state_path();
    if (merged.empty()) {
        DeleteFileW(p.c_str());
        return;
    }
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::string body;
    for (const auto& kv : merged) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "=%.4f\n", std::clamp(kv.second, 0.05f, 1.0f));
        body += narrow(kv.first) + buf;
    }
    DWORD wr = 0;
    WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &wr, nullptr);
    CloseHandle(h);
}

void ensure_vol_watchdog_locked()
{
    if (g_watch_spawned) return;
    const DWORD gpid = effective_game_pid();
    // Deduplicate watchdog spawning across the game process and SpotifyHelper
    const std::wstring ev_name = L"Local\\iMediaVolWatchSpawned_" + std::to_wstring(gpid);
    static HANDLE s_watch_ev = nullptr;
    if (!s_watch_ev) {
        SetLastError(0);
        s_watch_ev = CreateEventW(nullptr, TRUE, FALSE, ev_name.c_str());
        if (s_watch_ev && GetLastError() == ERROR_ALREADY_EXISTS) {
            g_watch_spawned = true;
            return;
        }
    }
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring ps1 = std::wstring(tmp) + L"imedia_volwatch.ps1";
    static const char kWatchScript[] =
R"PS(param([int]$TargetPid, [string]$StateFile, [switch]$Detach)
$logFile = Join-Path $env:TEMP 'imedia_volwatch.log'
function WLog([string]$msg) {
    try { Add-Content -Path $logFile -Value ("[" + (Get-Date -Format 'HH:mm:ss.fff') + "] " + $msg) -ErrorAction SilentlyContinue } catch {}
}
if ($Detach) {
    $childCmd = "powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$PSCommandPath`" -TargetPid $TargetPid -StateFile `"$StateFile`""
    $spawned = $false
    try {
        $st = New-CimInstance -ClassName Win32_ProcessStartup -Namespace root/cimv2 -Property @{ ShowWindow = [uint16]0 } -ClientOnly
        $res = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine = $childCmd; ProcessStartupInformation = $st }
        if ($res -and $res.ReturnValue -eq 0) {
            WLog "DETACH_OK via=CIM child_pid=$($res.ProcessId) target=$TargetPid"
            $spawned = $true
        }
    } catch { WLog "DETACH_CIM_ERR: $_" }
    if (-not $spawned) {
        try {
            $wmi = [wmiclass]'\\.\root\cimv2:Win32_Process'
            $st2 = ([wmiclass]'\\.\root\cimv2:Win32_ProcessStartup').CreateInstance()
            $st2.ShowWindow = 0
            $r2 = $wmi.Create($childCmd, $null, $st2)
            if ($r2 -and $r2.ReturnValue -eq 0) {
                WLog "DETACH_OK via=WMI child_pid=$($r2.ProcessId) target=$TargetPid"
                $spawned = $true
            }
        } catch { WLog "DETACH_WMI_ERR: $_" }
    }
    if ($spawned) { exit 0 }
    WLog "DETACH_FALLBACK_INPLACE pid=$PID target=$TargetPid"
}
WLog "WATCH_START pid=$PID target=$TargetPid state=$StateFile"
try {
    $p = Get-Process -Id $TargetPid -ErrorAction SilentlyContinue
    if ($p) { $p.WaitForExit() }
} catch {}
WLog "TARGET_EXITED target=$TargetPid"
$cs = @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public class IMediaVolWatch {
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool QueryFullProcessImageNameW(IntPtr h, uint flags, StringBuilder sb, ref uint size);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr CreateToolhelp32Snapshot(uint flags, uint pid);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool Process32FirstW(IntPtr snap, ref PROCESSENTRY32W pe);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool Process32NextW(IntPtr snap, ref PROCESSENTRY32W pe);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct PROCESSENTRY32W {
        public uint dwSize;
        public uint cntUsage;
        public uint th32ProcessID;
        public IntPtr th32DefaultHeapID;
        public uint th32ModuleID;
        public uint cntThreads;
        public uint th32ParentProcessID;
        public int pcPriClassBase;
        public uint dwFlags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)]
        public string szExeFile;
    }

    [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class MMDeviceEnumerator {}
    [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceEnumerator {
        [PreserveSig] int EnumAudioEndpoints(int dataFlow, uint stateMask, out IMMDeviceCollection devs);
        [PreserveSig] int GetDefaultAudioEndpoint(int dataFlow, int role, out IMMDevice dev);
    }
    [ComImport, Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceCollection {
        [PreserveSig] int GetCount(out uint count);
        [PreserveSig] int Item(uint index, out IMMDevice dev);
    }
    [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDevice {
        [PreserveSig] int Activate(ref Guid iid, int clsCtx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object iface);
    }
    [ComImport, Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionManager2 {
        int _0(); int _1();
        [PreserveSig] int GetSessionEnumerator(out IAudioSessionEnumerator e);
    }
    [ComImport, Guid("E2F5BB11-0570-40CA-ACDD-3AA01277DEE8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionEnumerator {
        [PreserveSig] int GetCount(out int count);
        [PreserveSig] int GetSession(int index, out IAudioSessionControl ctl);
    }
    [ComImport, Guid("F4B1A599-7266-4319-A8CA-E70ACB11E8CD"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionControl {}
    [ComImport, Guid("BFB7FF88-7239-4FC9-8FA2-07C950BE9C6D"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionControl2 {
        int _0(); int _1(); int _2(); int _3(); int _4(); int _5(); int _6(); int _7(); int _8();
        [PreserveSig] int GetSessionIdentifier([MarshalAs(UnmanagedType.LPWStr)] out string retVal);
        [PreserveSig] int GetSessionInstanceIdentifier([MarshalAs(UnmanagedType.LPWStr)] out string retVal);
        [PreserveSig] int GetProcessId(out uint pid);
    }
    [ComImport, Guid("87CE5498-68D6-44E5-9215-6DA47EF883D8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface ISimpleAudioVolume {
        [PreserveSig] int SetMasterVolume(float level, ref Guid ctx);
        [PreserveSig] int GetMasterVolume(out float level);
        [PreserveSig] int SetMute(bool mute, ref Guid ctx);
        [PreserveSig] int GetMute(out bool mute);
    }

    static string ExeFromPid(uint pid) {
        if (pid == 0) return "";
        IntPtr h = OpenProcess(0x1000, false, pid);
        if (h == IntPtr.Zero) return "";
        try {
            var sb = new StringBuilder(512);
            uint sz = 512;
            if (QueryFullProcessImageNameW(h, 0, sb, ref sz)) {
                string s = sb.ToString().ToLowerInvariant();
                int k = s.LastIndexOf('\\');
                return k >= 0 ? s.Substring(k + 1) : s;
            }
        } finally { CloseHandle(h); }
        return "";
    }

    static Dictionary<uint, KeyValuePair<uint, string>> BuildProcMap() {
        var map = new Dictionary<uint, KeyValuePair<uint, string>>();
        IntPtr snap = CreateToolhelp32Snapshot(2, 0);
        if (snap == IntPtr.Zero || snap == new IntPtr(-1)) return map;
        try {
            var pe = new PROCESSENTRY32W();
            pe.dwSize = (uint)Marshal.SizeOf(typeof(PROCESSENTRY32W));
            if (Process32FirstW(snap, ref pe)) {
                do {
                    string name = (pe.szExeFile ?? "").ToLowerInvariant();
                    map[pe.th32ProcessID] = new KeyValuePair<uint, string>(pe.th32ParentProcessID, name);
                } while (Process32NextW(snap, ref pe));
            }
        } finally { CloseHandle(snap); }
        return map;
    }

    static bool TryResolveTarget(uint pid, string exe, string sid, Dictionary<uint, KeyValuePair<uint, string>> procs, Dictionary<string, float> want, out float target) {
        target = 1.0f;
        if (exe.Length > 0 && want.TryGetValue(exe, out target)) return true;
        if (exe == "msedgewebview2.exe" && pid != 0) {
            uint cur = pid;
            for (int hop = 0; hop < 6 && cur != 0; hop++) {
                KeyValuePair<uint, string> info;
                if (!procs.TryGetValue(cur, out info)) break;
                if (hop > 0) {
                    if (want.TryGetValue(info.Value + ":webview", out target)) return true;
                    if (want.TryGetValue(info.Value, out target)) return true;
                }
                if (info.Key == cur) break;
                cur = info.Key;
            }
            // Fallback: if any :webview key is tracked and this webview session is clamped near zero, restore it
            foreach (var kv in want) {
                if (kv.Key.EndsWith(":webview")) { target = kv.Value; return true; }
            }
        }
        if (!string.IsNullOrEmpty(sid)) {
            string ls = sid.ToLowerInvariant();
            foreach (var kv in want) {
                string baseKey = kv.Key.EndsWith(":webview") ? kv.Key.Substring(0, kv.Key.Length - 8) : kv.Key;
                if (baseKey.Length > 0 && ls.Contains(baseKey)) { target = kv.Value; return true; }
            }
        }
        return false;
    }

    public static void RestoreAll(Dictionary<string, float> want) {
        var procs = BuildProcMap();
        var en = (IMMDeviceEnumerator)new MMDeviceEnumerator();
        IMMDeviceCollection col;
        if (en.EnumAudioEndpoints(0, 1, out col) != 0 || col == null) return;
        uint dc = 0; col.GetCount(out dc);
        var iid = new Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F");
        var g = Guid.Empty;
        string[] knownApps = new string[] {
            "spotify.exe", "spotifyxboxgamebarwebview.exe",
            "applemusic.exe", "amplibraryagent.exe", "itunes.exe",
            "soundcouch.exe", "soundcloud.exe",
            "chrome.exe", "msedge.exe", "brave.exe", "firefox.exe", "opera.exe", "vivaldi.exe"
        };
        for (uint di = 0; di < dc; di++) {
            IMMDevice dev;
            if (col.Item(di, out dev) != 0 || dev == null) continue;
            object obj;
            if (dev.Activate(ref iid, 23, IntPtr.Zero, out obj) != 0 || obj == null) continue;
            var mgr = (IAudioSessionManager2)obj;
            IAudioSessionEnumerator list;
            if (mgr.GetSessionEnumerator(out list) != 0 || list == null) continue;
            int n = 0; list.GetCount(out n);
            for (int i = 0; i < n; i++) {
                IAudioSessionControl ctl;
                if (list.GetSession(i, out ctl) != 0 || ctl == null) continue;
                var ctl2 = ctl as IAudioSessionControl2;
                var vol = ctl as ISimpleAudioVolume;
                if (ctl2 == null || vol == null) continue;
                uint pid = 0; ctl2.GetProcessId(out pid);
                string sid = ""; try { ctl2.GetSessionIdentifier(out sid); } catch {}
                string exe = ExeFromPid(pid);
                if (exe.Length == 0 && pid != 0 && procs.ContainsKey(pid)) exe = procs[pid].Value;
                float cur = 1.0f; bool mute = false;
                vol.GetMasterVolume(out cur); vol.GetMute(out mute);
                float target = 1.0f;
                bool matched = TryResolveTarget(pid, exe, sid, procs, want, out target);
                if (!matched && cur <= 0.02f) {
                    foreach (var ka in knownApps) {
                        if (exe == ka || (!string.IsNullOrEmpty(sid) && sid.ToLowerInvariant().Contains(ka))) {
                            matched = true; target = 1.0f; break;
                        }
                    }
                }
                if (matched && (cur <= 0.02f || cur < target - 0.005f || mute)) {
                    vol.SetMasterVolume(Math.Max(0.05f, Math.Min(1f, target)), ref g);
                    vol.SetMute(false, ref g);
                }
            }
        }
    }
}
"@
$w = New-Object 'System.Collections.Generic.Dictionary[string,float]'
if (Test-Path $StateFile) {
    foreach ($line in Get-Content $StateFile -ErrorAction SilentlyContinue) {
        $parts = $line.Split('=', 2)
        if ($parts.Length -eq 2) {
            $k = $parts[0].Trim().ToLowerInvariant()
            [float]$v = 1.0
            if ([float]::TryParse($parts[1].Trim(), [System.Globalization.NumberStyles]::Float, [System.Globalization.CultureInfo]::InvariantCulture, [ref]$v) -and $k.Length -gt 0) {
                $w[$k] = $v
            }
        }
    }
}
try {
    Add-Type -AssemblyName System.Runtime.WindowsRuntime -ErrorAction SilentlyContinue
    [void][Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager, Windows.Media.Control, ContentType = WindowsRuntime]
    $asTask = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' } | Select-Object -First 1)
    if ($asTask) {
        $mgrOp = [Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager]::RequestAsync()
        $mgrTask = $asTask.MakeGenericMethod([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager]).Invoke($null, @($mgrOp))
        $mgr = $mgrTask.GetAwaiter().GetResult()
        if ($mgr) {
            foreach ($s in $mgr.GetSessions()) {
                $id = ($s.SourceAppUserModelId + '').ToLowerInvariant()
                $hit = ($id -like '*applemusic*' -or $id -like '*spotify*' -or $id -like '*soundcloud*' -or $id -like '*soundcouch*')
                if (-not $hit) {
                    foreach ($bk in $w.Keys) {
                        $stem = $bk -replace '\.exe(:webview)?$', ''
                        if ($stem.Length -ge 3 -and $id -like "*$stem*") { $hit = $true; break }
                    }
                }
                if ($hit) {
                    try {
                        $pb = $s.GetPlaybackInfo()
                        if ($pb -and $pb.PlaybackStatus -eq [Windows.Media.Control.GlobalSystemMediaTransportControlsSessionPlaybackStatus]::Playing) {
                            $pOp = $s.TryPauseAsync()
                            $pTask = $asTask.MakeGenericMethod([bool]).Invoke($null, @($pOp))
                            [void]$pTask.GetAwaiter().GetResult()
                        }
                    } catch {}
                }
            }
        }
    }
} catch {}
Start-Sleep -Milliseconds 250
try {
    Add-Type -TypeDefinition $cs
    [IMediaVolWatch]::RestoreAll($w)
    Start-Sleep -Milliseconds 300
    [IMediaVolWatch]::RestoreAll($w)
    WLog "RESTORE_DONE keys=$($w.Count)"
} catch { WLog "RESTORE_ERR: $_" }
if (Test-Path $StateFile) {
    Remove-Item $StateFile -Force -ErrorAction SilentlyContinue
}
WLog "WATCH_EXIT pid=$PID"
)PS";
    HANDLE hf = CreateFileW(ps1.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf, kWatchScript, static_cast<DWORD>(sizeof(kWatchScript) - 1), &wr, nullptr);
        CloseHandle(hf);
    }
    const std::wstring state_file = watch_state_path();
    std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File \"" +
                       ps1 + L"\" -TargetPid " + std::to_wstring(gpid) + L" -StateFile \"" + state_file + L"\" -Detach";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    BOOL in_job = FALSE;
    IsProcessInJob(GetCurrentProcess(), nullptr, &in_job);
    // ALWAYS launch via -Detach (WmiPrvSE.exe / Win32_Process.Create): even when CREATE_BREAKAWAY_FROM_JOB
    // succeeds on an inner job, outer nested launcher jobs or process-tree killers can still kill direct children!
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (ok) {
        L("volwatch: started trampoline pid=%lu mode=wmi-detach (in_job=%d target_pid=%lu)", pi.dwProcessId, in_job ? 1 : 0, gpid);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        g_watch_spawned = true;
    } else {
        L("volwatch: failed to start mode=wmi-detach err=%lu (in_job=%d)", GetLastError(), in_job ? 1 : 0);
    }
}
} // namespace

void vol_watch_track(const std::wstring& exe_lower, float orig_vol)
{
    if (exe_lower.empty()) return;
    std::lock_guard<std::mutex> lk(g_watch_mu);
    auto it = g_watch_vols.find(exe_lower);
    if (it == g_watch_vols.end() || it->second >= 0.999f) {
        g_watch_vols[exe_lower] = std::clamp(orig_vol, 0.05f, 1.0f);
    }
    merge_write_watch_state_locked();
    ensure_vol_watchdog_locked();
}

void vol_watch_untrack(const std::wstring& exe_lower)
{
    std::lock_guard<std::mutex> lk(g_watch_mu);
    g_watch_vols.erase(exe_lower);
    merge_write_watch_state_locked(&exe_lower);
}

void spotify_restore_volumes()
{
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try { set_mixer_volume(all_tracked_mixer_names(), -1.0f); } catch (...) {}
    if (SUCCEEDED(hr)) CoUninitialize();
}

void spotify_stop(bool quick_detach)
{
    if (g_shm) { g_shm->active = 0; if (!quick_detach) Sleep(150); }   // the helper pauses Spotify and restores its volume
    g_quit = true;
    if (!quick_detach) {
        if (g_pump.joinable()) g_pump.join();
        if (g_thread.joinable()) g_thread.join();
        apple_uia_shutdown();
        spotify_restore_volumes();
        std::lock_guard<std::mutex> lk(g_watch_mu);
        g_watch_vols.clear();
        DeleteFileW(watch_state_path().c_str());
    } else {
        if (g_pump.joinable()) g_pump.detach();
        if (g_thread.joinable()) g_thread.detach();
    }
}

namespace {
void push_cmd(LONG c)
{
    const LONG w = g_shm->cmd_w;
    g_shm->cmds[w % 16] = c;
    InterlockedIncrement(&g_shm->cmd_w);
}
} // namespace

void spotify_set_active(int target) { if (g_shm) g_shm->active = target; else g_target = target; }
void spotify_set_playing(bool p) { if (g_shm) g_shm->want_play = p; else g_want_play = p; }
void spotify_resume_explicit() {
    if (g_shm) { g_shm->want_play = 1; push_cmd(kCmdResume); }
    else { g_want_play = true; queue(kCmdResume); }
}
void spotify_pause_explicit() {
    if (g_shm) { g_shm->want_play = 0; push_cmd(kCmdPause); }
    else { g_want_play = false; queue(kCmdPause); }
}
void spotify_next() {
    if (g_shm) {
        InterlockedExchange(&g_shm->seek_ms, 0);
        InterlockedExchange(&g_shm->seek_to_ms, -1);
        push_cmd(kCmdNext);
    } else {
        g_seek_ms = 0;
        g_seek_to_ms = -1;
        queue(kCmdNext);
    }
}
void spotify_prev() {
    if (g_shm) {
        InterlockedExchange(&g_shm->seek_ms, 0);
        InterlockedExchange(&g_shm->seek_to_ms, -1);
        push_cmd(kCmdPrev);
    } else {
        g_seek_ms = 0;
        g_seek_to_ms = -1;
        queue(kCmdPrev);
    }
}
void spotify_seek_by(int ms) { if (g_shm) InterlockedExchangeAdd(&g_shm->seek_ms, ms); else g_seek_ms += ms; }
void spotify_seek_to(int ms) { if (g_shm) InterlockedExchange(&g_shm->seek_to_ms, ms); else g_seek_to_ms = ms; }
void spotify_set_shuffle(bool on)
{
    if (g_shm) push_cmd(on ? kCmdShuffleOn : kCmdShuffleOff);
    else queue(on ? kCmdShuffleOn : kCmdShuffleOff);
}
void spotify_set_volume(float v) { if (g_shm) g_shm->volume = v; else g_volume = v; }

SpotifyState spotify_state()
{
    if (g_shm) {
        SpotifyState st;
        for (int tries = 0; tries < 4; ++tries) {
            const LONG a = g_shm->state_seq;
            if (a & 1) { Sleep(0); continue; }
            st.found = g_shm->found != 0;
            st.playing = g_shm->playing != 0;
            st.can_seek = g_shm->can_seek != 0;
            st.song_id = g_shm->song_id;
            st.target = g_shm->target;
            st.passive_target = g_shm->passive_target;
            st.passive_seq = g_shm->passive_seq;
            st.pos_s = g_shm->pos_s;
            st.len_s = g_shm->len_s;
            st.title.assign(g_shm->title, strnlen(g_shm->title, 255));
            st.artist.assign(g_shm->artist, strnlen(g_shm->artist, 255));
            if (g_shm->state_seq == a) break;
        }
        return st;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    return g_state;
}

} // namespace fm

// Entry point of the helper process: rundll32 "<plugin>.asi",SpotifyHelper <game pid>.
// It runs the same controller and mirrors everything through the shared memory; it ends with the game.
extern "C" __declspec(dllexport) void CALLBACK SpotifyHelperW(HWND, HINSTANCE, LPWSTR args, int)
{
    using namespace fm;
    const DWORD pid = wcstoul(args, nullptr, 10);
    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!game || !map_shared(pid, false)) return;
    g_in_helper = true;
    g_game_pid.store(pid);
    g_log = &helper_log;
    apple_uia_set_game_pid(pid);
    // Arguments: <game pid> <Spotify player> <launch 0|1> <Apple Music player> <launch 0|1> <SoundCloud player> <launch 0|1>
    wchar_t p1[16] = L"auto", p2[16] = L"auto", p3[16] = L"auto";
    int l1 = 1, l2 = 1, l3 = 1;
    swscanf(args, L"%*lu %15ls %d %15ls %d %15ls %d", p1, &l1, p2, &l2, p3, &l3);
    g_player[1] = narrow(p1);
    g_launch[1] = l1 != 0;
    g_player[2] = narrow(p2);
    g_launch[2] = l2 != 0;
    g_player[3] = narrow(p3);
    g_launch[3] = l3 != 0;
    g_quit = false;
    std::thread worker(run);
    LONG cmd_r = 0;
    while (WaitForSingleObject(game, 30) == WAIT_TIMEOUT) {
        g_shm->helper_ms = GetTickCount64();
        g_target = g_shm->active;
        g_want_play = g_shm->want_play != 0;
        g_volume = g_shm->volume;
        bool saw_skip_cmd = false;
        while (cmd_r < g_shm->cmd_w) {
            const LONG c = g_shm->cmds[cmd_r % 16];
            ++cmd_r;
            if (c == kCmdNext || c == kCmdPrev) saw_skip_cmd = true;
            queue(c);
        }
        if (saw_skip_cmd) {
            InterlockedExchange(&g_shm->seek_ms, 0);
            InterlockedExchange(&g_shm->seek_to_ms, -1);
            g_seek_ms = 0;
            g_seek_to_ms = -1;
        } else {
            if (const LONG ms = InterlockedExchange(&g_shm->seek_ms, 0)) g_seek_ms += ms;
            if (const LONG to_ms = InterlockedExchange(&g_shm->seek_to_ms, -1); to_ms >= 0) g_seek_to_ms = to_ms;
        }
        SpotifyState st;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            st = g_state;
        }
        InterlockedIncrement(&g_shm->state_seq);
        g_shm->found = st.found;
        g_shm->playing = st.playing;
        g_shm->can_seek = st.can_seek ? 1 : 0;
        g_shm->song_id = st.song_id;
        g_shm->target = st.target;
        g_shm->passive_target = st.passive_target;
        g_shm->passive_seq = st.passive_seq;
        g_shm->pos_s = st.pos_s;
        g_shm->len_s = st.len_s;
        strncpy(g_shm->title, st.title.c_str(), 255);
        g_shm->title[255] = 0;
        strncpy(g_shm->artist, st.artist.c_str(), 255);
        g_shm->artist[255] = 0;
        InterlockedIncrement(&g_shm->state_seq);
    }
    // Game exited: install a 4-second hard exit guard so rundll32 can never hang,
    // pause the active player, and run two mixer-volume restore passes before exiting.
    std::thread([] { Sleep(4000); ExitProcess(0); }).detach();
    g_target = 0;   // pause the player and give it its volume back on the way out
    Sleep(350);
    g_quit = true;
    worker.join();
    spotify_restore_volumes();
    Sleep(200);
    spotify_restore_volumes();
    apple_uia_shutdown();
    CloseHandle(game);
}

namespace fm {

bool spotify_thumbnail(std::string& key_out, std::vector<uint8_t>& out, unsigned* seq_out) {
    if (seq_out) *seq_out = g_thumb_seq.load();
    std::lock_guard<std::mutex> tlk(g_thumb_mu);
    if (g_thumb_bytes.empty()) return false;
    key_out = g_thumb_key;
    out = g_thumb_bytes;
    return true;
}

} // namespace fm
