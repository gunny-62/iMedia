// apple_uia.cpp  --  the Apple Music app through UI Automation (see apple_uia.hpp).
// Element names follow the app's own layout: TransportBar > LCD > myScrollViewer (x2),
// LCDScrubber, CurrentTime, Duration; TransportControl_PlayPauseStop. The Mini Player window
// has the same fields under InputSiteWindowClass (Scrubber instead of LCDScrubber).
#include "apple_uia.hpp"
#include "spotify_capture.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include <oleauto.h>
#include <UIAutomation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fm {
namespace {

LogFn g_log = nullptr;
std::atomic<DWORD> g_target_game_pid{0};
#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

IUIAutomation* g_uia = nullptr;
IUIAutomationElement* g_panel = nullptr;   // TransportBar (main window) or the Mini Player panel
HWND g_seek_hwnd = nullptr;
IUIAutomationRangeValuePattern* g_seek_rv = nullptr;
double g_seek_mn = 0.0, g_seek_mx = 0.0;
std::set<DWORD> g_seek_pids;
bool g_mini = false;
bool g_listed = false;                      // the buttons were written to the log once
ULONGLONG g_next_find = 0;
std::wstring g_last_raw;
ULONGLONG g_unlock_at = 0;                  // when to lift the focus lock (0 = not locked)
bool g_said_lock = false;                    // last song line pair, for the scrubber log

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

bool ensure_uia()
{
    if (g_uia) return true;
    const HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation),
                                        reinterpret_cast<void**>(&g_uia));
    if (FAILED(hr)) {
        static bool said = false;
        if (!said) { said = true; L("apple: UI Automation unavailable (0x%08X)", (unsigned)hr); }
        g_uia = nullptr;
        return false;
    }
    return true;
}

std::mutex g_pid_mu;
std::set<DWORD> g_cached_apple_pids;
ULONGLONG g_apple_pids_at = 0;
std::set<DWORD> g_cached_sc_pids;
ULONGLONG g_sc_pids_at = 0;
std::set<DWORD> g_cached_sp_pids;
ULONGLONG g_sp_pids_at = 0;

std::set<DWORD> apple_pids()
{
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_pid_mu);
        if (g_apple_pids_at && (now - g_apple_pids_at) < 900ULL) return g_cached_apple_pids;
    }
    std::set<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof pe};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            if (_wcsicmp(pe.szExeFile, L"AppleMusic.exe") == 0) pids.insert(pe.th32ProcessID);
        }
        CloseHandle(snap);
    }
    std::lock_guard<std::mutex> lk(g_pid_mu);
    g_cached_apple_pids = pids;
    g_apple_pids_at = now;
    return pids;
}

std::set<DWORD> soundcloud_pids()
{
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_pid_mu);
        if (g_sc_pids_at && (now - g_sc_pids_at) < 900ULL) return g_cached_sc_pids;
    }
    std::set<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof pe};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            if (_wcsicmp(pe.szExeFile, L"soundcouch.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"SoundCloud.exe") == 0) {
                pids.insert(pe.th32ProcessID);
            }
        }
        CloseHandle(snap);
    }
    std::lock_guard<std::mutex> lk(g_pid_mu);
    g_cached_sc_pids = pids;
    g_sc_pids_at = now;
    return pids;
}

std::set<DWORD> spotify_pids()
{
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_pid_mu);
        if (g_sp_pids_at && (now - g_sp_pids_at) < 900ULL) return g_cached_sp_pids;
    }
    std::set<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof pe};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            if (_wcsicmp(pe.szExeFile, L"Spotify.exe") == 0) {
                pids.insert(pe.th32ProcessID);
            }
        }
        CloseHandle(snap);
    }
    std::lock_guard<std::mutex> lk(g_pid_mu);
    g_cached_sp_pids = pids;
    g_sp_pids_at = now;
    return pids;
}

std::wstring bstr_take(BSTR b)
{
    std::wstring s = b ? std::wstring(b, SysStringLen(b)) : std::wstring();
    if (b) SysFreeString(b);
    return s;
}

std::wstring name_of(IUIAutomationElement* e)
{
    BSTR b = nullptr;
    if (!e || FAILED(e->get_CurrentName(&b))) return {};
    return bstr_take(b);
}

std::wstring id_of(IUIAutomationElement* e)
{
    BSTR b = nullptr;
    if (!e || FAILED(e->get_CurrentAutomationId(&b))) return {};
    return bstr_take(b);
}

IUIAutomationCondition* prop_cond(PROPERTYID prop, const wchar_t* value)
{
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(value);
    IUIAutomationCondition* c = nullptr;
    g_uia->CreatePropertyCondition(prop, v, &c);
    VariantClear(&v);
    return c;
}

IUIAutomationElement* find(IUIAutomationElement* root, TreeScope scope, PROPERTYID prop, const wchar_t* value)
{
    if (!root) return nullptr;
    IUIAutomationCondition* c = prop_cond(prop, value);
    if (!c) return nullptr;
    IUIAutomationElement* e = nullptr;
    root->FindFirst(scope, c, &e);
    c->Release();
    return e;
}

std::vector<IUIAutomationElement*> find_all(IUIAutomationElement* root, TreeScope scope, PROPERTYID prop, const wchar_t* value)
{
    std::vector<IUIAutomationElement*> out;
    if (!root) return out;
    IUIAutomationCondition* c = prop_cond(prop, value);
    if (!c) return out;
    IUIAutomationElementArray* arr = nullptr;
    if (SUCCEEDED(root->FindAll(scope, c, &arr)) && arr) {
        int n = 0;
        arr->get_Length(&n);
        for (int i = 0; i < n; ++i) {
            IUIAutomationElement* e = nullptr;
            if (SUCCEEDED(arr->GetElement(i, &e)) && e) out.push_back(e);
        }
        arr->Release();
    }
    c->Release();
    return out;
}

// Apple Music adds invisible direction marks to its text.
std::wstring clean(std::wstring s)
{
    s.erase(std::remove_if(s.begin(), s.end(), [](wchar_t c) {
                return (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E);
            }),
            s.end());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    return s;
}

// The Mini Player repeats the scrolling text to fake an endless scroll: halve it back.
std::wstring dedupe(const std::wstring& s)
{
    if (s.size() < 3) return s;
    const std::wstring a = s.substr(0, (s.size() + 1) / 2 - 1), b = s.substr((s.size() + 1) / 2);
    return a == b ? dedupe(a) : s;
}

// "-1:30", "3:05", or "1:02:05" -> seconds; -1 if it isn't a strict clock string.
int parse_time_ex(std::wstring t, bool* out_minus = nullptr)
{
    t = clean(t);
    bool neg = false;
    if (!t.empty() && (t[0] == L'-' || t[0] == 0x2212)) {
        neg = true;
        t.erase(t.begin());
    }
    if (out_minus) *out_minus = neg;
    if (t.empty() || !iswdigit(t[0])) return -1;
    int a = 0, b = 0, c = 0;
    wchar_t extra = 0;
    if (swscanf(t.c_str(), L"%d:%d:%d%lc", &a, &b, &c, &extra) == 3) {
        if (a < 0 || b < 0 || b >= 60 || c < 0 || c >= 60) return -1;
        return a * 3600 + b * 60 + c;
    }
    extra = 0;
    if (swscanf(t.c_str(), L"%d:%d%lc", &a, &b, &extra) == 2) {
        if (a < 0 || a > 240 || b < 0 || b >= 60) return -1;
        return a * 60 + b;
    }
    return -1;
}

int parse_time(std::wstring t)
{
    return parse_time_ex(std::move(t), nullptr);
}

struct WinSearch { std::set<DWORD> pids; std::vector<HWND> wins; };
BOOL CALLBACK enum_win(HWND h, LPARAM lp)
{
    // CRITICAL: Skip hidden internal COM/IME/WinRT helper HWNDs! Probing hidden HWNDs with
    // ElementFromHandle triggers 20+ second cross-process UIA timeouts (0x80040201).
    if (!IsWindowVisible(h) && !IsIconic(h)) return TRUE;
    wchar_t cls[128] = {};
    if (GetClassNameW(h, cls, 127) <= 0) return TRUE;
    if (_wcsicmp(cls, L"IME") == 0 || _wcsicmp(cls, L"MSCTFIME UI") == 0) return TRUE;

    auto* ws = reinterpret_cast<WinSearch*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    wchar_t title[256] = {};
    GetWindowTextW(h, title, 255);
    const std::wstring t = title;
    const bool is_mini = (t.find(L"Mini Player") != std::wstring::npos || t.find(L"MiniPlayer") != std::wstring::npos);
    const bool is_am_title = (t.find(L"Apple Music") != std::wstring::npos);
    if (is_mini) {
        ws->wins.insert(ws->wins.begin(), h);
    } else if (ws->pids.count(pid) || is_am_title) {
        ws->wins.push_back(h);
    }
    return TRUE;
}

int g_diag = 0;   // detailed search log, the first few tries only

std::string describe(HWND h)
{
    wchar_t title[128] = {}, cls[128] = {};
    GetWindowTextW(h, title, 127);
    GetClassNameW(h, cls, 127);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    char buf[400];
    snprintf(buf, sizeof buf, "'%s' class %s pid %lu%s%s", narrow(title).c_str(), narrow(cls).c_str(), pid,
             IsWindowVisible(h) ? "" : " hidden", IsIconic(h) ? " minimized" : "");
    return buf;
}

// Writes up to 60 named elements under a window (only while searching, the first few tries).
void dump_ids(IUIAutomationElement* w)
{
    IUIAutomationCondition* c = nullptr;
    g_uia->CreateTrueCondition(&c);
    if (!c) return;
    IUIAutomationElementArray* arr = nullptr;
    std::string line;
    int shown = 0, total = 0;
    if (SUCCEEDED(w->FindAll(TreeScope_Descendants, c, &arr)) && arr) {
        arr->get_Length(&total);
        for (int i = 0; i < total && shown < 60; ++i) {
            IUIAutomationElement* e = nullptr;
            if (FAILED(arr->GetElement(i, &e)) || !e) continue;
            const std::string id = narrow(id_of(e));
            if (!id.empty()) {
                ++shown;
                std::string nm = narrow(name_of(e));
                if (nm.size() > 30) nm.resize(30);
                const std::string item = id + (nm.empty() ? "" : "='" + nm + "'");
                if (line.size() + item.size() > 160) { L("apple:     ids: %s", line.c_str()); line.clear(); }
                line += (line.empty() ? "" : ", ") + item;
            }
            e->Release();
        }
        arr->Release();
    }
    c->Release();
    if (!line.empty()) L("apple:     ids: %s", line.c_str());
    L("apple:     (%d elements under this window)", total);
}

// Looks for the player bar under one window: Mini Player panel or TransportBar.
bool try_window(IUIAutomationElement* w, IUIAutomationElement*& bar)
{
    std::wstring n = name_of(w);
    n.erase(std::remove(n.begin(), n.end(), L' '), n.end());
    if (n == L"MiniPlayer") {
        if (IUIAutomationElement* p = find(w, TreeScope_Descendants, UIA_ClassNamePropertyId, L"InputSiteWindowClass")) {
            release(bar);
            g_panel = p;
            g_mini = true;
            return true;
        }
    }
    if (!bar) bar = find(w, TreeScope_Descendants, UIA_AutomationIdPropertyId, L"TransportBar");
    return false;
}

// The app's player bar: the Mini Player first (it always shows the times), else TransportBar.
bool find_panel()
{
    release(g_panel);
    WinSearch ws;
    ws.pids = apple_pids();
    if (ws.pids.empty()) return false;
    const bool diag = g_diag < 3;
    ++g_diag;
    EnumWindows(enum_win, reinterpret_cast<LPARAM>(&ws));
    if (diag) {
        std::string p;
        for (DWORD id : ws.pids) p += std::to_string(id) + " ";
        L("apple: search: AppleMusic.exe pid %s, %zu candidate window(s)", p.c_str(), ws.wins.size());
    }
    IUIAutomationElement* bar = nullptr;
    for (HWND h : ws.wins) {
        IUIAutomationElement* w = nullptr;
        const HRESULT hr = g_uia->ElementFromHandle(h, &w);
        if (FAILED(hr) || !w) {
            if (diag) L("apple:   %s: no UI Automation element (0x%08X)", describe(h).c_str(), (unsigned)hr);
            continue;
        }
        const bool mini = try_window(w, bar);
        if (diag) L("apple:   %s: automation name '%s'%s", describe(h).c_str(), narrow(name_of(w)).c_str(),
                    mini ? " -> Mini Player" : bar ? " -> player bar found" : "");
        if (diag && g_diag == 1 && !mini && !bar && IsWindowVisible(h)) dump_ids(w);
        w->Release();
        if (mini) return true;
        if (bar) break; // Found TransportBar on main Apple Music window (Mini Player windows were sorted first): stop immediately!
    }
    // Same as the Apple Music status apps: the desktop's children that belong to the app.
    if (!bar) {
        IUIAutomationElement* desk = nullptr;
        if (SUCCEEDED(g_uia->GetRootElement(&desk)) && desk) {
            for (DWORD pid : ws.pids) {
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_I4;
                v.lVal = (LONG)pid;
                IUIAutomationCondition* c = nullptr;
                g_uia->CreatePropertyCondition(UIA_ProcessIdPropertyId, v, &c);
                if (!c) continue;
                IUIAutomationElementArray* arr = nullptr;
                if (SUCCEEDED(desk->FindAll(TreeScope_Children, c, &arr)) && arr) {
                    int n = 0;
                    arr->get_Length(&n);
                    if (diag) L("apple:   desktop has %d element(s) of pid %lu", n, pid);
                    for (int i = 0; i < n && !g_panel && !bar; ++i) {
                        IUIAutomationElement* w = nullptr;
                        if (FAILED(arr->GetElement(i, &w)) || !w) continue;
                        const bool mini = try_window(w, bar);
                        if (diag) L("apple:   desktop element '%s'%s", narrow(name_of(w)).c_str(),
                                    mini ? " -> Mini Player" : bar ? " -> player bar found" : "");
                        w->Release();
                    }
                    arr->Release();
                }
                c->Release();
                if (g_panel || bar) break;
            }
            desk->Release();
        }
        if (g_panel) { release(bar); return true; }
    }
    if (!bar) {
        if (diag) L("apple: search: no player bar in any Apple Music window");
        return false;
    }
    g_panel = bar;
    g_mini = false;
    return true;
}

// Writes the player bar's buttons to the log once (helps when Apple changes the app).
void list_buttons()
{
    if (g_listed || !g_panel) return;
    g_listed = true;
    IUIAutomationCondition* c = nullptr;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = UIA_ButtonControlTypeId;
    g_uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &c);
    if (!c) return;
    IUIAutomationElementArray* arr = nullptr;
    std::string line;
    if (SUCCEEDED(g_panel->FindAll(TreeScope_Descendants, c, &arr)) && arr) {
        int n = 0;
        arr->get_Length(&n);
        for (int i = 0; i < n; ++i) {
            IUIAutomationElement* e = nullptr;
            if (FAILED(arr->GetElement(i, &e)) || !e) continue;
            const std::string item = narrow(id_of(e)) + "='" + narrow(name_of(e)) + "'";
            if (line.size() + item.size() > 150) { L("apple: buttons: %s", line.c_str()); line.clear(); }
            line += (line.empty() ? "" : ", ") + item;
            e->Release();
        }
        arr->Release();
    }
    c->Release();
    if (!line.empty()) L("apple: buttons: %s", line.c_str());
}

IUIAutomationElement* button(std::initializer_list<const wchar_t*> ids)
{
    for (const wchar_t* id : ids)
        if (IUIAutomationElement* e = find(g_panel, TreeScope_Descendants, UIA_AutomationIdPropertyId, id)) return e;
    return nullptr;
}

bool invoke(IUIAutomationElement* e)
{
    if (!e) return false;
    IUIAutomationInvokePattern* ip = nullptr;
    bool ok = false;
    if (SUCCEEDED(e->GetCurrentPatternAs(UIA_InvokePatternId, __uuidof(IUIAutomationInvokePattern), reinterpret_cast<void**>(&ip))) && ip) {
        ok = SUCCEEDED(ip->Invoke());
        ip->Release();
    }
    e->Release();
    return ok;
}

IUIAutomationRangeValuePattern* scrubber()
{
    IUIAutomationElement* s = nullptr;
    if (g_mini) {
        s = find(g_panel, TreeScope_Children, UIA_AutomationIdPropertyId, L"Scrubber");
    } else if (IUIAutomationElement* lcd = find(g_panel, TreeScope_Children, UIA_AutomationIdPropertyId, L"LCD")) {
        s = find(lcd, TreeScope_Children, UIA_AutomationIdPropertyId, L"LCDScrubber");
        lcd->Release();
    }
    if (!s) return nullptr;
    IUIAutomationRangeValuePattern* rv = nullptr;
    s->GetCurrentPatternAs(UIA_RangeValuePatternId, __uuidof(IUIAutomationRangeValuePattern), reinterpret_cast<void**>(&rv));
    s->Release();
    return rv;
}

// ---- keeping game window strictly in front while Apple Music's slider is moved (NEVER hide, cloak, alpha-zero, or flicker other monitors!) ----
ULONGLONG g_guard_until = 0;
HWND g_game = nullptr;
bool g_game_was_topmost = false;
bool g_guard_used_topmost = false;
std::vector<std::pair<HWND, bool>> g_shield_wins;
std::vector<std::pair<HWND, HWND>> g_saved_apple_zorder; // {apple_hwnd, prev_hwnd_above_it} for non-overlapping monitor-2 windows
std::set<DWORD> g_guard_pids;

using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
DwmSetWindowAttributeFn dwm_set_attr_fn()
{
    static DwmSetWindowAttributeFn fn = []() -> DwmSetWindowAttributeFn {
        HMODULE mod = LoadLibraryW(L"dwmapi.dll");
        return mod ? reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(mod, "DwmSetWindowAttribute")) : nullptr;
    }();
    return fn;
}

BOOL CALLBACK uncloak_apple_cb(HWND h, LPARAM)
{
    wchar_t cls[128] = {}, ttl[256] = {};
    if (GetClassNameW(h, cls, 127) <= 0) return TRUE;
    GetWindowTextW(h, ttl, 255);
    if (_wcsicmp(cls, L"WinUIDesktopWin32WindowClass") == 0 && wcsstr(ttl, L"Apple Music") != nullptr) {
        if (auto fn = dwm_set_attr_fn()) {
            BOOL v = FALSE;
            fn(h, 13u /*DWMWA_CLOAK*/, &v, sizeof(v));
        }
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if ((ex & WS_EX_LAYERED) != 0) {
            SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
            SetWindowLongPtrW(h, GWL_EXSTYLE, ex & ~(WS_EX_LAYERED | WS_EX_NOACTIVATE));
        }
        if (!IsWindowVisible(h)) {
            ShowWindow(h, SW_SHOWNOACTIVATE);
        }
    }
    return TRUE;
}

void restore_any_layered_apple_windows()
{
    EnumWindows(uncloak_apple_cb, 0);
}

struct OurGameWins {
    DWORD our_pid = 0;
    HWND main_game = nullptr;
    std::vector<HWND> overlays;
};

BOOL CALLBACK find_our_game_wins_cb(HWND h, LPARAM lp)
{
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    auto* gw = reinterpret_cast<OurGameWins*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != gw->our_pid) return TRUE;
    RECT rc{};
    if (!GetWindowRect(h, &rc) || (rc.right - rc.left) < 640 || (rc.bottom - rc.top) < 480) return TRUE;
    wchar_t cls[128] = {};
    GetClassNameW(h, cls, 127);
    if (_wcsicmp(cls, L"sgaWindowClass") == 0) {
        gw->main_game = h;
    } else {
        gw->overlays.push_back(h);
    }
    return TRUE;
}

// Checks whether any visible, non-minimized Apple Music window actually overlaps the game window's rectangle.
// When Apple Music is on a secondary monitor (zero overlap), we must NEVER toggle the game window's TOPMOST
// flag or shove Apple Music to HWND_BOTTOM, which causes Apple Music and other apps on the other monitor to flicker!
bool inspect_apple_windows_overlap(const std::set<DWORD>& pids, HWND game_h,
                                   std::vector<std::pair<HWND, HWND>>* out_zorder)
{
    if (out_zorder) out_zorder->clear();
    if (pids.empty() || !game_h || !IsWindow(game_h)) return false;
    RECT game_rc{};
    if (!GetWindowRect(game_h, &game_rc)) return false;
    struct Ctx {
        const std::set<DWORD>* pids;
        HWND game_h;
        RECT game_rc;
        bool overlaps;
        std::vector<std::pair<HWND, HWND>>* zorder;
    } ctx{&pids, game_h, game_rc, false, out_zorder};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (!c->pids->count(pid)) return TRUE;
        RECT rc{};
        if (!GetWindowRect(h, &rc) || (rc.right - rc.left) < 40 || (rc.bottom - rc.top) < 40) return TRUE;
        RECT ix{};
        if (IntersectRect(&ix, &rc, &c->game_rc) && (ix.right - ix.left) > 4 && (ix.bottom - ix.top) > 4) {
            c->overlaps = true;
        }
        if (c->zorder) {
            // Find the nearest visible non-topmost, non-game, non-Apple window immediately above `h` in Z-order
            HWND prev = GetWindow(h, GW_HWNDPREV);
            while (prev) {
                DWORD ppid = 0;
                GetWindowThreadProcessId(prev, &ppid);
                const bool is_top = (GetWindowLongPtrW(prev, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
                if (prev != c->game_h && !is_top && !c->pids->count(ppid) && IsWindowVisible(prev) && !IsIconic(prev)) {
                    RECT prc{};
                    if (GetWindowRect(prev, &prc) && (prc.right - prc.left) >= 40 && (prc.bottom - prc.top) >= 40) {
                        RECT pix{};
                        if (IntersectRect(&pix, &rc, &prc)) break;
                    }
                }
                prev = GetWindow(prev, GW_HWNDPREV);
            }
            c->zorder->push_back({h, prev});
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.overlaps;
}

void keep_overlapping_apple_behind_game(const std::set<DWORD>& pids, HWND game_h)
{
    if (pids.empty() || !game_h || !IsWindow(game_h)) return;
    RECT game_rc{};
    if (!GetWindowRect(game_h, &game_rc)) return;
    struct PushCtx { const std::set<DWORD>* pids; HWND game_h; RECT game_rc; };
    PushCtx ctx{&pids, game_h, game_rc};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
        const auto* c = reinterpret_cast<const PushCtx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (!c->pids->count(pid)) return TRUE;
        RECT rc{};
        if (!GetWindowRect(h, &rc)) return TRUE;
        RECT ix{};
        if (!IntersectRect(&ix, &rc, &c->game_rc)) return TRUE;
        // Place strictly behind the game window (NOT HWND_BOTTOM!) so other windows are never disturbed
        SetWindowPos(h, c->game_h, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
}

void restore_monitor2_apple_zorder_if_raised()
{
    for (const auto& zp : g_saved_apple_zorder) {
        HWND app_h = zp.first;
        HWND prev_h = zp.second;
        if (!prev_h || !IsWindow(app_h) || !IsWindow(prev_h) || !IsWindowVisible(app_h) || IsIconic(app_h)) continue;
        // Only act if WinUI3 actually popped `app_h` ABOVE `prev_h` (avoid unnecessary SetWindowPos redraws!)
        bool still_behind = false;
        for (HWND cur = GetWindow(app_h, GW_HWNDPREV); cur; cur = GetWindow(cur, GW_HWNDPREV)) {
            if (cur == prev_h) { still_behind = true; break; }
        }
        if (!still_behind) {
            SetWindowPos(app_h, prev_h, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
        }
    }
}

void guard_begin(const std::set<DWORD>& pids, HWND fg_hint)
{
    const DWORD our_pid = g_target_game_pid.load(std::memory_order_relaxed)
                              ? g_target_game_pid.load(std::memory_order_relaxed)
                              : GetCurrentProcessId();
    // Only shield when the user isn't intentionally working inside another desktop app (allow either our game OR an
    // Apple Music window that grabbed foreground during a consecutive rapid scrub tick!).
    if (fg_hint) {
        DWORD fg_pid = 0;
        GetWindowThreadProcessId(fg_hint, &fg_pid);
        if (fg_pid != 0 && fg_pid != our_pid && !pids.count(fg_pid) && g_guard_until == 0) {
            return;
        }
    }

    const bool fresh_guard = (g_guard_until == 0 || !g_game || !IsWindow(g_game));
    if (fresh_guard) {
        OurGameWins gw{};
        gw.our_pid = our_pid;
        EnumWindows(find_our_game_wins_cb, reinterpret_cast<LPARAM>(&gw));
        HWND main_h = gw.main_game;
        if (!main_h && !gw.overlays.empty()) main_h = gw.overlays.front();
        if (!main_h) return;

        g_game = main_h;
        g_game_was_topmost = ((GetWindowLongPtrW(main_h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
        g_shield_wins.clear();
        g_shield_wins.push_back({main_h, g_game_was_topmost});
        for (HWND ov : gw.overlays) {
            if (ov != main_h) {
                const bool ov_top = ((GetWindowLongPtrW(ov, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
                g_shield_wins.push_back({ov, ov_top});
            }
        }
        g_guard_used_topmost = inspect_apple_windows_overlap(pids, main_h, &g_saved_apple_zorder);
    }

    // Only promote the game window to HWND_TOPMOST and nudge overlapping Apple Music windows behind the game when
    // Apple Music is actually on the SAME monitor overlapping the game! When Apple Music sits on a second monitor,
    // skipping TOPMOST/HWND_BOTTOM completely eliminates DWM & Z-order flicker on the other monitor!
    if (g_guard_used_topmost) {
        for (const auto& sw : g_shield_wins) {
            if (IsWindow(sw.first)) {
                SetWindowPos(sw.first, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            }
        }
        keep_overlapping_apple_behind_game(pids, g_game);
    }

    g_guard_until = GetTickCount64() + 380ULL;
    g_guard_pids = pids;
    if (!g_unlock_at) {
        const BOOL locked = LockSetForegroundWindow(LSFW_LOCK);
        if (!g_said_lock) {
            g_said_lock = true;
            L("apple: focus lock during scrubbing: %s", locked ? "on" : "topmost-shield");
        }
        if (locked) g_unlock_at = g_guard_until;
    } else {
        g_unlock_at = g_guard_until;
    }
}

void guard_enforce()
{
    if (!g_game || !IsWindow(g_game)) return;
    if (g_guard_used_topmost) {
        keep_overlapping_apple_behind_game(g_guard_pids, g_game);
    } else {
        restore_monitor2_apple_zorder_if_raised();
    }
    const HWND fg = GetForegroundWindow();
    if (!fg || fg == g_game) return;
    DWORD fg_pid = 0;
    const DWORD fg_tid = GetWindowThreadProcessId(fg, &fg_pid);
    if (g_guard_pids.count(fg_pid)) {
        const DWORD cur_tid = GetCurrentThreadId();
        bool attached = false;
        if (fg_tid != 0 && fg_tid != cur_tid) {
            attached = (AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE);
        }
        SetForegroundWindow(g_game);
        if (attached) {
            AttachThreadInput(cur_tid, fg_tid, FALSE);
        }
    }
}

void guard_end()
{
    guard_enforce();
    if (g_guard_used_topmost) {
        for (auto it = g_shield_wins.rbegin(); it != g_shield_wins.rend(); ++it) {
            if (!it->second && IsWindow(it->first)) {
                SetWindowPos(it->first, HWND_NOTOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            }
        }
        keep_overlapping_apple_behind_game(g_guard_pids, g_game);
    }
    g_shield_wins.clear();
    g_saved_apple_zorder.clear();
    g_guard_pids.clear();
    g_game = nullptr;
    g_game_was_topmost = false;
    g_guard_used_topmost = false;
    g_guard_until = 0;
}

// ---- SoundCloud Store App (ApplicationFrameWindow -> Windows.UI.Core.CoreWindow) UIA reader ----
HWND g_sc_hwnd = nullptr;
IUIAutomationElement* g_sc_win = nullptr;
ULONGLONG g_sc_next_find = 0;
std::wstring g_sc_last_raw;

struct ScWinSearch {
    std::set<DWORD> pids;
    std::vector<HWND> wins;
};

BOOL CALLBACK enum_sc_win(HWND h, LPARAM lp)
{
    if (!IsWindowVisible(h) && !IsIconic(h)) return TRUE;
    wchar_t cls[128] = {};
    if (GetClassNameW(h, cls, 127) <= 0) return TRUE;
    if (_wcsicmp(cls, L"IME") == 0 || _wcsicmp(cls, L"MSCTFIME UI") == 0) return TRUE;

    auto* ws = reinterpret_cast<ScWinSearch*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    wchar_t title[256] = {};
    GetWindowTextW(h, title, 255);
    const std::wstring t = title;
    const bool has_sc_title = (t.find(L"SoundCloud") != std::wstring::npos);
    if (_wcsicmp(cls, L"ApplicationFrameWindow") == 0 && has_sc_title) {
        ws->wins.insert(ws->wins.begin(), h);
    } else if (has_sc_title || ws->pids.count(pid)) {
        ws->wins.push_back(h);
    }
    return TRUE;
}

bool find_sc_window()
{
    release(g_sc_win);
    g_sc_hwnd = nullptr;
    ScWinSearch ws;
    ws.pids = soundcloud_pids();
    if (ws.pids.empty()) return false;
    EnumWindows(enum_sc_win, reinterpret_cast<LPARAM>(&ws));
    for (HWND h : ws.wins) {
        IUIAutomationElement* w = nullptr;
        if (FAILED(g_uia->ElementFromHandle(h, &w)) || !w) continue;
        // Prefer the UWP CoreWindow child (~25 elements total, <1ms scan)
        if (IUIAutomationElement* core = find(w, TreeScope_Children, UIA_ClassNamePropertyId, L"Windows.UI.Core.CoreWindow")) {
            w->Release();
            g_sc_win = core;
            g_sc_hwnd = h;
            return true;
        }
        g_sc_win = w;
        g_sc_hwnd = h;
        return true;
    }
    return false;
}

bool soundcloud_uia_poll_internal(SoundCloudUiaState& st)
{
    st = SoundCloudUiaState{};
    if (soundcloud_pids().empty()) {
        if (g_sc_win) { release(g_sc_win); g_sc_hwnd = nullptr; }
        return false;
    }
    if (!ensure_uia()) return false;
    if (g_sc_win && (!g_sc_hwnd || !IsWindow(g_sc_hwnd))) {
        release(g_sc_win);
        g_sc_hwnd = nullptr;
    }
    if (!g_sc_win) {
        const ULONGLONG now = GetTickCount64();
        if (now < g_sc_next_find) return false;
        g_sc_next_find = now + 1000;
        if (!find_sc_window()) return false;
    }

    IUIAutomationCondition* c_true = nullptr;
    g_uia->CreateTrueCondition(&c_true);
    if (!c_true) return false;
    IUIAutomationElementArray* arr = nullptr;
    const HRESULT hr = g_sc_win->FindAll(TreeScope_Descendants, c_true, &arr);
    c_true->Release();
    if (FAILED(hr) || !arr) {
        release(g_sc_win);
        g_sc_hwnd = nullptr;
        return false;
    }

    int n = 0;
    arr->get_Length(&n);
    if (n <= 0) {
        arr->Release();
        return false;
    }
    st.window = true;

    struct ScClockItem {
        int sec = 0;
        bool had_minus = false;
        RECT rc{};
        bool has_rc = false;
    };
    std::vector<ScClockItem> clocks;
    std::vector<std::wstring> candidate_texts;
    bool saw_artist_peer = false;

    for (int i = 0; i < n; ++i) {
        IUIAutomationElement* e = nullptr;
        if (FAILED(arr->GetElement(i, &e)) || !e) continue;
        if (i >= 1400) {
            e->Release();
            continue;
        }
        CONTROLTYPEID ct = 0;
        e->get_CurrentControlType(&ct);
        const std::wstring nm = clean(name_of(e));
        if (!nm.empty()) {
            if (ct == UIA_ButtonControlTypeId) {
                if (nm == L"Pause") { st.known_play = true; st.playing = true; }
                else if (nm == L"Play") { st.known_play = true; st.playing = false; }
            } else if (nm.rfind(L"Go to artist: ", 0) == 0) {
                st.artist = clean(nm.substr(14));
                saw_artist_peer = true;
                if (st.title.empty() && !candidate_texts.empty()) {
                    st.title = candidate_texts.back();
                }
            } else if (nm.rfind(L"Like track: ", 0) == 0 && st.title.empty()) {
                st.title = clean(nm.substr(12));
            } else if (ct == UIA_TextControlTypeId) {
                bool minus = false;
                const int sec = parse_time_ex(nm, &minus);
                if (sec >= 0) {
                    ScClockItem ci{};
                    ci.sec = sec;
                    ci.had_minus = minus;
                    RECT r{};
                    if (SUCCEEDED(e->get_CurrentBoundingRectangle(&r)) && (r.right > r.left) && (r.bottom > r.top)) {
                        ci.rc = r;
                        ci.has_rc = true;
                    }
                    clocks.push_back(ci);
                } else if (!saw_artist_peer &&
                           nm.find(L"SoundCloud") == std::wstring::npos &&
                           nm != L"System" && nm != L"Unlock GO+" &&
                           nm != L"1x" && nm != L"1.5x" && nm != L"2x" &&
                           nm[0] != L'#') {
                    candidate_texts.push_back(nm);
                }
            }
        }
        e->Release();
    }
    arr->Release();

    if (clocks.size() >= 2) {
        int best_a = -1, best_b = -1;
        // Prefer horizontal pair on the exact same Y row (e.g. elapsed at left of waveform, duration at right)
        for (int i = 0; i + 1 < (int)clocks.size(); ++i) {
            for (int j = i + 1; j < (int)clocks.size(); ++j) {
                if (clocks[i].has_rc && clocks[j].has_rc) {
                    if (std::abs(clocks[i].rc.top - clocks[j].rc.top) <= 36 && clocks[i].rc.left < clocks[j].rc.left) {
                        best_a = i;
                        best_b = j;
                    }
                }
            }
        }
        if (best_a < 0) {
            best_a = (int)clocks.size() - 2;
            best_b = (int)clocks.size() - 1;
        }
        const int cur_s = clocks[best_a].sec;
        const int tot_s = clocks[best_b].had_minus ? (cur_s + clocks[best_b].sec) : clocks[best_b].sec;
        if (cur_s >= 0 && tot_s > 0 && tot_s >= cur_s) {
            st.has_times = true;
            st.pos_s = static_cast<double>(cur_s);
            st.len_s = static_cast<double>(tot_s);
        }
    }

    st.has_song = !st.title.empty();
    st.updated_ms = GetTickCount64();
    const std::wstring raw = st.title + L"\n" + st.artist;
    if (st.has_song && raw != g_sc_last_raw) {
        g_sc_last_raw = raw;
        L("soundcloud: window song '%s' by '%s', times %.0f / %.0f s",
          narrow(st.title).c_str(), narrow(st.artist).c_str(), st.pos_s, st.len_s);
    }
    return true;
}

void sc_invoke_button_internal(std::initializer_list<const wchar_t*> names)
{
    if (!ensure_uia()) return;
    if (!g_sc_win || !g_sc_hwnd || !IsWindow(g_sc_hwnd)) {
        if (!find_sc_window()) return;
    }
    for (const wchar_t* nm : names) {
        if (IUIAutomationElement* b = find(g_sc_win, TreeScope_Descendants, UIA_NamePropertyId, nm)) {
            if (invoke(b)) return;
        }
    }
}

// Forward declarations of internal UIA actions executed strictly on the dedicated UIA background thread
void apple_uia_reset_internal();
bool apple_uia_poll_internal(AppleUiaState& st);
void apple_uia_play_pause_internal();
void apple_uia_next_internal();
void apple_uia_prev_internal();
bool apple_uia_seek_internal(double target_s, double len_s);
bool apple_uia_seek_any_internal(double target_s, double len_s);
void apple_uia_tick_internal();
void spotify_uia_reset_internal();
bool spotify_uia_poll_internal(SpotifyUiaState& st);
bool spotify_uia_seek_internal(double target_s, double len_s);

enum class UiaBgCmdKind {
    AppleReset,
    ApplePlayPause,
    AppleNext,
    ApplePrev,
    AppleSeek,
    AppleSeekAny,
    ScPlayPause,
    ScNext,
    ScPrev,
    SpotifySeek,
};

struct UiaBgCmd {
    UiaBgCmdKind kind;
    double target_s = 0.0;
    double len_s = 0.0;
};

std::mutex g_uia_cache_mu;
AppleUiaState g_cached_apple{};
bool g_cached_apple_ok = false;
SoundCloudUiaState g_cached_sc{};
bool g_cached_sc_ok = false;
SpotifyUiaState g_cached_sp{};
bool g_cached_sp_ok = false;
std::atomic<bool> g_sp_uia_active{false};
std::atomic<bool> g_ap_bg_poll{false};
ULONGLONG g_seek_rv_last_used_ms = 0;
std::deque<UiaBgCmd> g_uia_cmds;
std::thread g_uia_bg_thread;
std::atomic<bool> g_uia_bg_quit{false};
std::atomic<bool> g_uia_bg_started{false};
std::atomic<bool> g_guard_active_flag{false};

void uia_bg_worker()
{
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ULONGLONG next_poll_ms = 0;
    ULONGLONG next_sp_poll_ms = 0;
    while (!g_uia_bg_quit.load(std::memory_order_acquire)) {
        std::deque<UiaBgCmd> cmds;
        {
            std::lock_guard<std::mutex> lk(g_uia_cache_mu);
            cmds.swap(g_uia_cmds);
        }
        const bool had_cmds = !cmds.empty();
        for (const auto& c : cmds) {
            switch (c.kind) {
                case UiaBgCmdKind::AppleReset:     apple_uia_reset_internal(); break;
                case UiaBgCmdKind::ApplePlayPause: apple_uia_play_pause_internal(); break;
                case UiaBgCmdKind::AppleNext:      apple_uia_next_internal(); break;
                case UiaBgCmdKind::ApplePrev:      apple_uia_prev_internal(); break;
                case UiaBgCmdKind::AppleSeek:
                    if (apple_uia_seek_internal(c.target_s, c.len_s)) {
                        spotcap_reset_song_elapsed();
                        spotcap_notify_seek();
                    }
                    break;
                case UiaBgCmdKind::AppleSeekAny:
                    if (apple_uia_seek_any_internal(c.target_s, c.len_s)) {
                        spotcap_reset_song_elapsed();
                        spotcap_notify_seek();
                    }
                    break;
                case UiaBgCmdKind::ScPlayPause:    sc_invoke_button_internal({L"Pause", L"Play"}); break;
                case UiaBgCmdKind::ScNext:         sc_invoke_button_internal({L"Next"}); break;
                case UiaBgCmdKind::ScPrev:         sc_invoke_button_internal({L"Previous"}); break;
                case UiaBgCmdKind::SpotifySeek:
                    if (spotify_uia_seek_internal(c.target_s, c.len_s)) {
                        spotcap_reset_song_elapsed();
                        spotcap_notify_seek();
                    }
                    next_sp_poll_ms = 0;
                    break;
            }
        }
        if (had_cmds) next_poll_ms = 0;

        apple_uia_tick_internal();
        g_guard_active_flag.store(g_guard_until != 0, std::memory_order_release);

        const ULONGLONG now = GetTickCount64();
        // Immediately release all UIA COM proxies into AppleMusic.exe whenever the user opens/uses Apple Music's
        // window (or after 4s of seek inactivity) so WinUI3's AutomationPeer tree is NEVER locked while browsing playlists!
        const bool ap_fg = apple_uia_is_foreground();
        if (ap_fg || (g_seek_rv && g_guard_until == 0 && g_seek_rv_last_used_ms != 0 && (now - g_seek_rv_last_used_ms) > 4000ULL)) {
            if (g_panel || g_seek_rv) apple_uia_reset_internal();
        }
        if (now >= next_poll_ms) {
            next_poll_ms = now + 80;
            static ULONGLONG s_next_ap_poll_ms = 0;
            AppleUiaState ap{};
            bool ap_ok = false;
            bool ap_updated = false;
            const auto ap_pids = apple_pids();
            static std::set<DWORD> s_last_ap_pids;
            static ULONGLONG s_ap_spawn_grace_until = 0;
            if (ap_pids != s_last_ap_pids) {
                if (g_panel || g_seek_rv) apple_uia_reset_internal();
                if (!ap_pids.empty()) {
                    s_ap_spawn_grace_until = now + 2000ULL;
                } else {
                    s_ap_spawn_grace_until = 0;
                }
                s_last_ap_pids = ap_pids;
                ap_updated = true;
            }
            if (!ap_pids.empty()) {
                // Only poll Apple Music's WinUI3 UIA tree when explicitly needed as a GSMTC-less fallback (never at 80ms,
                // and NEVER while Apple Music is in the foreground where WinUI3 page navigation deadlocks under UIA RPCs!).
                if (g_ap_bg_poll.load(std::memory_order_relaxed) && !ap_fg &&
                    now >= s_ap_spawn_grace_until && now >= s_next_ap_poll_ms) {
                    s_next_ap_poll_ms = now + 1500ULL;
                    ap_ok = apple_uia_poll_internal(ap);
                    ap_updated = true;
                } else if (!g_ap_bg_poll.load(std::memory_order_relaxed)) {
                    if (g_panel) { release(g_panel); }
                    if (g_cached_apple_ok) { ap_updated = true; ap_ok = false; }
                }
            } else {
                if (g_panel || g_seek_rv) apple_uia_reset_internal();
                if (g_cached_apple_ok) { ap_updated = true; ap_ok = false; }
            }

            SoundCloudUiaState sc{};
            bool sc_ok = false;
            if (!soundcloud_pids().empty()) {
                sc_ok = soundcloud_uia_poll_internal(sc);
            } else if (g_sc_win) {
                release(g_sc_win);
                g_sc_hwnd = nullptr;
            }

            bool sp_updated = false;
            SpotifyUiaState sp{};
            bool sp_ok = false;
            if (g_sp_uia_active.load(std::memory_order_relaxed)) {
                if (!spotify_pids().empty()) {
                    if (now >= next_sp_poll_ms) {
                        next_sp_poll_ms = now + 220;
                        sp_ok = spotify_uia_poll_internal(sp);
                        sp_updated = true;
                    }
                } else {
                    spotify_uia_reset_internal();
                    sp_updated = true;
                }
            } else if (now >= next_sp_poll_ms) {
                next_sp_poll_ms = now + 1000;
                spotify_uia_reset_internal();
                sp_updated = true;
            }

            std::lock_guard<std::mutex> lk(g_uia_cache_mu);
            if (ap_updated) {
                g_cached_apple = std::move(ap);
                g_cached_apple_ok = ap_ok;
            }
            g_cached_sc = std::move(sc);
            g_cached_sc_ok = sc_ok;
            if (sp_updated) {
                g_cached_sp = std::move(sp);
                g_cached_sp_ok = sp_ok;
            }
        }
        Sleep(g_guard_until != 0 ? 8 : 15);
    }

    if (g_guard_until != 0) guard_end();
    if (g_unlock_at != 0) {
        g_unlock_at = 0;
        LockSetForegroundWindow(LSFW_UNLOCK);
    }
    apple_uia_reset_internal();
    spotify_uia_reset_internal();
    release(g_sc_win);
    g_sc_hwnd = nullptr;
    release(g_uia);
    g_guard_active_flag.store(false, std::memory_order_release);
    if (SUCCEEDED(co_hr)) CoUninitialize();
}

void ensure_bg_started()
{
    bool expected = false;
    if (g_uia_bg_started.compare_exchange_strong(expected, true)) {
        g_uia_bg_quit.store(false, std::memory_order_release);
        g_uia_bg_thread = std::thread(uia_bg_worker);
    }
}

void push_uia_cmd(UiaBgCmdKind kind, double target_s = 0.0, double len_s = 0.0)
{
    ensure_bg_started();
    std::lock_guard<std::mutex> lk(g_uia_cache_mu);
    g_uia_cmds.push_back(UiaBgCmd{kind, target_s, len_s});
}

void apple_uia_reset_internal()
{
    release(g_panel);
    release(g_seek_rv);
    g_seek_hwnd = nullptr;
    g_seek_pids.clear();
    g_seek_mn = 0.0;
    g_seek_mx = 0.0;
    g_next_find = 0;
}

bool apple_uia_poll_internal(AppleUiaState& st)
{
    st = AppleUiaState{};
    if (!ensure_uia()) return false;
    if (!g_panel) {
        if (GetTickCount64() < g_next_find) return false;
        g_next_find = GetTickCount64() + 1000;
        if (!find_panel()) return false;
        L("apple: reading the Apple Music %s", g_mini ? "Mini Player" : "window");
        list_buttons();
    }
    st.window = true;

    IUIAutomationElement* fields_panel = g_mini ? g_panel : find(g_panel, TreeScope_Children, UIA_AutomationIdPropertyId, L"LCD");
    if (!fields_panel) {
        // The element went stale (the app rebuilt its window): look again next time.
        BOOL off = FALSE;
        if (FAILED(g_panel->get_CurrentIsOffscreen(&off))) { apple_uia_reset_internal(); st.window = false; return false; }
        return true;
    }
    if (g_mini) fields_panel->AddRef();   // released below like a found element

    auto fields = find_all(fields_panel, TreeScope_Children, UIA_AutomationIdPropertyId, L"myScrollViewer");
    if (fields.size() >= 2) {
        IUIAutomationElement *song = fields[0], *sub = fields[1];
        RECT r0{}, r1{};
        song->get_CurrentBoundingRectangle(&r0);
        sub->get_CurrentBoundingRectangle(&r1);
        if (r0.bottom > r1.bottom) std::swap(song, sub);   // the song line is the upper one
        std::wstring title = clean(name_of(song)), line2 = clean(name_of(sub));
        if (g_mini) { title = dedupe(title); line2 = dedupe(line2); }
        // "Artist — Album" (an em dash); classical: "By Composer — Performer — Album".
        std::wstring artist = line2;
        const size_t d = line2.find(L" — ");
        if (d != std::wstring::npos) {
            artist = line2.substr(0, d);
            if (artist.rfind(L"By ", 0) == 0) {
                const size_t d2 = line2.find(L" — ", d + 3);
                artist = line2.substr(d + 3, d2 == std::wstring::npos ? std::wstring::npos : d2 - d - 3);
            }
        }
        st.has_song = !title.empty();
        st.title = title;
        st.artist = artist;
    }
    for (auto* e : fields) e->Release();

    // Times: shown in the Mini Player, and in the main window while the pointer is over it.
    int cur = -1, remain = -1;
    if (IUIAutomationElement* e = find(fields_panel, TreeScope_Children, UIA_AutomationIdPropertyId, L"CurrentTime")) {
        cur = parse_time(name_of(e));
        e->Release();
    }
    if (IUIAutomationElement* e = find(fields_panel, TreeScope_Children, UIA_AutomationIdPropertyId, L"Duration")) {
        remain = parse_time(name_of(e));
        e->Release();
    }
    fields_panel->Release();

    double val = 0, mx = 0, mn = 0;
    bool have_rv = false;
    if (IUIAutomationRangeValuePattern* rv = scrubber()) {
        have_rv = SUCCEEDED(rv->get_CurrentValue(&val)) && SUCCEEDED(rv->get_CurrentMaximum(&mx));
        rv->get_CurrentMinimum(&mn);
        rv->Release();
    }
    const bool valid_rv = have_rv && (mx - mn) > 0.5 && (mx - mn) <= 43200.0;
    if (valid_rv && (cur < 0 || std::fabs((val - mn) - static_cast<double>(cur)) <= 1.35)) {
        st.pos_s = std::clamp(val - mn, 0.0, mx - mn);
        st.len_s = mx - mn;
    } else if (cur >= 0 && remain >= 0) {
        st.pos_s = cur;
        st.len_s = valid_rv ? (mx - mn) : static_cast<double>(cur + remain);
    }
    st.has_live_clock = (cur >= 0);
    st.updated_ms = GetTickCount64();
    static ULONGLONG g_last_song_change_ms = 0;
    const std::wstring raw = st.title + L"\n" + st.artist;
    if (st.has_song && raw != g_last_raw) {
        g_last_raw = raw;
        g_last_song_change_ms = st.updated_ms;
        L("apple: song '%s' by '%s', times %d / -%d, slider %.1f of %.1f..%.1f", narrow(st.title).c_str(), narrow(st.artist).c_str(),
          cur, remain, val, mn, mx);
    }
    st.song_changed_ms = g_last_song_change_ms;

    // Play / pause: the button's name says what pressing it would do ("Play" = paused now).
    if (IUIAutomationElement* pp = find(g_panel, TreeScope_Descendants, UIA_AutomationIdPropertyId, L"TransportControl_PlayPauseStop")) {
        const std::wstring n = name_of(pp);
        pp->Release();
        if (n == L"Play") { st.known_play = true; st.playing = false; }
        else if (n == L"Pause" || n == L"Stop") { st.known_play = true; st.playing = true; }
    }
    return true;
}

void apple_uia_play_pause_internal()
{
    if (!g_panel && !find_panel()) return;
    if (!invoke(button({L"TransportControl_PlayPauseStop"}))) L("apple: couldn't press play / pause");
}

void apple_uia_next_internal()
{
    if (!g_panel && !find_panel()) return;
    if (!invoke(button({L"TransportControl_SkipForward", L"TransportControl_Next", L"TransportControl_NextTrack", L"SkipForward",
                        L"Next"})))
        L("apple: couldn't find the next-song button");
}

void apple_uia_prev_internal()
{
    if (!g_panel && !find_panel()) return;
    if (!invoke(button({L"TransportControl_SkipBack", L"TransportControl_Previous", L"TransportControl_PreviousTrack", L"SkipBack",
                        L"Previous"})))
        L("apple: couldn't find the previous-song button");
}

double compute_slider_target(double target_s, double len_s, double mn, double mx)
{
    const double span = mx - mn;
    if (span <= 0.0) return mn;
    // WinUI3 Apple Music LCDScrubber / Scrubber uses exact seconds (0..track_duration_s).
    // Drive exact seconds directly whenever the slider span represents seconds (eliminates integer-duration rounding!).
    const bool span_is_seconds =
        (len_s <= 0.5 && span > 5.0) ||
        (len_s > 0.5 && std::fabs(span - len_s) <= std::max(8.0, len_s * 0.08));
    if (span_is_seconds) {
        return std::clamp(mn + target_s, mn, mx);
    }
    const double eff_len = (len_s > 0.5) ? len_s : span;
    const double frac = std::clamp(target_s / eff_len, 0.0, 1.0);
    return mn + frac * span;
}

bool apple_uia_seek_internal(double target_s, double len_s)
{
    if (!g_panel && !find_panel()) return false;
    IUIAutomationRangeValuePattern* rv = scrubber();
    if (!rv) return false;
    double mx = 0, mn = 0;
    rv->get_CurrentMaximum(&mx);
    rv->get_CurrentMinimum(&mn);
    if (mx <= mn) { rv->Release(); return false; }
    const double want_val = compute_slider_target(target_s, len_s, mn, mx);
    guard_begin(apple_pids(), GetForegroundWindow());
    const bool ok = SUCCEEDED(rv->SetValue(want_val));
    guard_enforce();
    rv->Release();
    return ok;
}

void apple_uia_tick_internal()
{
    if (g_guard_until) {
        if (GetTickCount64() >= g_guard_until) guard_end();
        else guard_enforce();
    }
    if (g_unlock_at && GetTickCount64() >= g_unlock_at) {
        g_unlock_at = 0;
        LockSetForegroundWindow(LSFW_UNLOCK);
    }
}

bool apple_uia_seek_any_internal(double target_s, double len_s)
{
    if (!ensure_uia()) return false;
    if (g_seek_rv && g_seek_hwnd && IsWindow(g_seek_hwnd)) {
        // CRITICAL: Always query LIVE min/max from LCDScrubber! The slider max changes on EVERY song
        // (e.g., 188.0s -> 152.0s -> 240.0s); reusing cached g_seek_mx from Song 1 seeked Song 2 tens of seconds off!
        double mn = 0.0, mx = 0.0;
        if (SUCCEEDED(g_seek_rv->get_CurrentMinimum(&mn)) &&
            SUCCEEDED(g_seek_rv->get_CurrentMaximum(&mx)) && mx > mn) {
            g_seek_mn = mn;
            g_seek_mx = mx;
            const double want_val = compute_slider_target(target_s, len_s, mn, mx);
            if (!g_seek_pids.empty()) {
                guard_begin(g_seek_pids, GetForegroundWindow());
            } else {
                guard_begin(apple_pids(), GetForegroundWindow());
            }
            double before_val = -1.0;
            g_seek_rv->get_CurrentValue(&before_val);
            const HRESULT hr = g_seek_rv->SetValue(want_val);
            guard_enforce();
            if (SUCCEEDED(hr)) {
                // Verify WinUI3 LCDScrubber actually applied SetValue (first seek after idle/track change can be ignored);
                // retry once if unchanged so every lyric click lands on the first press!
                Sleep(20);
                double after_val = before_val;
                if (SUCCEEDED(g_seek_rv->get_CurrentValue(&after_val)) &&
                    std::fabs(after_val - want_val) > 3.5 &&
                    std::fabs(after_val - before_val) < 1.0) {
                    g_seek_rv->SetValue(want_val);
                    guard_enforce();
                }
                g_seek_rv_last_used_ms = GetTickCount64();
                L("apple: moved the progress slider to %.2f s (val=%.2f in %.1f..%.1f): ok (cached)", target_s, want_val, mn, mx);
                return true;
            }
        }
        release(g_seek_rv);
        g_seek_hwnd = nullptr;
        g_seek_pids.clear();
    }
    WinSearch ws;
    ws.pids = apple_pids();
    if (ws.pids.empty()) return false;
    EnumWindows(enum_win, reinterpret_cast<LPARAM>(&ws));
    static int listed = 0;
    bool ok = false;
    for (HWND h : ws.wins) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (!ws.pids.count(pid)) continue;
        IUIAutomationElement* w = nullptr;
        if (FAILED(g_uia->ElementFromHandle(h, &w)) || !w) continue;
        IUIAutomationElement* sl = nullptr;
        for (const wchar_t* id : {L"LCDScrubber", L"Scrubber"})
            if (!sl) sl = find(w, TreeScope_Descendants, UIA_AutomationIdPropertyId, id);
        if (sl) {
            IUIAutomationRangeValuePattern* rv = nullptr;
            if (SUCCEEDED(sl->GetCurrentPatternAs(UIA_RangeValuePatternId, __uuidof(IUIAutomationRangeValuePattern),
                                                  reinterpret_cast<void**>(&rv))) && rv) {
                double mx = 0, mn = 0;
                rv->get_CurrentMaximum(&mx);
                rv->get_CurrentMinimum(&mn);
                if (mx > mn) {
                    const double want_val = compute_slider_target(target_s, len_s, mn, mx);
                    const HWND fg = GetForegroundWindow();
                    guard_begin(ws.pids, fg);
                    const HRESULT hr = rv->SetValue(want_val);
                    guard_enforce();
                    ok = SUCCEEDED(hr);
                    L("apple: moved the progress slider to %.2f s (val=%.2f in %.1f..%.1f): %s", target_s, want_val, mn, mx, ok ? "ok" : "refused");
                    if (ok) {
                        release(g_seek_rv);
                        g_seek_rv = rv;
                        g_seek_hwnd = h;
                        g_seek_mn = mn;
                        g_seek_mx = mx;
                        g_seek_pids = ws.pids;
                        g_seek_rv_last_used_ms = GetTickCount64();
                    } else {
                        rv->Release();
                    }
                } else {
                    rv->Release();
                }
            }
            sl->Release();
        } else if (listed < 2) {
            ++listed;
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_I4;
            v.lVal = UIA_SliderControlTypeId;
            IUIAutomationCondition* c = nullptr;
            g_uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &c);
            IUIAutomationElementArray* arr = nullptr;
            int n = 0;
            if (c && SUCCEEDED(w->FindAll(TreeScope_Descendants, c, &arr)) && arr) {
                arr->get_Length(&n);
                for (int i = 0; i < n; ++i) {
                    IUIAutomationElement* e = nullptr;
                    if (FAILED(arr->GetElement(i, &e)) || !e) continue;
                    L("apple: slider in '%s': id '%s' name '%s'", describe(h).c_str(), narrow(id_of(e)).c_str(),
                      narrow(name_of(e)).c_str());
                    e->Release();
                }
                arr->Release();
            }
            if (c) c->Release();
            if (!n) L("apple: no sliders in %s", describe(h).c_str());
        }
        w->Release();
        if (ok) break;
    }
    return ok;
}

// ---- Spotify Desktop (Chromium/CEF Chrome_WidgetWin_1) UIA progress slider reader & scrubber ----
HWND g_sp_hwnd = nullptr;
IUIAutomationElement* g_sp_slider_el = nullptr;
IUIAutomationRangeValuePattern* g_sp_seek_rv = nullptr;
std::set<DWORD> g_sp_seek_pids;
ULONGLONG g_sp_next_find = 0;
bool g_sp_logged_slider = false;

void spotify_uia_reset_internal()
{
    release(g_sp_seek_rv);
    release(g_sp_slider_el);
    g_sp_hwnd = nullptr;
    g_sp_seek_pids.clear();
    g_sp_next_find = 0;
}

BOOL CALLBACK enum_spotify_win(HWND h, LPARAM lp)
{
    if (!IsWindowVisible(h) && !IsIconic(h)) return TRUE;
    auto* ws = reinterpret_cast<WinSearch*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!ws->pids.count(pid)) return TRUE;
    wchar_t cls[128] = {};
    if (GetClassNameW(h, cls, 127) <= 0) return TRUE;
    if (_wcsicmp(cls, L"Chrome_WidgetWin_1") == 0) {
        ws->wins.insert(ws->wins.begin(), h);
    } else if (_wcsicmp(cls, L"Chrome_WidgetWin_0") == 0) {
        ws->wins.push_back(h);
    }
    return TRUE;
}

std::wstring lower_ws(std::wstring s)
{
    for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

double compute_spotify_slider_target(double target_s, double len_s, double mn, double mx)
{
    const double span = mx - mn;
    if (span <= 0.0) return mn;
    // Spotify Desktop's <input type="range" data-testid="playback-progressbar"> normally uses milliseconds
    // (0 .. duration_ms, e.g., 0..188000), or seconds (0 .. duration_s) on some builds, or normalized 0..100.
    const bool span_is_ms =
        (len_s > 5.0 && std::fabs(span - len_s * 1000.0) <= std::max(10000.0, len_s * 100.0)) ||
        (len_s <= 5.0 && span >= 10000.0);
    if (span_is_ms) {
        return std::clamp(mn + target_s * 1000.0, mn, mx);
    }
    const bool span_is_sec =
        (len_s > 5.0 && std::fabs(span - len_s) <= std::max(8.0, len_s * 0.08)) ||
        (len_s <= 5.0 && span > 10.0 && span < 10000.0);
    if (span_is_sec) {
        return std::clamp(mn + target_s, mn, mx);
    }
    const double eff_len = (len_s > 0.5) ? len_s : span;
    const double frac = std::clamp(target_s / eff_len, 0.0, 1.0);
    return mn + frac * span;
}

bool spotify_slider_val_to_sec(double val, double mn, double mx, double& out_pos_s, double& out_len_s)
{
    const double span = mx - mn;
    if (span <= 5.0) return false;
    if (span >= 10000.0) {
        out_pos_s = std::clamp((val - mn) / 1000.0, 0.0, span / 1000.0);
        out_len_s = span / 1000.0;
        return true;
    }
    if (span > 15.0 && std::fabs(span - 100.0) > 0.01) {
        out_pos_s = std::clamp(val - mn, 0.0, span);
        out_len_s = span;
        return true;
    }
    return false;
}

bool find_spotify_slider_internal(double hint_len_s = 0.0)
{
    spotify_uia_reset_internal();
    if (!ensure_uia()) return false;
    WinSearch ws;
    ws.pids = spotify_pids();
    if (ws.pids.empty()) return false;
    EnumWindows(enum_spotify_win, reinterpret_cast<LPARAM>(&ws));
    if (ws.wins.empty()) return false;

    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = UIA_SliderControlTypeId;
    IUIAutomationCondition* c_slider = nullptr;
    if (FAILED(g_uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &c_slider)) || !c_slider) {
        return false;
    }

    int best_score = -1;
    HWND best_hwnd = nullptr;
    IUIAutomationElement* best_el = nullptr;
    IUIAutomationRangeValuePattern* best_rv = nullptr;
    std::wstring best_name;
    double best_mn = 0.0, best_mx = 0.0;

    for (HWND h : ws.wins) {
        IUIAutomationElement* w = nullptr;
        if (FAILED(g_uia->ElementFromHandle(h, &w)) || !w) continue;
        IUIAutomationElementArray* arr = nullptr;
        if (SUCCEEDED(w->FindAll(TreeScope_Descendants, c_slider, &arr)) && arr) {
            int n = 0;
            arr->get_Length(&n);
            for (int i = 0; i < n; ++i) {
                IUIAutomationElement* e = nullptr;
                if (FAILED(arr->GetElement(i, &e)) || !e) continue;
                IUIAutomationRangeValuePattern* rv = nullptr;
                if (FAILED(e->GetCurrentPatternAs(UIA_RangeValuePatternId, __uuidof(IUIAutomationRangeValuePattern),
                                                  reinterpret_cast<void**>(&rv))) || !rv) {
                    e->Release();
                    continue;
                }
                double mn = 0.0, mx = 0.0;
                const bool have_rng = SUCCEEDED(rv->get_CurrentMinimum(&mn)) && SUCCEEDED(rv->get_CurrentMaximum(&mx));
                const double span = have_rng ? (mx - mn) : 0.0;
                const std::wstring nm_orig = name_of(e);
                const std::wstring nm = lower_ws(nm_orig);
                const std::wstring aid = lower_ws(id_of(e));
                RECT rc{};
                const bool has_rc = SUCCEEDED(e->get_CurrentBoundingRectangle(&rc)) && (rc.right > rc.left);
                const int width = has_rc ? (rc.right - rc.left) : 0;

                // Strictly reject the Volume slider (0..1 range or volume label in common locales)
                const bool is_volume =
                    (have_rng && span <= 1.5) ||
                    (nm.find(L"volume") != std::wstring::npos) ||
                    (nm.find(L"lautst") != std::wstring::npos) ||
                    (nm.find(L"volumen") != std::wstring::npos) ||
                    (nm.find(L"volym") != std::wstring::npos) ||
                    (aid.find(L"volume") != std::wstring::npos);
                if (is_volume || !have_rng || span <= 0.0) {
                    rv->Release();
                    e->Release();
                    continue;
                }

                int score = 10;
                if (nm.find(L"progress") != std::wstring::npos ||
                    nm.find(L"seek") != std::wstring::npos ||
                    nm.find(L"position") != std::wstring::npos ||
                    nm.find(L"time") != std::wstring::npos ||
                    nm.find(L"progres") != std::wstring::npos ||
                    nm.find(L"fortschritt") != std::wstring::npos ||
                    aid.find(L"progress") != std::wstring::npos) {
                    score += 120;
                }
                if (hint_len_s > 5.0) {
                    if (std::fabs(span - hint_len_s * 1000.0) <= std::max(10000.0, hint_len_s * 100.0)) score += 220;
                    else if (std::fabs(span - hint_len_s) <= std::max(8.0, hint_len_s * 0.08)) score += 220;
                }
                if (span >= 10000.0) score += 90;
                else if (span > 15.0 && std::fabs(span - 100.0) > 0.01) score += 60;
                if (width >= 180) score += 50;

                if (score > best_score) {
                    release(best_rv);
                    release(best_el);
                    best_score = score;
                    best_hwnd = h;
                    best_el = e;
                    best_rv = rv;
                    best_name = nm_orig;
                    best_mn = mn;
                    best_mx = mx;
                } else {
                    rv->Release();
                    e->Release();
                }
            }
            arr->Release();
        }
        w->Release();
        if (best_rv && best_score >= 180) break;
    }
    c_slider->Release();

    if (!best_rv || !best_el || !best_hwnd) {
        release(best_rv);
        release(best_el);
        return false;
    }
    g_sp_hwnd = best_hwnd;
    g_sp_slider_el = best_el;
    g_sp_seek_rv = best_rv;
    g_sp_seek_pids = ws.pids;
    if (!g_sp_logged_slider) {
        g_sp_logged_slider = true;
        L("spotify: UIA progress slider found '%s' (range %.1f..%.1f, score=%d)",
          narrow(best_name).c_str(), best_mn, best_mx, best_score);
    }
    return true;
}

bool spotify_uia_poll_internal(SpotifyUiaState& st)
{
    st = SpotifyUiaState{};
    if (!ensure_uia()) return false;
    if (g_sp_seek_rv && (!g_sp_hwnd || !IsWindow(g_sp_hwnd))) {
        spotify_uia_reset_internal();
    }
    if (!g_sp_seek_rv) {
        const ULONGLONG now = GetTickCount64();
        if (now < g_sp_next_find) return false;
        g_sp_next_find = now + 1200;
        if (!find_spotify_slider_internal()) return false;
    }
    double val = 0.0, mn = 0.0, mx = 0.0;
    if (FAILED(g_sp_seek_rv->get_CurrentMinimum(&mn)) ||
        FAILED(g_sp_seek_rv->get_CurrentMaximum(&mx)) ||
        FAILED(g_sp_seek_rv->get_CurrentValue(&val))) {
        spotify_uia_reset_internal();
        return false;
    }
    st.window = true;
    st.has_slider = true;
    double p_s = 0.0, l_s = 0.0;
    if (spotify_slider_val_to_sec(val, mn, mx, p_s, l_s)) {
        st.has_times = true;
        st.pos_s = p_s;
        st.len_s = l_s;
    }
    st.updated_ms = GetTickCount64();
    return true;
}

bool spotify_uia_seek_internal(double target_s, double len_s)
{
    if (!ensure_uia()) return false;
    if (!g_sp_seek_rv || !g_sp_hwnd || !IsWindow(g_sp_hwnd)) {
        if (!find_spotify_slider_internal(len_s)) {
            L("spotify: UIA progress slider not found for scrubbing");
            return false;
        }
    }
    double mn = 0.0, mx = 0.0, before_val = 0.0;
    if (FAILED(g_sp_seek_rv->get_CurrentMinimum(&mn)) ||
        FAILED(g_sp_seek_rv->get_CurrentMaximum(&mx)) || mx <= mn) {
        if (!find_spotify_slider_internal(len_s)) return false;
        if (FAILED(g_sp_seek_rv->get_CurrentMinimum(&mn)) ||
            FAILED(g_sp_seek_rv->get_CurrentMaximum(&mx)) || mx <= mn) {
            return false;
        }
    }
    g_sp_seek_rv->get_CurrentValue(&before_val);
    const double want_val = compute_spotify_slider_target(target_s, len_s, mn, mx);
    if (!g_sp_seek_pids.empty()) {
        guard_begin(g_sp_seek_pids, GetForegroundWindow());
    } else {
        guard_begin(spotify_pids(), GetForegroundWindow());
    }

    const HRESULT hr = g_sp_seek_rv->SetValue(want_val);
    guard_enforce();
    bool ok = SUCCEEDED(hr);
    const char* method = "SetValue";

    // Verify whether Chromium's AXAction::kSetValue actually moved Spotify's React slider;
    // if SetValue was ignored or refused, fall back to a non-activating WM_LBUTTONDOWN/UP on the slider rect!
    bool moved = false;
    if (ok) {
        Sleep(25);
        double after_val = before_val;
        if (SUCCEEDED(g_sp_seek_rv->get_CurrentValue(&after_val))) {
            const double span = mx - mn;
            const double tol = std::max(span * 0.06, (span >= 10000.0) ? 6000.0 : 6.0);
            moved = (std::fabs(after_val - want_val) <= tol) || (std::fabs(after_val - before_val) > (span * 0.01));
        } else {
            moved = true;
        }
    }
    if ((!ok || !moved) && g_sp_slider_el && g_sp_hwnd && IsWindow(g_sp_hwnd) && !IsIconic(g_sp_hwnd)) {
        RECT rc{};
        if (SUCCEEDED(g_sp_slider_el->get_CurrentBoundingRectangle(&rc)) && (rc.right - rc.left) > 20 && (rc.bottom > rc.top)) {
            const double frac = std::clamp((want_val - mn) / (mx - mn), 0.005, 0.995);
            POINT pt{};
            pt.x = rc.left + static_cast<LONG>(std::lround(frac * static_cast<double>(rc.right - rc.left)));
            pt.y = (rc.top + rc.bottom) / 2;
            if (ScreenToClient(g_sp_hwnd, &pt)) {
                const LPARAM lp = MAKELPARAM(pt.x, pt.y);
                PostMessageW(g_sp_hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
                Sleep(15);
                PostMessageW(g_sp_hwnd, WM_LBUTTONUP, 0, lp);
                guard_enforce();
                ok = true;
                method = "ClickFallback";
            }
        }
    }
    L("spotify: moved progress slider to %.2f s (val=%.1f in %.1f..%.1f, method=%s): %s",
      target_s, want_val, mn, mx, method, ok ? "ok" : "refused");
    return ok;
}

} // namespace

void apple_uia_init(LogFn log)
{
    g_log = log;
    restore_any_layered_apple_windows();
    ensure_bg_started();
}

void apple_uia_set_game_pid(unsigned long pid)
{
    g_target_game_pid.store(static_cast<DWORD>(pid), std::memory_order_relaxed);
}

void apple_uia_shutdown()
{
    g_uia_bg_quit.store(true, std::memory_order_release);
    if (g_uia_bg_thread.joinable()) {
        g_uia_bg_thread.join();
    }
    g_uia_bg_started.store(false, std::memory_order_release);
}

bool apple_uia_running() { return !apple_pids().empty(); }

bool apple_uia_is_foreground()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return false;
    return apple_pids().count(pid) != 0;
}

void apple_uia_set_bg_poll(bool enable)
{
    g_ap_bg_poll.store(enable, std::memory_order_relaxed);
    if (enable) ensure_bg_started();
}

bool apple_uia_get_cached(AppleUiaState& st)
{
    ensure_bg_started();
    std::lock_guard<std::mutex> lk(g_uia_cache_mu);
    st = g_cached_apple;
    return g_cached_apple_ok && st.window;
}

bool soundcloud_uia_get_cached(SoundCloudUiaState& st)
{
    ensure_bg_started();
    std::lock_guard<std::mutex> lk(g_uia_cache_mu);
    st = g_cached_sc;
    return g_cached_sc_ok && st.window;
}

bool spotify_uia_running()
{
    return !spotify_pids().empty();
}

void spotify_uia_set_active(bool active)
{
    g_sp_uia_active.store(active, std::memory_order_relaxed);
    if (active) ensure_bg_started();
}

bool spotify_uia_get_cached(SpotifyUiaState& st)
{
    ensure_bg_started();
    std::lock_guard<std::mutex> lk(g_uia_cache_mu);
    st = g_cached_sp;
    return g_cached_sp_ok && st.window;
}

bool spotify_uia_seek(double target_s, double len_s)
{
    if (spotify_pids().empty()) return false;
    push_uia_cmd(UiaBgCmdKind::SpotifySeek, target_s, len_s);
    return true;
}

void apple_uia_reset()
{
    push_uia_cmd(UiaBgCmdKind::AppleReset);
}

bool apple_uia_poll(AppleUiaState& st)
{
    return apple_uia_get_cached(st);
}

void apple_uia_play_pause() { push_uia_cmd(UiaBgCmdKind::ApplePlayPause); }
void apple_uia_next()       { push_uia_cmd(UiaBgCmdKind::AppleNext); }
void apple_uia_prev()       { push_uia_cmd(UiaBgCmdKind::ApplePrev); }

bool apple_uia_seek(double target_s, double len_s)
{
    if (apple_pids().empty()) return false;
    push_uia_cmd(UiaBgCmdKind::AppleSeek, target_s, len_s);
    return true;
}

bool apple_uia_seek_any(double target_s, double len_s)
{
    if (apple_pids().empty()) return false;
    push_uia_cmd(UiaBgCmdKind::AppleSeekAny, target_s, len_s);
    return true;
}

void soundcloud_uia_play_pause() { push_uia_cmd(UiaBgCmdKind::ScPlayPause); }
void soundcloud_uia_next()       { push_uia_cmd(UiaBgCmdKind::ScNext); }
void soundcloud_uia_prev()       { push_uia_cmd(UiaBgCmdKind::ScPrev); }

bool apple_uia_guard_active()
{
    return g_guard_active_flag.load(std::memory_order_acquire);
}

void apple_uia_tick()
{
    // Guard enforcement runs automatically every 8..15ms on the dedicated UIA background thread.
}

} // namespace fm
