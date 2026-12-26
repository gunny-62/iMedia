#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "spotify_capture.hpp"
#include "spotify.hpp"

#include "game_audio.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <audioclientactivationparams.h>
#include <tlhelp32.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "mmdevapi.lib")

namespace fm {
namespace {

using Microsoft::WRL::ComPtr;

LogFn g_log = nullptr;
constexpr double kTargetRms = 0.23;   // matched to the game native radio track loudness (~-12.7 dBFS) with clean bass crest headroom
std::atomic<bool> g_run{false}, g_on{false}, g_ok{false}, g_failed{false};
std::atomic<float> g_gain{1.0f};
std::atomic<int> g_cap_target{1};
std::atomic<float> g_boost{1.0f};   // your extra loudness on top of the automatic level (1 = none)
std::atomic<unsigned> g_audio_song_id{0};
std::atomic<ULONGLONG> g_song_first_audio_ms{0};
std::atomic<uint64_t> g_song_written_frames{0};
std::atomic<ULONGLONG> g_skip_armed_ms{0};
std::atomic<uint32_t> g_skip_window_ms{2400u};
std::atomic<uint64_t> g_skip_post_frames{0};
std::atomic<bool> g_skip_saw_silence{false};
std::thread g_thread;
std::mutex g_saved_mu;
std::unordered_map<std::wstring, float> g_saved_vols;

std::wstring lower_w(const wchar_t* s)
{
    std::wstring r;
    if (!s) return r;
    for (; *s; ++s) r.push_back(static_cast<wchar_t>(std::towlower(*s)));
    return r;
}

bool match_cap_exe(const wchar_t* exe, int tgt)
{
    const bool is_apple   = (!_wcsicmp(exe, L"AMPLibraryAgent.exe") || !_wcsicmp(exe, L"AppleMusic.exe") || !_wcsicmp(exe, L"iTunes.exe"));
    const bool is_spot    = (!_wcsicmp(exe, L"Spotify.exe") || !_wcsicmp(exe, L"SpotifyXboxGamebarWebView.exe"));
    const bool is_sc      = (!_wcsicmp(exe, L"soundcouch.exe") || !_wcsicmp(exe, L"SoundCloud.exe"));
    const bool is_browser = (!_wcsicmp(exe, L"chrome.exe") || !_wcsicmp(exe, L"msedge.exe") ||
                             !_wcsicmp(exe, L"brave.exe") || !_wcsicmp(exe, L"firefox.exe") ||
                             !_wcsicmp(exe, L"opera.exe") || !_wcsicmp(exe, L"vivaldi.exe"));
    if (tgt == 0) return is_apple || is_spot || is_sc || is_browser;
    if (tgt == 3) return is_sc;
    return (tgt == 2) ? is_apple : is_spot;
}

// WebView2 media apps (SoundCloud soundcouch.exe, Spotify Gamebar) render WASAPI audio in a child msedgewebview2.exe
// utility process: resolve parent ancestry up to 4 hops so its direct Windows Volume Mixer session is clamped & restored too!
bool match_cap_pid_or_exe(DWORD pid, const wchar_t* exe, int tgt, std::wstring* out_key = nullptr)
{
    if (match_cap_exe(exe, tgt)) {
        if (out_key) *out_key = lower_w(exe);
        return true;
    }
    // Only SoundCloud Store App (tgt == 3) and Spotify Gamebar (tgt == 1) / restore-all (tgt == 0) can use WebView2;
    // NEVER walk CreateToolhelp32Snapshot on the real-time audio capture thread for Apple Music (tgt == 2)!
    if (tgt == 2 || !pid || _wcsicmp(exe, L"msedgewebview2.exe") != 0) return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    struct PNode { DWORD parent; wchar_t name[64]; };
    std::unordered_map<DWORD, PNode> procs;
    PROCESSENTRY32W pe{sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        PNode pn{pe.th32ParentProcessID, {}};
        wcsncpy_s(pn.name, pe.szExeFile, _TRUNCATE);
        procs[pe.th32ProcessID] = pn;
    }
    CloseHandle(snap);
    DWORD cur = pid;
    for (int hop = 0; hop < 5 && cur != 0; ++hop) {
        auto it = procs.find(cur);
        if (it == procs.end()) break;
        if (hop > 0 && match_cap_exe(it->second.name, tgt)) {
            if (out_key) *out_key = lower_w(it->second.name) + L":webview";
            return true;
        }
        if (it->second.parent == cur) break;
        cur = it->second.parent;
    }
    return false;
}

struct Activation
    : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, Microsoft::WRL::FtmBase,
                                   IActivateAudioInterfaceCompletionHandler> {
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT hr = E_FAIL;
    ComPtr<IAudioClient> client;
    ~Activation() { CloseHandle(done); }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* op) override
    {
        ComPtr<IUnknown> unk;
        HRESULT ahr = E_FAIL;
        hr = op->GetActivateResult(&ahr, &unk);
        if (SUCCEEDED(hr)) hr = ahr;
        if (SUCCEEDED(hr)) hr = unk.As(&client);
        SetEvent(done);
        return S_OK;
    }
};

// Main process for the selected external audio source (AMPLibraryAgent.exe renders Apple Music WASAPI on Win11).
DWORD spotify_root()
{
    struct P { DWORD pid, parent; };
    std::vector<P> sp, fallback;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{sizeof pe};
    const int tgt = g_cap_target.load();
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (tgt == 3) {
            if (!_wcsicmp(pe.szExeFile, L"soundcouch.exe") || !_wcsicmp(pe.szExeFile, L"SoundCloud.exe"))
                sp.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
        } else if (tgt == 2) {
            if (!_wcsicmp(pe.szExeFile, L"AMPLibraryAgent.exe"))
                sp.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
            else if (!_wcsicmp(pe.szExeFile, L"AppleMusic.exe") || !_wcsicmp(pe.szExeFile, L"iTunes.exe"))
                fallback.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
        } else {
            if (!_wcsicmp(pe.szExeFile, L"Spotify.exe"))
                sp.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
        }
    }
    CloseHandle(snap);
    auto pick_root = [](const std::vector<P>& v) -> DWORD {
        for (const P& p : v) {
            bool child = false;
            for (const P& q : v) child |= q.pid == p.parent;
            if (!child) return p.pid;
        }
        return v.empty() ? 0 : v[0].pid;
    };
    if (tgt == 2 && fallback.empty()) {
        // AppleMusic.exe / iTunes.exe is not running: NEVER hold WASAPI loopback onto background AMPLibraryAgent.exe,
        // otherwise closing and relaunching Apple Music can deadlock AMPLibraryAgent's audio engine!
        return 0;
    }
    if (DWORD p = pick_root(sp)) return p;
    return pick_root(fallback);
}

// Spotify/Apple Music mixer volume across active render endpoints.
// When cap_pid != 0 and reading (set < 0), prefers the exact captured PID's session volume so an unrelated
// secondary UI session (e.g. AppleMusic.exe vs AMPLibraryAgent.exe) can NEVER skew 1/eff_vol gain!
float spotify_mixer_volume(float set = -1.f, int tgt_override = -1, DWORD cap_pid = 0)
{
    float best = -1.f;
    float best_pid = -1.f;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return best;
    ComPtr<IMMDeviceCollection> devs;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs)) || !devs) return best;
    UINT dc = 0;
    devs->GetCount(&dc);
    const int tgt = (tgt_override >= 0) ? tgt_override : g_cap_target.load();
    for (UINT di = 0; di < dc; ++di) {
        ComPtr<IMMDevice> dev;
        if (FAILED(devs->Item(di, &dev)) || !dev) continue;
        ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &mgr)) || !mgr) continue;
        ComPtr<IAudioSessionEnumerator> list;
        if (FAILED(mgr->GetSessionEnumerator(&list)) || !list) continue;
        int n = 0;
        list->GetCount(&n);
        for (int i = 0; i < n; ++i) {
            ComPtr<IAudioSessionControl> c;
            ComPtr<IAudioSessionControl2> c2;
            if (FAILED(list->GetSession(i, &c)) || !c || FAILED(c.As(&c2)) || !c2) continue;
            DWORD pid = 0;
            c2->GetProcessId(&pid);
            wchar_t path[MAX_PATH] = {};
            if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                DWORD len = MAX_PATH;
                QueryFullProcessImageNameW(h, 0, path, &len);
                CloseHandle(h);
            }
            const wchar_t* name = wcsrchr(path, L'\\');
            if (!name) continue;
            const wchar_t* exe = name + 1;
            std::wstring key;
            if (!match_cap_pid_or_exe(pid, exe, tgt, &key)) continue;
            ComPtr<ISimpleAudioVolume> vol;
            if (FAILED(c.As(&vol)) || !vol) continue;
            float v = 0.f;
            BOOL mute = FALSE;
            vol->GetMasterVolume(&v);
            vol->GetMute(&mute);
            if (set >= 0.f) {
                if (set < 0.99f) {
                    float saved = 1.0f;
                    {
                        std::lock_guard<std::mutex> lk(g_saved_mu);
                        auto it = g_saved_vols.find(key);
                        if (it == g_saved_vols.end()) {
                            if (v > 0.02f && !mute) {
                                g_saved_vols[key] = v;
                                saved = v;
                            }
                        } else {
                            saved = it->second;
                        }
                    }
                    vol_watch_track(key, saved);
                }
                vol->SetMasterVolume(set, nullptr);
                v = set;
            }
            const float eff = mute ? 0.f : v;
            best = std::max(best, eff);
            if (cap_pid != 0 && pid == cap_pid) {
                best_pid = std::max(best_pid, eff);
            }
        }
    }
    return (best_pid >= 0.f) ? best_pid : best;
}

void restore_target_volumes(int tgt)
{
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
    ComPtr<IMMDeviceCollection> devs;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs)) || !devs) return;
    UINT dc = 0;
    devs->GetCount(&dc);
    std::vector<std::wstring> restored_keys;
    for (UINT di = 0; di < dc; ++di) {
        ComPtr<IMMDevice> dev;
        if (FAILED(devs->Item(di, &dev)) || !dev) continue;
        ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &mgr)) || !mgr) continue;
        ComPtr<IAudioSessionEnumerator> list;
        if (FAILED(mgr->GetSessionEnumerator(&list)) || !list) continue;
        int n = 0;
        list->GetCount(&n);
        for (int i = 0; i < n; ++i) {
            ComPtr<IAudioSessionControl> c;
            ComPtr<IAudioSessionControl2> c2;
            if (FAILED(list->GetSession(i, &c)) || !c || FAILED(c.As(&c2)) || !c2) continue;
            DWORD pid = 0;
            c2->GetProcessId(&pid);
            wchar_t path[MAX_PATH] = {};
            if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                DWORD len = MAX_PATH;
                QueryFullProcessImageNameW(h, 0, path, &len);
                CloseHandle(h);
            }
            const wchar_t* name = wcsrchr(path, L'\\');
            if (!name) continue;
            const wchar_t* exe = name + 1;
            std::wstring key;
            if (!match_cap_pid_or_exe(pid, exe, tgt, &key)) continue;
            ComPtr<ISimpleAudioVolume> vol;
            if (FAILED(c.As(&vol)) || !vol) continue;
            float v = 0.f;
            vol->GetMasterVolume(&v);
            float want = -1.f;
            {
                std::lock_guard<std::mutex> lk(g_saved_mu);
                auto it = g_saved_vols.find(key);
                if (it != g_saved_vols.end()) want = it->second;
                else if (v >= 0.f && v <= 0.02f) want = 1.0f;
            }
            if (want >= 0.f && (v <= 0.02f || v < want - 0.005f)) {
                vol->SetMasterVolume(std::clamp(want, 0.0f, 1.0f), nullptr);
                vol->SetMute(FALSE, nullptr);
                restored_keys.push_back(key);
            }
        }
    }
    if (!restored_keys.empty()) {
        std::lock_guard<std::mutex> lk(g_saved_mu);
        for (const auto& k : restored_keys) {
            g_saved_vols.erase(k);
            vol_watch_untrack(k);
        }
    }
}

ComPtr<IAudioClient> open_capture(DWORD pid, HANDLE pkt_ev, bool* out_use_ev, HRESULT* why)
{
    if (out_use_ev) *out_use_ev = false;
    auto activate_once = [&](DWORD extra_flags) -> ComPtr<IAudioClient> {
        AUDIOCLIENT_ACTIVATION_PARAMS ap{};
        ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        ap.ProcessLoopbackParams.TargetProcessId = pid;
        ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        PROPVARIANT pv{};
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof ap;
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
        auto h = Microsoft::WRL::Make<Activation>();
        ComPtr<IActivateAudioInterfaceAsyncOperation> op;
        *why = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, h.Get(), &op);
        if (FAILED(*why)) return nullptr;
        if (WaitForSingleObject(h->done, 5000) != WAIT_OBJECT_0) { *why = HRESULT_FROM_WIN32(WAIT_TIMEOUT); return nullptr; }
        if (FAILED(h->hr) || !h->client) { *why = h->hr; return nullptr; }
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = 2;
        wf.nSamplesPerSec = 48000;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = 48000 * 8;
        constexpr DWORD kSrcHighQuality = 0x08000000u; // AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
        *why = h->client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | kSrcHighQuality | extra_flags,
                                     10000000, 0, &wf, nullptr);
        if (FAILED(*why)) {
            *why = h->client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                         AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | extra_flags,
                                         10000000, 0, &wf, nullptr);
        }
        if (FAILED(*why)) return nullptr;
        return h->client;
    };
    if (pkt_ev) {
        if (auto c = activate_once(AUDCLNT_STREAMFLAGS_EVENTCALLBACK)) {
            if (SUCCEEDED(c->SetEventHandle(pkt_ev))) {
                if (out_use_ev) *out_use_ev = true;
                return c;
            }
        }
    }
    return activate_once(0);
}

// The game's main window (visible, not one of the plugin's overlay windows).
BOOL CALLBACK find_window(HWND w, LPARAM out)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    if (!wcscmp(cls, L"iMediaCR_Overlay")) return TRUE;
    RECT r{};
    GetClientRect(w, &r);
    if (r.right - r.left < 320) return TRUE;
    *reinterpret_cast<HWND*>(out) = w;
    return FALSE;
}

void run()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    timeBeginPeriod(1);
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> cap;
    HANDLE pkt_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool use_pkt_ev = false;
    DWORD pid = 0;
    ULONGLONG retry_at = 0, vol_at = 0, last_audio_pkt_ms = 0, last_nonzero_pkt_ms = 0;
    ULONGLONG clamp_settle_until = 0, track_fast_until = 0;
    unsigned last_song_id = 0;
    float vol = -1.f;
    bool told_fail = false, told_ok = false;
    std::vector<float> fbuf;
    uint32_t declick_rem = 0;
    double lvl_ms = -1.0;   // legacy unused
    double agc = 1.0;       // current smoothed upward-only quiet-track makeup (1.0 = exact unity pass-through)
    double quiet_target = 1.0;
    double song_rms_sq_sum = 0.0;
    double song_peak_max = 0.0;
    uint64_t song_active_frames = 0;
    bool song_makeup_locked = false;
    auto reset_quiet_detector = [&] {
        quiet_target = 1.0;
        song_rms_sq_sum = 0.0;
        song_peak_max = 0.0;
        song_active_frames = 0;
        song_makeup_locked = false;
    };
    // Left turned down by a game that crashed while recording Spotify or Apple Music: give volume back.
    restore_target_volumes(0);
    auto close = [&] {
        if (client) client->Stop();
        cap.Reset();
        client.Reset();
        pid = 0;
        use_pkt_ev = false;
    };
    HWND game = nullptr;
    int last_cap_target = 0;
    bool was_on = false;
    ULONGLONG window_at = 0;
    bool closing = false;
    while (g_run.load()) {
        // The game is closing (its window is gone): give external players their saved volume back now.
        if (GetTickCount64() >= window_at) {
            window_at = GetTickCount64() + 250;
            if (!game) EnumWindows(find_window, reinterpret_cast<LPARAM>(&game));
            else if (!IsWindow(game) && !closing) {
                closing = true;
                g_on = false;
                if (client) close();
                restore_target_volumes(0);
                if (g_log) g_log("spotify: the game is closing; external app volumes restored");
            }
        }
        if (closing) { if (client) close(); Sleep(50); continue; }
        const int want_t = g_cap_target.load();
        const bool now_on = g_on.load();
        if (!now_on || want_t != last_cap_target) {
            if (client) close();
            if (was_on && !now_on) {
                restore_target_volumes(0);
            } else if (want_t != last_cap_target && last_cap_target != 0) {
                restore_target_volumes(last_cap_target);
            }
            if (want_t != last_cap_target) { told_ok = false; told_fail = false; vol_at = 0; vol = -1.f; lvl_ms = -1.0; agc = 1.0; reset_quiet_detector(); declick_rem = 32; last_song_id = 0; last_nonzero_pkt_ms = 0; }
            last_cap_target = want_t;
            was_on = now_on;
        }
        if (!now_on) {
            Sleep(50);
            continue;
        }
        const ULONGLONG now = GetTickCount64();
        if (!client) {
            if (now < retry_at) { Sleep(50); continue; }
            retry_at = now + 2000;
            pid = spotify_root();
            if (!pid) { Sleep(50); continue; }
            HRESULT why = S_OK;
            client = open_capture(pid, pkt_ev, &use_pkt_ev, &why);
            if (client && SUCCEEDED(client->GetService(IID_PPV_ARGS(&cap))) && SUCCEEDED(client->Start())) {
                g_ok = true;
                g_failed = false;
                last_audio_pkt_ms = GetTickCount64();
                last_nonzero_pkt_ms = 0;
                if (!told_ok && g_log) {
                    const char* app_nm = (want_t == 3) ? "SoundCloud" : (want_t == 2) ? "Apple Music" : "Spotify";
                    g_log("spotcap: %s's sound goes through the game (recorded from the app)", app_nm);
                    told_ok = true;
                }
            } else {
                if (!g_ok.load()) g_failed = true;
                if (!told_fail && g_log) {
                    const char* app_nm = (want_t == 3) ? "SoundCloud" : (want_t == 2) ? "Apple Music" : "Spotify";
                    g_log("spotcap: can't record %s's sound (%08lx); it plays directly instead", app_nm, (unsigned long)why);
                    told_fail = true;
                }
                close();
                continue;
            }
        }
        // Spotify's actual mixer volume: the recording is turned back up by it. Only while it really is
        // turned down (never a loud burst while the volume changes).
        // Once clamped (0 < vol <= 0.02) and packets are flowing, poll Toolhelp32 + WASAPI session enumerator
        // every 2.5s instead of 50ms so COM/process snapshots never stall the real-time loopback reader!
        if (now >= vol_at) {
            // CRITICAL: Windows Process Loopback on AppleMusic.exe (before AMPLibraryAgent.exe spawns) or paused streams
            // emits flags==0 packets filled with 0.0f. Gate `clamped_and_flowing` on `last_nonzero_pkt_ms` so spotcap
            // immediately switches capture PID from silent AppleMusic.exe -> AMPLibraryAgent.exe without needing a source switch!
            const bool clamped_and_flowing =
                (vol > 0.f && vol <= kSpotifyQuietVolume * 1.25f && last_nonzero_pkt_ms != 0 && now >= last_nonzero_pkt_ms && (now - last_nonzero_pkt_ms) < 900ULL);
            // When clamped and streaming cleanly, poll COM audio sessions every 3.5s (skipping CreateToolhelp32Snapshot!)
            // while the peak burst guard catches any unexpected mixer drift immediately in <10ms.
            vol_at = now + (clamped_and_flowing ? 3500ULL : 350ULL);
            // Skip expensive CreateToolhelp32Snapshot kernel walk while non-zero PCM packets actively arrive from `pid`!
            if (!clamped_and_flowing) {
                const DWORD cur_pid = spotify_root();
                if (cur_pid == 0 && want_t == 2) {
                    if (client) {
                        if (g_log) g_log("spotcap: Apple Music closed; releasing AMPLibraryAgent capture and restoring volume");
                        close();
                        restore_target_volumes(2);
                        told_ok = false;
                        vol = -1.f;
                    }
                    retry_at = now + 1000;
                    continue;
                }
                if (cur_pid && cur_pid != pid) {
                    if (g_log) g_log("spotcap: target=%d switching capture pid %lu -> %lu", want_t, pid, cur_pid);
                    told_ok = false;
                    close();
                    retry_at = 0;
                    continue;
                }
            }
            vol = spotify_mixer_volume(-1.f, -1, pid);
            // Keep mixer volume tightly locked to kSpotifyQuietVolume so any slight session drift
            // (0.00005 vs 0.0001..0.025) never changes 1/eff_vol gain by +/-6 dB on 6-second polls!
            if (vol > kSpotifyQuietVolume * 1.25f || (vol > 0.f && vol < kSpotifyQuietVolume * 0.75f)) {
                if (vol > 0.025f && g_log) g_log("spotcap: clamping target=%d mixer vol %.3f -> %.5f", g_cap_target.load(), vol, kSpotifyQuietVolume);
                const bool big_drop = (vol > 0.025f);
                spotify_mixer_volume(kSpotifyQuietVolume);
                vol = kSpotifyQuietVolume;
                if (big_drop) {
                    clamp_settle_until = now + 180ULL;
                    declick_rem = 32;
                }
                lvl_ms = -1.0;
                agc = 1.0;
                reset_quiet_detector();
                track_fast_until = now + 2600ULL;
            }
        }
        {
            const SpotifyState sp_now = spotify_state();
            if (sp_now.found && sp_now.song_id != 0 && sp_now.song_id != last_song_id) {
                const bool had_prev_song = (last_song_id != 0);
                last_song_id = sp_now.song_id;
                const ULONGLONG now_sid = GetTickCount64();
                const ULONGLONG sk_ms = g_skip_armed_ms.exchange(0ULL, std::memory_order_acq_rel);
                uint64_t init_frames = 0ULL;
                if (had_prev_song && sp_now.playing) {
                    if (sk_ms != 0 && now_sid >= sk_ms && (now_sid - sk_ms) < 2800ULL) {
                        // Explicit Next/Prev: inherit exact non-zero frames captured since skip completed!
                        init_frames = g_skip_post_frames.load(std::memory_order_acquire);
                    } else {
                        // Natural auto-advance / desktop song pick: start cleanly at 0 (no artificial forward jump)
                        init_frames = 0ULL;
                    }
                }
                g_song_written_frames.store(init_frames, std::memory_order_release);
                g_song_first_audio_ms.store((sp_now.playing && (!had_prev_song || init_frames > 0)) ? now_sid : 0ULL, std::memory_order_release);
                g_audio_song_id.store(sp_now.song_id, std::memory_order_release);
                lvl_ms = -1.0;
                reset_quiet_detector();
                track_fast_until = now_sid + 2500ULL;
            }
        }
        if (use_pkt_ev && pkt_ev) {
            WaitForSingleObject(pkt_ev, 5);
        } else {
            Sleep(2);
        }
        UINT32 pkt = 0;
        HRESULT phr = S_OK;
        while (SUCCEEDED(phr = cap->GetNextPacketSize(&pkt)) && pkt) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            HRESULT hr = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) { close(); break; }
            const bool is_silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            const ULONGLONG pkt_now = GetTickCount64();
            bool has_nonzero_pcm = false;
            if (!is_silent && frames > 0 && data) {
                const float* f0 = reinterpret_cast<const float*>(data);
                const size_t n0 = static_cast<size_t>(frames) * 2;
                for (size_t i = 0; i < n0; i += 4) {
                    if (std::fabs(f0[i]) > 1e-7f || std::fabs(f0[i + 1]) > 1e-7f) {
                        has_nonzero_pcm = true;
                        break;
                    }
                }
            }
            const ULONGLONG sk_cur = g_skip_armed_ms.load(std::memory_order_acquire);
            const ULONGLONG sk_win = static_cast<ULONGLONG>(g_skip_window_ms.load(std::memory_order_acquire));
            const bool sk_active = (sk_cur != 0 && pkt_now >= sk_cur && (pkt_now - sk_cur) < sk_win);
            if (sk_active) {
                if (is_silent || !has_nonzero_pcm) {
                    if (!g_skip_saw_silence.exchange(true, std::memory_order_acq_rel)) {
                        // Same-song restart or seek rebuffer: wipe any pre-gap tail frames (<0.85s) right at the silence boundary,
                        // but NEVER wipe >0.85s of already-playing audio if a musical beat drop hits after a gapless seek!
                        if (g_song_written_frames.load(std::memory_order_acquire) < (48000ULL * 85ULL / 100ULL)) {
                            g_song_written_frames.store(0ULL, std::memory_order_release);
                        }
                    }
                    g_skip_post_frames.store(0ULL, std::memory_order_release);
                } else if (frames > 0) {
                    g_skip_post_frames.fetch_add(frames, std::memory_order_acq_rel);
                }
            }
            if (!is_silent && frames > 0) {
                if (has_nonzero_pcm) {
                    if (last_song_id != 0 &&
                        g_audio_song_id.load(std::memory_order_relaxed) == last_song_id &&
                        g_song_first_audio_ms.load(std::memory_order_relaxed) == 0ULL) {
                        g_song_first_audio_ms.store(pkt_now, std::memory_order_release);
                    }
                    if (last_nonzero_pkt_ms == 0 || (pkt_now > last_nonzero_pkt_ms && (pkt_now - last_nonzero_pkt_ms) > 1200ULL)) {
                        lvl_ms = -1.0;
                        declick_rem = 32;
                        track_fast_until = pkt_now + 2500ULL;
                    }
                    last_nonzero_pkt_ms = pkt_now;
                }
                last_audio_pkt_ms = pkt_now;
                if (data && vol <= 0.f) {
                    vol = spotify_mixer_volume(-1.f, -1, pid);
                    if (vol <= 0.f || vol > kSpotifyQuietVolume * 1.25f || vol < kSpotifyQuietVolume * 0.75f) {
                        spotify_mixer_volume(kSpotifyQuietVolume);
                        vol = kSpotifyQuietVolume;
                    }
                    vol_at = last_audio_pkt_ms + 250;
                }
                if (data && vol > kSpotifyQuietVolume * 1.25f) {
                    const bool big_drop = (vol > 0.025f);
                    spotify_mixer_volume(kSpotifyQuietVolume);
                    vol = kSpotifyQuietVolume;
                    vol_at = last_audio_pkt_ms + 2500;
                    if (big_drop) {
                        clamp_settle_until = pkt_now + 180ULL;
                        declick_rem = 32;
                    }
                    lvl_ms = -1.0;
                    agc = 1.0;
                    reset_quiet_detector();
                    track_fast_until = pkt_now + 2600ULL;
                }
            }
            if (is_silent || !has_nonzero_pcm) {
                // Windows Process Loopback delivers 0.0f buffers with flags==0 (!is_silent) while paused or idle,
                // AND occasionally emits a 10 ms AUDCLNT_BUFFERFLAGS_SILENT quantum during active scheduler handoffs!
                // NEVER splice a hard 0.0f digital zero packet into an active waveform (<380 ms since audio), which
                // creates an instant rectangular-wave click / buffering static pop!
                const SpotifyState sp_sil = spotify_state();
                const bool ext_playing = sp_sil.found && sp_sil.playing;
                const ULONGLONG since_nz = (last_nonzero_pkt_ms != 0 && pkt_now >= last_nonzero_pkt_ms)
                    ? (pkt_now - last_nonzero_pkt_ms)
                    : 999999ULL;
                const uint64_t written_now = g_song_written_frames.load(std::memory_order_acquire);
                const uint32_t ring_ms_now = game_audio_ring_avail_ms();
                const bool in_skip_rebuffer = sk_active && written_now < (48000ULL * 85ULL / 100ULL);
                // Absorb brief (<120 ms) WASAPI scheduler silent quanta ONLY when g_ring has plenty of cushion (>=220 ms);
                // during real musical rests/intros/pauses while playing, keep pushing silence whenever cushion < 260 ms
                // so g_ring NEVER drains to 0 and triggers a 220 ms partial-packet underrun stutter!
                const bool scheduler_glitch = ext_playing && since_nz < 120ULL && ring_ms_now >= 220u;
                // Keep the 48 kHz song clock advancing smoothly across brief WASAPI silent quanta and real musical rests/beat drops
                // (up to 3.5s) once playback has started, so songs with pauses or drops never fall behind their lyrics!
                const bool count_active_rest = ext_playing && !in_skip_rebuffer && written_now > 0ULL && since_nz < 3500ULL;
                const bool absorb_silent_jitter =
                    !ext_playing ||
                    scheduler_glitch ||
                    last_nonzero_pkt_ms == 0 ||
                    since_nz >= 12000ULL ||
                    (ring_ms_now >= 260u);
                if (!scheduler_glitch) declick_rem = 32;
                cap->ReleaseBuffer(frames);
                if (count_active_rest && frames) {
                    g_song_written_frames.fetch_add(frames, std::memory_order_acq_rel);
                }
                if (!absorb_silent_jitter && frames) {
                    fbuf.assign((size_t)frames * 2, 0.0f);
                    game_feed_push_float(fbuf.data(), frames, 48000, g_gain.load());
                }
                continue;
            }
            fbuf.assign((size_t)frames * 2, 0.0f);
            bool push_pkt = false;
            if (data && vol > 0.f && vol <= 0.025f && frames && pkt_now >= clamp_settle_until) {
                const float eff_vol = std::max(vol, 0.00002f);
                const float inv_vol = 1.0f / eff_vol;
                const float* f = reinterpret_cast<const float*>(data);
                float max_norm = 0.0f;
                const size_t nsamp = (size_t)frames * 2;
                for (size_t i = 0; i < nsamp; ++i) {
                    const float sv = std::isfinite(f[i]) ? std::fabs(f[i]) : 0.0f;
                    const float nv = sv * inv_vol;
                    if (nv > max_norm) max_norm = nv;
                }
                // Normal digital audio never exceeds ~1.15 full-scale; any packet >1.38x means the Windows mixer
                // session volume drifted/jumped above `vol` (+3 dB or more). Catch & re-clamp in <10ms so it NEVER
                // blasts loud and overdriven waiting for the periodic session poll!
                if (max_norm > 1.38f) {
                    const float live_vol = spotify_mixer_volume(-1.f, -1, pid);
                    if (live_vol > kSpotifyQuietVolume * 1.15f || live_vol <= 0.f) {
                        if (g_log) g_log("spotcap: peak guard peak=%.2f cached_vol=%.5f live_vol=%.5f -> re-clamping",
                                         max_norm, vol, live_vol);
                        spotify_mixer_volume(kSpotifyQuietVolume);
                        vol = kSpotifyQuietVolume;
                        vol_at = pkt_now + 350ULL;
                        clamp_settle_until = pkt_now + 100ULL;
                        lvl_ms = -1.0;
                        agc = 1.0;
                        reset_quiet_detector();
                        declick_rem = 32;
                    } else {
                        // Mixer volume really is kSpotifyQuietVolume (brief inter-sample overshoot): soft-scale safely
                        const float safe_scale = (1.0f / max_norm) * g_boost.load() * inv_vol;
                        for (UINT32 fi = 0; fi < frames; ++fi) {
                            float env = 1.0f;
                            if (declick_rem > 0) {
                                env = float(33u - declick_rem) / 32.0f;
                                --declick_rem;
                            }
                            const float k = safe_scale * env;
                            fbuf[fi * 2]     = std::clamp((std::isfinite(f[fi * 2])     ? f[fi * 2]     : 0.0f) * k, -1.0f, 1.0f);
                            fbuf[fi * 2 + 1] = std::clamp((std::isfinite(f[fi * 2 + 1]) ? f[fi * 2 + 1] : 0.0f) * k, -1.0f, 1.0f);
                        }
                        push_pkt = true;
                    }
                } else {
                    // Normal / loud tracks run at exact 1.0x unity pass-through (zero creeping, zero attenuation!).
                    // Only if the first ~1.8s of active music proves this is a genuinely quiet / Dolby Atmos master
                    // (RMS < 0.115 AND peak < 0.48) do we lock in a single upward-only makeup boost (<= +6.6 dB),
                    // with a safety-only backoff toward 1.0x if a quiet intro later drops into a loud chorus.
                    double pkt_sq = 0.0;
                    for (size_t i = 0; i < nsamp; ++i) {
                        const float nv = (std::isfinite(f[i]) ? f[i] : 0.0f) * inv_vol;
                        pkt_sq += static_cast<double>(nv) * static_cast<double>(nv);
                    }
                    const double pkt_rms = std::sqrt(pkt_sq / static_cast<double>(std::max<size_t>(1, nsamp)));
                    if (!song_makeup_locked) {
                        if (pkt_rms > 0.015) {
                            song_rms_sq_sum += pkt_sq;
                            if (static_cast<double>(max_norm) > song_peak_max) song_peak_max = static_cast<double>(max_norm);
                            song_active_frames += frames;
                            if (song_active_frames >= 86400ULL) { // 1.8 s of real audible audio at 48 kHz
                                song_makeup_locked = true;
                                const double meas_rms = std::sqrt(song_rms_sq_sum / static_cast<double>(song_active_frames * 2ULL));
                                if (meas_rms > 0.008 && meas_rms < 0.125 && song_peak_max > 0.02 && song_peak_max < 0.50) {
                                    constexpr double kQuietTargetRms = 0.175;
                                    const double want_g = kQuietTargetRms / meas_rms;
                                    const double peak_cap = 0.85 / song_peak_max;
                                    quiet_target = std::clamp(std::min(want_g, peak_cap), 1.0, 2.35);
                                    if (quiet_target > 1.08 && g_log) {
                                        g_log("spotcap: quiet track detected (rms=%.3f peak=%.2f) -> makeup +%.1f dB",
                                              meas_rms, song_peak_max, 20.0 * std::log10(quiet_target));
                                    } else {
                                        quiet_target = 1.0;
                                    }
                                } else {
                                    quiet_target = 1.0;
                                }
                            }
                        }
                    } else if (quiet_target > 1.005 && static_cast<double>(max_norm) * quiet_target > 1.05 && max_norm > 0.05f) {
                        // Safety-only backoff toward 1.0x if a quiet intro drops into a huge beat (never below 1.0x, never creeps back up!)
                        const double safe_t = std::max(1.0, 0.96 / static_cast<double>(max_norm));
                        if (safe_t < quiet_target) quiet_target = safe_t;
                    }
                    const double pkt_s = static_cast<double>(frames) / 48000.0;
                    const double tau_s = (quiet_target < agc) ? 0.045 : 0.35;
                    const double alpha = 1.0 - std::exp(-pkt_s / tau_s);
                    agc += (quiet_target - agc) * alpha;
                    if (std::fabs(agc - quiet_target) < 0.002) agc = quiet_target;

                    const float base_k = g_boost.load() * inv_vol * static_cast<float>(agc);
                    for (UINT32 fi = 0; fi < frames; ++fi) {
                        float env = 1.0f;
                        if (declick_rem > 0) {
                            env = float(33u - declick_rem) / 32.0f;
                            --declick_rem;
                        }
                        const float k = base_k * env;
                        float xl = (std::isfinite(f[fi * 2])     ? f[fi * 2]     : 0.0f) * k;
                        float xr = (std::isfinite(f[fi * 2 + 1]) ? f[fi * 2 + 1] : 0.0f) * k;
                        fbuf[fi * 2]     = std::clamp(xl, -1.5f, 1.5f);
                        fbuf[fi * 2 + 1] = std::clamp(xr, -1.5f, 1.5f);
                    }
                    push_pkt = true;
                }
            }
            cap->ReleaseBuffer(frames);
            if (frames && push_pkt) {
                const SpotifyState sp_act = spotify_state();
                if (!sp_act.found || sp_act.playing) {
                    g_song_written_frames.fetch_add(frames, std::memory_order_acq_rel);
                }
                game_feed_push_float(fbuf.data(), frames, 48000, g_gain.load());
            }
        }
        if (client && FAILED(phr)) {
            if (g_log) g_log("spotcap: capture stream invalidated (%08lx), reopening", (unsigned long)phr);
            close();
            retry_at = GetTickCount64() + 250;
            continue;
        }
        if (client && pkt == 0) {
            // Re-open loopback cleanly if active audio stalls without non-silent packets (e.g., new render stream) or process exited.
            const auto st_now = spotify_state();
            if (st_now.found && st_now.playing && st_now.target == want_t &&
                last_audio_pkt_ms != 0 && GetTickCount64() - last_audio_pkt_ms > 2200) {
                last_audio_pkt_ms = 0;
                close();
                retry_at = GetTickCount64() + 150;
                continue;
            }
            DWORD code = 0;
            if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                GetExitCodeProcess(h, &code);
                CloseHandle(h);
                if (code != STILL_ACTIVE) close();
            } else {
                close();
            }
        }
    }
    close();
    if (pkt_ev) CloseHandle(pkt_ev);
    timeEndPeriod(1);
    CoUninitialize();
}

} // namespace

void spotcap_start(LogFn log)
{
    if (g_run.exchange(true)) return;
    g_log = log;
    g_thread = std::thread(run);
}

void spotcap_restore_volumes()
{
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    restore_target_volumes(0);
    if (SUCCEEDED(hr)) CoUninitialize();
}

void spotcap_stop(bool quick_detach)
{
    g_on = false;
    const bool was = g_run.exchange(false);
    if (was && !quick_detach && g_thread.joinable()) g_thread.join();
    else if (g_thread.joinable()) g_thread.detach();
    if (!quick_detach) spotcap_restore_volumes();
}

void spotcap_set_target(int target) { g_cap_target = target; }

void spotcap_set(bool on, float gain)
{
    g_on = on;
    g_gain = gain;
}

bool spotcap_ok() { return g_ok.load(); }
void spotcap_set_boost_db(float db) { g_boost = std::pow(10.0f, std::clamp(db, -12.0f, 18.0f) / 20.0f); }
bool spotcap_failed() { return g_failed.load(); }
unsigned long long spotcap_song_first_audio_ms(unsigned song_id)
{
    if (song_id == 0 || g_audio_song_id.load(std::memory_order_acquire) != song_id) return 0ULL;
    return g_song_first_audio_ms.load(std::memory_order_acquire);
}

void spotcap_notify_skip()
{
    g_skip_window_ms.store(2400u, std::memory_order_release);
    g_skip_saw_silence.store(false, std::memory_order_release);
    g_skip_post_frames.store(0ULL, std::memory_order_release);
    g_skip_armed_ms.store(GetTickCount64(), std::memory_order_release);
}

void spotcap_notify_seek()
{
    g_skip_window_ms.store(950u, std::memory_order_release);
    g_skip_saw_silence.store(false, std::memory_order_release);
    g_skip_post_frames.store(0ULL, std::memory_order_release);
    g_skip_armed_ms.store(GetTickCount64(), std::memory_order_release);
}

void spotcap_reset_song_elapsed()
{
    g_skip_armed_ms.store(0ULL, std::memory_order_release);
    g_skip_post_frames.store(0ULL, std::memory_order_release);
    g_song_written_frames.store(0ULL, std::memory_order_release);
}

bool spotcap_get_song_elapsed_s(unsigned song_id, double& out_elapsed_s)
{
    if (song_id == 0 || g_audio_song_id.load(std::memory_order_acquire) != song_id) return false;
    out_elapsed_s = static_cast<double>(g_song_written_frames.load(std::memory_order_acquire)) / 48000.0;
    return true;
}

} // namespace fm
