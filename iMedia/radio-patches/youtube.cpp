// youtube.cpp  --  YouTube / YouTube Music playlists for the Custom station (see youtube.hpp).
#include "youtube.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace fm {
namespace {

LogFn g_log = nullptr;
YtConfig g_cfg;
std::wstring g_tools, g_cache;
std::atomic<bool> g_ready{false};
std::atomic<bool> g_quit{false};
std::thread g_setup, g_cacher;
std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::string> g_queue;              // songs waiting to be cached

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
std::wstring q(const std::wstring& s) { return L"\"" + s + L"\""; }

// ---- processes ------------------------------------------------------------------------------
HANDLE open_nul()
{
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    const HANDLE h = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, 0, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : h;
}

// Starts cmd hidden with the given standard handles (inheritable ones). Only these handles are
// passed on, so two tools started at the same time never hold each other's pipes open. With a job,
// the process (and what it starts) joins it before it runs.
HANDLE start_hidden(const std::wstring& cmd, HANDLE in, HANDLE out, HANDLE err, HANDLE job = nullptr, bool low_priority = false)
{
    HANDLE list[3];
    DWORD n = 0;
    for (HANDLE h : {in, out, err})
        if (h && std::find(list, list + n, h) == list + n) list[n++] = h;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> mem(size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(mem.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &size)) return nullptr;
    if (n) UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, n * sizeof(HANDLE), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    const DWORD prio = low_priority ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
    const BOOL ok = CreateProcessW(nullptr, c.data(), nullptr, nullptr, n ? TRUE : FALSE,
                                   CREATE_NO_WINDOW | prio | CREATE_SUSPENDED |
                                       EXTENDED_STARTUPINFO_PRESENT,
                                   nullptr, g_tools.c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    if (!ok) return nullptr;
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// Starts cmd hidden with stdout on a pipe; returns the process and the pipe's read end.
bool spawn(const std::wstring& cmd, HANDLE& proc, HANDLE& out_read, bool low_priority = false)
{
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = open_nul();
    const HANDLE p = start_hidden(cmd, nullptr, wr, nul, nullptr, low_priority);
    CloseHandle(wr);
    if (nul) CloseHandle(nul);
    if (!p) { CloseHandle(rd); return false; }
    proc = p;
    out_read = rd;
    return true;
}

// Runs cmd and returns its stdout (and exit code). Gives up after timeout_ms.
bool run(const std::wstring& cmd, std::string& out, DWORD timeout_ms, DWORD* code = nullptr, bool low_priority = false)
{
    HANDLE proc, rd;
    out.clear();
    if (!spawn(cmd, proc, rd, low_priority)) return false;
    const ULONGLONG t0 = GetTickCount64();
    char buf[65536];
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;   // writer closed
        if (avail) {
            DWORD n = 0;
            if (!ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) || !n) break;
            out.append(buf, n);
            continue;
        }
        if (WaitForSingleObject(proc, 20) == WAIT_OBJECT_0) {
            // Drain what is left.
            DWORD n = 0;
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
                   ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) && n)
                out.append(buf, n);
            break;
        }
        if (GetTickCount64() - t0 > timeout_ms || g_quit) { TerminateProcess(proc, 1); break; }
    }
    DWORD c = 1;
    WaitForSingleObject(proc, 2000);
    GetExitCodeProcess(proc, &c);
    if (code) *code = c;
    CloseHandle(rd);
    CloseHandle(proc);
    return true;
}

std::wstring ytdlp_cmd(const std::wstring& args)
{
    const std::wstring ext_cache = g_tools + L"\\yt_cache";
    CreateDirectoryW(ext_cache.c_str(), nullptr);
    return q(g_tools + L"\\yt-dlp.exe") + L" --no-config --no-warnings --cache-dir " + q(ext_cache) +
           L" --js-runtimes " + q(L"deno:" + g_tools + L"\\deno.exe") + L" --ffmpeg-location " + q(g_tools) + L" " + args;
}

// ---- downloads ------------------------------------------------------------------------------
bool download(const std::wstring& url, const std::wstring& file)
{
    URL_COMPONENTS uc{sizeof uc};
    wchar_t host[256], path[4096];
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 4096;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    HINTERNET ses = WinHttpOpen(L"iMediaCustomRadio/1.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!ses) ses = WinHttpOpen(L"iMediaCustomRadio/1.2", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!ses) return false;
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, nullptr, nullptr,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = false;
    if (req && WinHttpSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        if (status == 200) {
            const std::wstring tmp = file + L".download";
            if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
                std::vector<char> buf(1 << 16);
                unsigned long long total = 0, next_log = 20ull << 20;
                ok = true;
                for (;;) {
                    DWORD got = 0;
                    if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &got)) { ok = false; break; }
                    if (!got) break;
                    fwrite(buf.data(), 1, got, f);
                    total += got;
                    if (total >= next_log) { L("youtube: ... %llu MB", total >> 20); next_log += 20ull << 20; }
                    if (g_quit) { ok = false; break; }
                }
                fclose(f);
                if (ok) ok = MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
                if (!ok) DeleteFileW(tmp.c_str());
            }
        } else {
            L("youtube: download failed (HTTP %lu)", status);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

bool find_file(const std::wstring& dir, const std::wstring& name, std::wstring& found, int depth = 0)
{
    if (depth > 4) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    do {
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        const std::wstring full = dir + L"\\" + n;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ok = find_file(full, name, found, depth + 1);
        else if (_wcsicmp(n.c_str(), name.c_str()) == 0) { found = full; ok = true; }
    } while (!ok && FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

void remove_tree(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            const std::wstring full = dir + L"\\" + n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(full);
            else DeleteFileW(full.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

// Downloads a zip and takes one exe out of it (Windows' own tar.exe unpacks zips).
bool fetch_from_zip(const std::wstring& url, const std::wstring& exe, const char* what)
{
    const std::wstring zip = g_tools + L"\\" + exe + L".zip";
    const std::wstring tmp = g_tools + L"\\unpack-" + exe;
    L("youtube: downloading %s ...", what);
    if (!download(url, zip)) { L("youtube: could not download %s", what); return false; }
    remove_tree(tmp);
    CreateDirectoryW(tmp.c_str(), nullptr);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::string out;
    DWORD code = 1;
    run(q(std::wstring(sys) + L"\\tar.exe") + L" -xf " + q(zip) + L" -C " + q(tmp), out, 600000, &code);
    std::wstring found;
    bool ok = find_file(tmp, exe, found) &&
              MoveFileExW(found.c_str(), (g_tools + L"\\" + exe).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
    remove_tree(tmp);
    DeleteFileW(zip.c_str());
    L(ok ? "youtube: %s ready" : "youtube: could not unpack %s", what);
    return ok;
}

bool ensure_tools()
{
    CreateDirectoryW(g_tools.c_str(), nullptr);
    const bool had_ytdlp = exists(g_tools + L"\\yt-dlp.exe");
    bool ok = true;
    if (!had_ytdlp || !exists(g_tools + L"\\deno.exe") || !exists(g_tools + L"\\ffmpeg.exe")) {
        if (!g_cfg.auto_download) {
            L("youtube: yt-dlp.exe, deno.exe and ffmpeg.exe are needed in %s (auto download is off)",
              narrow(g_tools).c_str());
            return false;
        }
        L("youtube: first use: downloading the tools YouTube needs (about 150 MB, once)");
    }
    if (!had_ytdlp) {
        L("youtube: downloading yt-dlp ...");
        ok &= download(L"https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe", g_tools + L"\\yt-dlp.exe");
        L(ok ? "youtube: yt-dlp ready" : "youtube: could not download yt-dlp");
    }
    if (ok && !exists(g_tools + L"\\deno.exe"))
        ok &= fetch_from_zip(L"https://github.com/denoland/deno/releases/latest/download/deno-x86_64-pc-windows-msvc.zip",
                             L"deno.exe", "deno");
    if (ok && !exists(g_tools + L"\\ffmpeg.exe"))
        ok &= fetch_from_zip(L"https://github.com/yt-dlp/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl.zip",
                             L"ffmpeg.exe", "ffmpeg");
    if (ok && had_ytdlp && g_cfg.auto_update) {
        std::string out;
        run(q(g_tools + L"\\yt-dlp.exe") + L" -U", out, 120000);
        if (out.find("Updated yt-dlp") != std::string::npos) L("youtube: yt-dlp updated");
    }
    return ok;
}

// ---- a small JSON reader (enough for yt-dlp's output) ---------------------------------------
struct Json {
    enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;
    const Json* get(const char* k) const
    {
        for (auto& [key, v] : obj) if (key == k) return &v;
        return nullptr;
    }
    std::string s(const char* k) const { const Json* v = get(k); return v && v->kind == Str ? v->str : std::string(); }
    double n(const char* k) const { const Json* v = get(k); return v && v->kind == Num ? v->num : 0; }
};

struct JsonParser {
    const char* p;
    const char* e;
    int depth = 0;
    void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p; }
    bool str(std::string& out)
    {
        if (p >= e || *p != '"') return false;
        ++p;
        while (p < e && *p != '"') {
            if (*p == '\\' && p + 1 < e) {
                ++p;
                switch (*p) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': case 'b': case 'f': break;
                case 'u': {
                    if (e - p < 5) return false;
                    unsigned cp = strtoul(std::string(p + 1, 4).c_str(), nullptr, 16);
                    p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && e - p >= 7 && p[1] == '\\' && p[2] == 'u') {
                        const unsigned lo = strtoul(std::string(p + 3, 4).c_str(), nullptr, 16);
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 63)); }
                    else if (cp < 0x10000) { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
                    else { out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | (cp >> 12 & 63)); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
                    break;
                }
                default: out += *p;
                }
                ++p;
            } else {
                out += *p++;
            }
        }
        if (p >= e) return false;
        ++p;
        return true;
    }
    bool value(Json& v)
    {
        if (++depth > 128) return false;
        ws();
        if (p >= e) return false;
        bool ok = true;
        if (*p == '{') {
            v.kind = Json::Obj;
            ++p; ws();
            if (p < e && *p == '}') { ++p; }
            else for (;;) {
                std::string k;
                ws();
                if (!str(k)) { ok = false; break; }
                ws();
                if (p >= e || *p != ':') { ok = false; break; }
                ++p;
                v.obj.emplace_back(std::move(k), Json{});
                if (!value(v.obj.back().second)) { ok = false; break; }
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == '}') { ++p; break; }
                ok = false; break;
            }
        } else if (*p == '[') {
            v.kind = Json::Arr;
            ++p; ws();
            if (p < e && *p == ']') { ++p; }
            else for (;;) {
                v.arr.emplace_back();
                if (!value(v.arr.back())) { ok = false; break; }
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == ']') { ++p; break; }
                ok = false; break;
            }
        } else if (*p == '"') {
            v.kind = Json::Str;
            ok = str(v.str);
        } else if (!strncmp(p, "true", std::min<size_t>(4, e - p)) && e - p >= 4) { v.kind = Json::Bool; v.num = 1; p += 4; }
        else if (e - p >= 5 && !strncmp(p, "false", 5)) { v.kind = Json::Bool; p += 5; }
        else if (e - p >= 4 && !strncmp(p, "null", 4)) { v.kind = Json::Null; p += 4; }
        else {
            char* end = nullptr;
            v.num = strtod(p, &end);
            if (end == p) ok = false;
            else { v.kind = Json::Num; p = end; }
        }
        --depth;
        return ok;
    }
};

YtTrack track_from(const Json& j)
{
    YtTrack t;
    t.id = j.s("id");
    t.title = j.s("title");
    t.duration = j.n("duration");
    std::string a = j.s("artist");
    if (a.empty()) a = j.s("channel");
    if (a.empty()) a = j.s("uploader");
    const std::string topic = " - Topic";
    if (a.size() > topic.size() && a.compare(a.size() - topic.size(), topic.size(), topic) == 0) a.resize(a.size() - topic.size());
    t.artist = a;
    // "Artist - Title" in the title of a normal upload: split it when the channel isn't the artist.
    const size_t sep = t.title.find(" - ");
    if (sep != std::string::npos && j.s("artist").empty() && j.s("channel").find(" - Topic") == std::string::npos) {
        t.artist = t.title.substr(0, sep);
        t.title = t.title.substr(sep + 3);
    }
    for (auto* s : {&t.title, &t.artist})
        for (auto& c : *s)
            if (c == '~') c = '-';
    return t;
}

std::vector<YtTrack> list(const std::string& url)
{
    std::vector<YtTrack> out;
    std::string json;
    DWORD code = 1;
    run(ytdlp_cmd(L"--flat-playlist -J " + q(widen(url))), json, 180000, &code);
    Json root;
    JsonParser ps{json.data(), json.data() + json.size()};
    if (json.empty() || !ps.value(root) || root.kind != Json::Obj) return out;
    if (const Json* entries = root.get("entries"); entries && entries->kind == Json::Arr) {
        for (const Json& e : entries->arr) {
            if (e.kind != Json::Obj) continue;
            YtTrack t = track_from(e);
            // Skip deleted / private videos in playlists.
            if (t.id.size() == 11 && t.title != "[Deleted video]" && t.title != "[Private video]") out.push_back(std::move(t));
        }
    } else {
        YtTrack t = track_from(root);
        if (!t.id.empty()) out.push_back(std::move(t));
    }
    return out;
}

// ---- disk cache -----------------------------------------------------------------------------
void prune_cache()
{
    struct F { std::wstring path; unsigned long long size; FILETIME used; };
    std::vector<F> files;
    unsigned long long total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_cache + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const unsigned long long sz = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        files.push_back({g_cache + L"\\" + fd.cFileName, sz, fd.ftLastWriteTime});
        total += sz;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    const unsigned long long limit = (unsigned long long)std::max(0, g_cfg.cache_mb) << 20;
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return CompareFileTime(&a.used, &b.used) < 0; });
    for (const F& f : files) {
        if (total <= limit) break;
        if (DeleteFileW(f.path.c_str())) total -= f.size;
    }
}

void cacher()
{
    for (;;) {
        std::string id;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_quit || !g_queue.empty(); });
            if (g_quit) return;
            id = g_queue.front();
            g_queue.pop_front();
        }
        if (id.empty() || id.rfind("sc:", 0) == 0) continue;
        std::wstring have;
        if (yt_cached(id, have)) continue;
        std::string out;
        DWORD code = 1;
        run(ytdlp_cmd(L"--extractor-args \"youtube:player_client=visionos,tv\" -f \"234/bestaudio[ext=m4a]/bestaudio[ext=webm]/bestaudio/best\" --no-playlist --no-mtime --no-check-certificates --socket-timeout 10 --concurrent-fragments 4 -o " + q(g_cache + L"\\%(id)s.%(ext)s") + L" " +
                      q(L"https://www.youtube.com/watch?v=" + widen(id))),
            out, 600000, &code, true);
        if (yt_cached(id, have)) prune_cache();
    }
}

void setup(std::vector<std::string> urls, std::function<void(int, std::vector<YtTrack>)> on_list)
{
    if (!ensure_tools()) {
        L("youtube: the tools aren't available, so the YouTube playlists can't play (see the lines above)");
        for (size_t i = 0; i < urls.size(); ++i) on_list((int)i, {});
        return;
    }
    g_ready = true;
    if (g_cfg.cache_mb > 0) g_cacher = std::thread(cacher);
    for (size_t i = 0; i < urls.size() && !g_quit; ++i) {
        L("youtube: reading %s", urls[i].c_str());
        auto tracks = list(urls[i]);
        L("youtube: %zu song(s) in %s", tracks.size(), urls[i].c_str());
        on_list((int)i, std::move(tracks));
    }
}

} // namespace

static std::mutex g_resolve_tools_mu;
static std::mutex g_vis_mu;
static std::string g_visitor_data;
static std::mutex g_sc_cid_mu;
static std::string g_sc_cid;
static std::atomic<bool> g_fast_clients_inited{false};

namespace {

std::string url_enc_utf8(const std::string& s)
{
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            char hex[8];
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

std::string json_esc_utf8(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back((char)c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') {}
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20) out.push_back((char)c);
    }
    return out;
}

std::string norm_alnum_ascii(std::string_view sv)
{
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        if (c >= 'A' && c <= 'Z') out.push_back(char(c - 'A' + 'a'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out.push_back((char)c);
    }
    return out;
}

bool parse_json_doc(const std::string& raw, Json& root)
{
    if (raw.empty()) return false;
    JsonParser ps{raw.data(), raw.data() + raw.size()};
    return ps.value(root);
}

bool http_req_utf8(const std::wstring& full_url,
                   const wchar_t* method,
                   const wchar_t* extra_hdrs,
                   const std::string& post_body,
                   std::string& out_body,
                   DWORD* out_status = nullptr,
                   DWORD timeout_ms = 3500,
                   size_t max_bytes = 3 * 1024 * 1024)
{
    out_body.clear();
    if (out_status) *out_status = 0;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    std::vector<wchar_t> path_buf(4096, 0);
    std::vector<wchar_t> extra_buf(4096, 0);
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path_buf.data();
    uc.dwUrlPathLength = (DWORD)(path_buf.size() - 1);
    uc.lpszExtraInfo = extra_buf.data();
    uc.dwExtraInfoLength = (DWORD)(extra_buf.size() - 1);
    if (!WinHttpCrackUrl(full_url.c_str(), 0, 0, &uc)) return false;

    std::wstring req_path = std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) +
                            std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (req_path.empty()) req_path = L"/";

    HINTERNET ses = WinHttpOpen(
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!ses) return false;
    WinHttpSetTimeouts(ses, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    bool ok = false;
    if (HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0)) {
        const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        if (HINTERNET req = WinHttpOpenRequest(con, method ? method : L"GET", req_path.c_str(),
                                               nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags)) {
            const void* body_ptr = post_body.empty() ? WINHTTP_NO_REQUEST_DATA : post_body.data();
            const DWORD body_len = (DWORD)post_body.size();
            if (WinHttpSendRequest(req,
                                   extra_hdrs ? extra_hdrs : WINHTTP_NO_ADDITIONAL_HEADERS,
                                   extra_hdrs ? (DWORD)-1L : 0,
                                   const_cast<void*>(body_ptr), body_len, body_len, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, ssz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
                if (out_status) *out_status = status;
                if (status >= 200 && status < 300) {
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                        const size_t old = out_body.size();
                        if (old + avail > max_bytes) break;
                        out_body.resize(old + avail);
                        DWORD got = 0;
                        if (WinHttpReadData(req, out_body.data() + old, avail, &got)) {
                            out_body.resize(old + got);
                        } else {
                            out_body.resize(old);
                            break;
                        }
                    }
                    ok = !out_body.empty();
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok;
}

double parse_clock_dur_s(const std::string& ts)
{
    if (ts.empty() || ts.size() > 12) return 0.0;
    unsigned parts[3] = {0, 0, 0};
    int n_parts = 0;
    size_t c0 = 0;
    while (c0 < ts.size() && n_parts < 3) {
        size_t cl = ts.find(':', c0);
        std::string sub = (cl == std::string::npos) ? ts.substr(c0) : ts.substr(c0, cl - c0);
        if (sub.empty()) return 0.0;
        for (char ch : sub) {
            if (ch < '0' || ch > '9') return 0.0;
        }
        parts[n_parts++] = (unsigned)std::strtoul(sub.c_str(), nullptr, 10);
        if (cl == std::string::npos) break;
        c0 = cl + 1;
    }
    if (n_parts == 2 && parts[1] < 60u) return double(parts[0] * 60u + parts[1]);
    if (n_parts == 3 && parts[1] < 60u && parts[2] < 60u) return double(parts[0] * 3600u + parts[1] * 60u + parts[2]);
    return 0.0;
}

std::string upgrade_sc_art(std::string u)
{
    const auto p = u.find("-large.");
    if (p != std::string::npos) u.replace(p, 7, "-t300x300.");
    return u;
}

bool sc_track_from_json(const Json& j, YtTrack& out)
{
    if (j.kind != Json::Obj) return false;
    const uint64_t tid = (uint64_t)(j.n("id") + 0.5);
    std::string title = j.s("title");
    if (tid == 0 || title.empty()) return false;

    const std::string policy = j.s("policy");
    const double dur_ms = j.n("duration");
    const double full_ms = j.n("full_duration");
    if (policy == "SNIP" || policy == "BLOCK") return false;
    if (dur_ms > 0.0 && dur_ms <= 31000.0 && full_ms > 45000.0) return false;

    std::string best_prog, best_hls;
    if (const Json* media = j.get("media"); media && media->kind == Json::Obj) {
        if (const Json* tcs = media->get("transcodings"); tcs && tcs->kind == Json::Arr) {
            for (const Json& tc : tcs->arr) {
                if (tc.kind != Json::Obj) continue;
                const std::string u = tc.s("url");
                if (u.empty()) continue;
                if (tc.get("snipped") && tc.get("snipped")->kind == Json::Bool && tc.get("snipped")->num != 0) continue;
                std::string proto, mime;
                if (const Json* fmt = tc.get("format"); fmt && fmt->kind == Json::Obj) {
                    proto = fmt->s("protocol");
                    mime = fmt->s("mime_type");
                }
                if (proto.find("encrypted") != std::string::npos) continue;
                if (proto == "progressive" && best_prog.empty()) {
                    best_prog = u;
                } else if (proto == "hls") {
                    if (best_hls.empty() || mime.find("audio/mpeg") != std::string::npos) {
                        best_hls = u;
                    }
                }
            }
        }
    }
    const std::string chosen_tc = !best_prog.empty() ? best_prog : best_hls;
    if (chosen_tc.empty()) return false;

    std::string artist;
    std::string art_url = upgrade_sc_art(j.s("artwork_url"));
    if (const Json* pub = j.get("publisher_metadata"); pub && pub->kind == Json::Obj) {
        artist = pub->s("artist");
    }
    if (const Json* usr = j.get("user"); usr && usr->kind == Json::Obj) {
        if (artist.empty()) artist = usr->s("username");
        if (art_url.empty()) art_url = upgrade_sc_art(usr->s("avatar_url"));
    }
    const size_t dash = title.find(" - ");
    if (dash != std::string::npos && dash > 1 && dash + 3 < title.size()) {
        const std::string lhs = title.substr(0, dash);
        const std::string rhs = title.substr(dash + 3);
        if (artist.empty() || norm_alnum_ascii(lhs) == norm_alnum_ascii(artist)) {
            if (artist.empty()) artist = lhs;
            title = rhs;
        }
    }
    for (auto* s : {&title, &artist}) {
        for (char& c : *s) if (c == '~') c = '-';
    }

    out = YtTrack{};
    out.id = "sc:" + std::to_string(tid);
    out.title = std::move(title);
    out.artist = std::move(artist);
    out.duration = (dur_ms > 0.0) ? (dur_ms / 1000.0) : 0.0;
    out.sc_transcoding_url = chosen_tc;
    out.sc_track_auth = j.s("track_authorization");
    out.art_url = std::move(art_url);
    return true;
}

std::string get_youtube_visitor_id(bool force_refresh)
{
    {
        std::lock_guard<std::mutex> lk(g_vis_mu);
        if (!force_refresh && !g_visitor_data.empty()) return g_visitor_data;
    }
    std::string fresh;
    std::string resp;
    if (http_req_utf8(L"https://www.youtube.com/youtubei/v1/visitor_id?prettyPrint=false",
                      L"POST", L"Content-Type: application/json\r\nOrigin: https://www.youtube.com\r\n",
                      "{\"context\":{\"client\":{\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.02\"}}}",
                      resp, nullptr, 2500)) {
        Json root;
        if (parse_json_doc(resp, root) && root.kind == Json::Obj) {
            if (const Json* rc = root.get("responseContext"); rc && rc->kind == Json::Obj) {
                fresh = rc->s("visitorData");
            }
        }
    }
    if (fresh.empty()) {
        std::string sw;
        if (http_req_utf8(L"https://www.youtube.com/sw.js_data", L"GET", nullptr, {}, sw, nullptr, 2500)) {
            const size_t p = sw.find("\"Cg");
            if (p != std::string::npos) {
                const size_t e = sw.find('"', p + 1);
                if (e != std::string::npos && e - (p + 1) >= 16 && e - (p + 1) <= 512) {
                    fresh = sw.substr(p + 1, e - (p + 1));
                }
            }
        }
    }
    std::lock_guard<std::mutex> lk(g_vis_mu);
    if (!fresh.empty()) g_visitor_data = fresh;
    return g_visitor_data;
}

bool yt_extract_visionos_hls_http(const std::string& video_id, std::string& out_url)
{
    out_url.clear();
    if (video_id.size() != 11) return false;

    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::string vis = get_youtube_visitor_id(attempt > 0);
        std::wstring hdrs =
            L"Content-Type: application/json\r\n"
            L"User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15\r\n"
            L"X-Youtube-Client-Name: 101\r\n"
            L"X-Youtube-Client-Version: 1.02\r\n"
            L"Origin: https://www.youtube.com\r\n";
        if (!vis.empty()) {
            hdrs += L"X-Goog-Visitor-Id: " + widen(vis) + L"\r\n";
        }
        const std::string body =
            "{\"context\":{\"client\":{\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.02\","
            "\"deviceMake\":\"Apple\",\"deviceModel\":\"RealityDevice17,1\","
            "\"userAgent\":\"Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15\","
            "\"osName\":\"visionOS\",\"osVersion\":\"26.5.23O471\",\"hl\":\"en\",\"timeZone\":\"UTC\",\"utcOffsetMinutes\":0}},"
            "\"videoId\":\"" + json_esc_utf8(video_id) + "\","
            "\"playbackContext\":{\"contentPlaybackContext\":{\"html5Preference\":\"HTML5_PREF_WANTS\"}},"
            "\"contentCheckOk\":true,\"racyCheckOk\":true}";

        std::string resp;
        DWORD status = 0;
        if (!http_req_utf8(L"https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
                           L"POST", hdrs.c_str(), body, resp, &status, 3000)) {
            if (attempt == 0) continue;
            return false;
        }
        Json root;
        if (!parse_json_doc(resp, root) || root.kind != Json::Obj) return false;
        std::string hls_manifest;
        if (const Json* sd = root.get("streamingData"); sd && sd->kind == Json::Obj) {
            hls_manifest = sd->s("hlsManifestUrl");
        }
        if (hls_manifest.empty()) {
            if (attempt == 0) continue;
            return false;
        }

        // Fetch master M3U8 (~80ms) and extract direct itag/234 (high-bitrate AAC audio-only) rendition URL
        // so ffmpeg opens the audio segments immediately in ~320ms without probing video variants!
        std::string m3u;
        if (http_req_utf8(widen(hls_manifest), L"GET", nullptr, {}, m3u, nullptr, 2500, 512 * 1024) && !m3u.empty()) {
            auto find_itag_uri = [&](const char* itag_needle) -> std::string {
                size_t scan = 0;
                while (scan < m3u.size()) {
                    size_t u0 = m3u.find("URI=\"", scan);
                    if (u0 == std::string::npos) break;
                    u0 += 5;
                    size_t u1 = m3u.find('"', u0);
                    if (u1 == std::string::npos) break;
                    std::string cand = m3u.substr(u0, u1 - u0);
                    if (cand.find(itag_needle) != std::string::npos) return cand;
                    scan = u1 + 1;
                }
                return {};
            };
            std::string u234 = find_itag_uri("/itag/234/");
            if (u234.empty()) u234 = find_itag_uri("/itag/233/");
            if (u234.empty()) {
                size_t p = m3u.find("TYPE=AUDIO");
                if (p != std::string::npos) {
                    size_t nl = m3u.find('\n', p);
                    std::string line = m3u.substr(p, nl == std::string::npos ? std::string::npos : (nl - p));
                    size_t u0 = line.find("URI=\"");
                    if (u0 != std::string::npos) {
                        u0 += 5;
                        size_t u1 = line.find('"', u0);
                        if (u1 != std::string::npos) u234 = line.substr(u0, u1 - u0);
                    }
                }
            }
            out_url = !u234.empty() ? std::move(u234) : std::move(hls_manifest);
        } else {
            out_url = std::move(hls_manifest);
        }
        return !out_url.empty();
    }
    return false;
}

bool sc_mint_stream_url(YtTrack& track)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::string cid = sc_get_client_id(attempt > 0);
        if (cid.empty()) return false;

        if (track.sc_transcoding_url.empty() && track.id.rfind("sc:", 0) == 0) {
            const std::string tid = track.id.substr(3);
            std::string tr_js;
            DWORD st = 0;
            if (http_req_utf8(widen("https://api-v2.soundcloud.com/tracks/" + tid + "?client_id=" + url_enc_utf8(cid)),
                              L"GET", nullptr, {}, tr_js, &st, 2800)) {
                Json tj;
                YtTrack hydrated;
                if (parse_json_doc(tr_js, tj) && sc_track_from_json(tj, hydrated)) {
                    track.sc_transcoding_url = hydrated.sc_transcoding_url;
                    track.sc_track_auth = hydrated.sc_track_auth;
                    if (track.duration <= 0.1) track.duration = hydrated.duration;
                    if (track.art_url.empty()) track.art_url = hydrated.art_url;
                }
            } else if ((st == 401 || st == 403) && attempt == 0) {
                continue;
            }
        }
        if (track.sc_transcoding_url.empty()) return false;

        const char sep = (track.sc_transcoding_url.find('?') == std::string::npos) ? '?' : '&';
        std::string req_url = track.sc_transcoding_url + sep + "client_id=" + url_enc_utf8(cid);
        if (!track.sc_track_auth.empty()) {
            req_url += "&track_authorization=" + url_enc_utf8(track.sc_track_auth);
        }
        std::string body;
        DWORD st = 0;
        if (!http_req_utf8(widen(req_url), L"GET", nullptr, {}, body, &st, 2500)) {
            if ((st == 401 || st == 403) && attempt == 0) continue;
            return false;
        }
        Json root;
        if (parse_json_doc(body, root) && root.kind == Json::Obj) {
            std::string u = root.s("url");
            if (!u.empty()) {
                track.stream_url = std::move(u);
                track.stream_url_tick_ms = GetTickCount64();
                return true;
            }
        }
    }
    return false;
}

// Fast YouTube Music WEB_REMIX JSON search (~350-480ms, official studio audio tracks matching Spotify/Apple Music ISRCs!)
bool fast_ytm_search_http(LogFn log, const std::string& raw_query, std::vector<YtTrack>& out_tracks, double hint_dur_s)
{
    if (raw_query.rfind("ytsearch", 0) != 0) return false;
    const auto colon = raw_query.find(':');
    if (colon == std::string::npos) return false;
    std::string term = raw_query.substr(colon + 1);
    while (!term.empty() && term.front() == ' ') term.erase(term.begin());
    // Strip trailing " official audio" since YouTube Music's Songs shelf already searches official audio tracks
    {
        std::string low = term;
        for (char& c : low) c = (char)std::tolower((unsigned char)c);
        const char* suf = " official audio";
        const size_t slen = std::strlen(suf);
        if (low.size() > slen + 2 && low.compare(low.size() - slen, slen, suf) == 0) {
            term.resize(term.size() - slen);
        }
    }
    if (term.empty()) return false;

    std::string want_artist, want_title = term;
    const size_t dash = term.find(" - ");
    if (dash != std::string::npos) {
        want_artist = term.substr(0, dash);
        want_title = term.substr(dash + 3);
    }
    const std::string na_artist = norm_alnum_ascii(want_artist);
    const std::string na_title  = norm_alnum_ascii(want_title);
    std::string low_term = term;
    for (char& c : low_term) c = (char)std::tolower((unsigned char)c);

    for (int pass = 0; pass < 2; ++pass) {
        std::string body = "{\"context\":{\"client\":{\"clientName\":\"WEB_REMIX\",\"clientVersion\":\"1.20241218.01.00\",\"hl\":\"en\",\"gl\":\"US\"}},"
                           "\"query\":\"" + json_esc_utf8(term) + "\"";
        if (pass == 0) {
            // Protobuf Songs-only filter on pass 0; unfiltered YouTube Music search on pass 1 (catches remixes/leaks/mixes)
            body += ",\"params\":\"EgWKAQIIAWoKEAkQBRAKEAMQBA==\"";
        }
        body += "}";

        std::string resp;
        if (!http_req_utf8(L"https://music.youtube.com/youtubei/v1/search?prettyPrint=false",
                           L"POST", L"Content-Type: application/json\r\nOrigin: https://music.youtube.com\r\n",
                           body, resp, nullptr, 2800)) {
            continue;
        }
        Json root;
        if (!parse_json_doc(resp, root) || root.kind != Json::Obj) continue;

        struct FoundItem {
            std::string vid;
            std::string title;
            std::string artist;
            double dur = 0.0;
            double score = 1e9;
        };
        std::vector<const Json*> renderers;
        std::function<void(const Json&)> collect = [&](const Json& node) {
            if (renderers.size() >= 12 || node.kind != Json::Obj && node.kind != Json::Arr) return;
            if (node.kind == Json::Obj) {
                if (const Json* r = node.get("musicResponsiveListItemRenderer"); r && r->kind == Json::Obj) {
                    renderers.push_back(r);
                    return;
                }
                for (const auto& kv : node.obj) collect(kv.second);
            } else if (node.kind == Json::Arr) {
                for (const auto& el : node.arr) collect(el);
            }
        };
        collect(root);

        FoundItem best;
        for (size_t idx = 0; idx < renderers.size(); ++idx) {
            const Json& r = *renderers[idx];
            std::string vid;
            if (const Json* pid = r.get("playlistItemData"); pid && pid->kind == Json::Obj) {
                vid = pid->s("videoId");
            }
            if (vid.size() != 11) continue;

            std::string col0, col1;
            double dur = 0.0;
            if (const Json* fcols = r.get("flexColumns"); fcols && fcols->kind == Json::Arr) {
                for (size_t ci = 0; ci < fcols->arr.size() && ci < 2; ++ci) {
                    const Json* fc = fcols->arr[ci].get("musicResponsiveListItemFlexColumnRenderer");
                    const Json* tx = fc ? fc->get("text") : nullptr;
                    const Json* runs = tx ? tx->get("runs") : nullptr;
                    if (!runs || runs->kind != Json::Arr) continue;
                    std::string joined;
                    for (const Json& rn : runs->arr) {
                        const std::string piece = rn.s("text");
                        joined += piece;
                        if (ci == 1) {
                            const double d = parse_clock_dur_s(piece);
                            if (d > 5.0) dur = d;
                        }
                    }
                    if (ci == 0) col0 = std::move(joined);
                    else col1 = std::move(joined);
                }
            }
            const std::string nc0 = norm_alnum_ascii(col0);
            const std::string nc1 = norm_alnum_ascii(col1);
            std::string low_all = col0 + " " + col1;
            for (char& c : low_all) c = (char)std::tolower((unsigned char)c);

            double score = double(idx) * 1.6;
            if (hint_dur_s > 5.0 && dur > 5.0) {
                score += std::fabs(dur - hint_dur_s) * 1.35;
            }
            if (!na_title.empty() && !nc0.empty()) {
                if (nc0 == na_title) score -= 24.0;
                else if (nc0.find(na_title) != std::string::npos || na_title.find(nc0) != std::string::npos) score -= 12.0;
                else score += 22.0;
            }
            if (!na_artist.empty() && !nc1.empty()) {
                if (nc1.find(na_artist) != std::string::npos) score -= 14.0;
                else score += 16.0;
            }
            for (const char* bad : {"slowed", "reverb", "nightcore", "karaoke", "8d audio", "1 hour", "instrumental", "acapella"}) {
                if (low_term.find(bad) == std::string::npos && low_all.find(bad) != std::string::npos) {
                    score += 75.0;
                }
            }
            if (score < best.score) {
                best.vid = std::move(vid);
                best.title = std::move(col0);
                best.dur = dur;
                best.score = score;
            }
        }
        if (!best.vid.empty() && (pass == 1 || best.score < 28.0)) {
            YtTrack t;
            t.id = std::move(best.vid);
            t.title = std::move(best.title);
            t.artist = want_artist;
            t.duration = best.dur;
            out_tracks.push_back(std::move(t));
            if (log) {
                log("youtube: YTM fast search '%s' -> %s (%.0fs, hint=%.0fs, pass=%d)",
                    term.c_str(), out_tracks[0].id.c_str(), out_tracks[0].duration, hint_dur_s, pass);
            }
            return true;
        }
    }
    return false;
}

} // namespace

void yt_init_fast_clients(LogFn log, const std::wstring& dir)
{
    {
        std::lock_guard<std::mutex> tlk(g_resolve_tools_mu);
        if (!g_log && log) g_log = log;
        if (g_tools.empty() && !dir.empty()) {
            g_cfg.dir = dir;
            g_tools = dir + L"\\tools";
            g_cache = dir + L"\\cache";
            CreateDirectoryW(g_tools.c_str(), nullptr);
            CreateDirectoryW(g_cache.c_str(), nullptr);
        }
    }
    if (g_fast_clients_inited.exchange(true)) return;
    std::thread([]() {
        get_youtube_visitor_id(false);
        sc_get_client_id(false);
    }).detach();
}

std::string sc_get_client_id(bool force_refresh)
{
    static constexpr const char* kSeedScCid = "wWpjnJprPZHR7iMxKjkXiVEcOEGPrC6t";
    std::wstring cid_file;
    {
        std::lock_guard<std::mutex> tlk(g_resolve_tools_mu);
        if (!g_tools.empty()) cid_file = g_tools + L"\\sc_cid.txt";
    }
    {
        std::lock_guard<std::mutex> lk(g_sc_cid_mu);
        if (!force_refresh) {
            if (!g_sc_cid.empty()) return g_sc_cid;
            if (!cid_file.empty()) {
                if (FILE* f = _wfopen(cid_file.c_str(), L"rb")) {
                    char buf[128]{};
                    if (std::fgets(buf, sizeof(buf), f)) {
                        std::string s(buf);
                        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
                        if (s.size() == 32) g_sc_cid = s;
                    }
                    std::fclose(f);
                }
            }
            if (g_sc_cid.empty()) g_sc_cid = kSeedScCid;
            return g_sc_cid;
        }
    }

    // Refresh SoundCloud web client_id dynamically from a-v2.sndcdn.com JS bundles
    std::string discovered;
    std::string html;
    if (http_req_utf8(L"https://soundcloud.com/discover", L"GET", nullptr, {}, html, nullptr, 3500)) {
        std::vector<std::string> js_urls;
        size_t p = 0;
        while (p < html.size()) {
            size_t u0 = html.find("https://a-v2.sndcdn.com/assets/", p);
            if (u0 == std::string::npos) break;
            size_t u1 = html.find(".js", u0);
            if (u1 == std::string::npos || u1 - u0 > 140) { p = u0 + 31; continue; }
            js_urls.push_back(html.substr(u0, u1 + 3 - u0));
            p = u1 + 3;
        }
        for (int i = (int)js_urls.size() - 1; i >= 0 && i >= (int)js_urls.size() - 5 && discovered.empty(); --i) {
            std::string js;
            if (!http_req_utf8(widen(js_urls[i]), L"GET", nullptr, {}, js, nullptr, 3500, 6 * 1024 * 1024)) continue;
            for (const char* pat : {"client_id:\"", "client_id : \""}) {
                size_t cp = js.find(pat);
                while (cp != std::string::npos) {
                    cp += std::strlen(pat);
                    if (cp + 33 <= js.size() && js[cp + 32] == '"') {
                        std::string cand = js.substr(cp, 32);
                        bool alnum = true;
                        for (unsigned char ch : cand) {
                            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))) {
                                alnum = false;
                                break;
                            }
                        }
                        if (alnum) {
                            discovered = std::move(cand);
                            break;
                        }
                    }
                    cp = js.find(pat, cp);
                }
                if (!discovered.empty()) break;
            }
        }
    }
    std::lock_guard<std::mutex> lk(g_sc_cid_mu);
    if (!discovered.empty()) {
        g_sc_cid = discovered;
        if (!cid_file.empty()) {
            if (FILE* fw = _wfopen(cid_file.c_str(), L"wb")) {
                std::fprintf(fw, "%s\n", g_sc_cid.c_str());
                std::fclose(fw);
            }
        }
        L("soundcloud: refreshed API v2 client_id (%s)", g_sc_cid.c_str());
    } else if (g_sc_cid.empty()) {
        g_sc_cid = kSeedScCid;
    }
    return g_sc_cid;
}

bool sc_search_track_http(LogFn log, const std::string& artist, const std::string& title, double hint_dur_s, YtTrack& out_track)
{
    const std::string q_str = artist.empty() ? title : (artist + " " + title);
    if (q_str.empty()) return false;
    const std::string na_t = norm_alnum_ascii(title);
    const std::string na_a = norm_alnum_ascii(artist);
    std::string low_q = q_str;
    for (char& c : low_q) c = (char)std::tolower((unsigned char)c);

    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::string cid = sc_get_client_id(attempt > 0);
        std::string resp;
        DWORD st = 0;
        const std::string url = "https://api-v2.soundcloud.com/search/tracks?q=" + url_enc_utf8(q_str) +
                                "&limit=8&client_id=" + url_enc_utf8(cid);
        if (!http_req_utf8(widen(url), L"GET", nullptr, {}, resp, &st, 2800)) {
            if ((st == 401 || st == 403) && attempt == 0) continue;
            return false;
        }
        Json root;
        if (!parse_json_doc(resp, root) || root.kind != Json::Obj) return false;
        const Json* coll = root.get("collection");
        if (!coll || coll->kind != Json::Arr) return false;

        double best_score = 1e9;
        YtTrack best;
        for (size_t i = 0; i < coll->arr.size(); ++i) {
            YtTrack cand;
            if (!sc_track_from_json(coll->arr[i], cand)) continue;
            if (cand.duration > 0.0 && cand.duration < 35.0 && (hint_dur_s <= 0.0 || hint_dur_s > 45.0)) continue;
            const std::string ct = norm_alnum_ascii(cand.title);
            const std::string ca = norm_alnum_ascii(cand.artist);
            std::string low_cand = cand.artist + " " + cand.title;
            for (char& c : low_cand) c = (char)std::tolower((unsigned char)c);

            double score = double(i) * 2.0;
            if (hint_dur_s > 5.0 && cand.duration > 5.0) {
                const double diff = std::fabs(cand.duration - hint_dur_s);
                if (diff > 20.0) score += 35.0;
                score += diff * 1.4;
            }
            if (!na_t.empty() && !ct.empty()) {
                if (ct == na_t) score -= 22.0;
                else if (ct.find(na_t) != std::string::npos || na_t.find(ct) != std::string::npos) score -= 10.0;
                else score += 25.0;
            }
            if (!na_a.empty() && !ca.empty()) {
                if (ca.find(na_a) != std::string::npos || na_a.find(ca) != std::string::npos) score -= 12.0;
            }
            for (const char* bad : {"slowed", "reverb", "nightcore", "karaoke", "instrumental"}) {
                if (low_q.find(bad) == std::string::npos && low_cand.find(bad) != std::string::npos) score += 60.0;
            }
            if (score < best_score) {
                best_score = score;
                best = std::move(cand);
            }
        }
        if (!best.id.empty() && best_score < 32.0) {
            out_track = std::move(best);
            if (log) {
                log("soundcloud: resolved '%s' -> %s (%s - %s, %.0fs)",
                    q_str.c_str(), out_track.id.c_str(), out_track.artist.c_str(), out_track.title.c_str(), out_track.duration);
            }
            return true;
        }
        return false;
    }
    return false;
}

static void sc_hydrate_playlist_tracks(const Json& tracks_arr, const std::string& cid, std::vector<YtTrack>& out_tracks)
{
    if (tracks_arr.kind != Json::Arr) return;
    struct Slot {
        uint64_t stub_id = 0;
        YtTrack track;
        bool ready = false;
    };
    std::vector<Slot> slots;
    std::vector<uint64_t> missing_ids;
    slots.reserve(std::min<size_t>(tracks_arr.arr.size(), 1024));
    for (size_t i = 0; i < tracks_arr.arr.size() && slots.size() < 1024; ++i) {
        const Json& el = tracks_arr.arr[i];
        if (el.kind != Json::Obj) continue;
        YtTrack tr;
        if (sc_track_from_json(el, tr)) {
            slots.push_back({0, std::move(tr), true});
        } else if (el.s("title").empty()) {
            const uint64_t tid = (uint64_t)(el.n("id") + 0.5);
            if (tid != 0) {
                slots.push_back({tid, {}, false});
                missing_ids.push_back(tid);
            }
        }
    }
    // Hydrate SoundCloud stub track objects in batches of 45 via /tracks?ids=...
    std::map<uint64_t, YtTrack> hydrated;
    for (size_t off = 0; off < missing_ids.size(); off += 45) {
        std::string ids_csv;
        for (size_t k = off; k < missing_ids.size() && k < off + 45; ++k) {
            if (!ids_csv.empty()) ids_csv.push_back(',');
            ids_csv += std::to_string(missing_ids[k]);
        }
        std::string resp;
        if (!http_req_utf8(widen("https://api-v2.soundcloud.com/tracks?ids=" + url_enc_utf8(ids_csv) +
                                 "&client_id=" + url_enc_utf8(cid)),
                           L"GET", nullptr, {}, resp, nullptr, 3500)) {
            continue;
        }
        Json arr;
        if (!parse_json_doc(resp, arr) || arr.kind != Json::Arr) continue;
        for (const Json& tj : arr.arr) {
            const uint64_t tid = (uint64_t)(tj.n("id") + 0.5);
            YtTrack tr;
            if (tid != 0 && sc_track_from_json(tj, tr)) {
                hydrated[tid] = std::move(tr);
            }
        }
    }
    for (auto& sl : slots) {
        if (sl.ready) {
            out_tracks.push_back(std::move(sl.track));
        } else if (sl.stub_id != 0) {
            auto it = hydrated.find(sl.stub_id);
            if (it != hydrated.end()) out_tracks.push_back(it->second);
        }
    }
}

bool sc_fetch_artist_catalog(LogFn log, const std::string& artist_query, std::string& out_canonical_artist,
                             std::vector<YtTrack>& out_top_tracks, std::vector<ScAlbumInfo>& out_albums)
{
    out_top_tracks.clear();
    out_albums.clear();
    if (artist_query.empty()) return false;
    const std::string want_na = norm_alnum_ascii(artist_query);

    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::string cid = sc_get_client_id(attempt > 0);
        std::string uresp;
        DWORD st = 0;
        if (!http_req_utf8(widen("https://api-v2.soundcloud.com/search/users?q=" + url_enc_utf8(artist_query) +
                                 "&limit=6&client_id=" + url_enc_utf8(cid)),
                           L"GET", nullptr, {}, uresp, &st, 3000)) {
            if ((st == 401 || st == 403) && attempt == 0) continue;
            return false;
        }
        Json uroot;
        if (!parse_json_doc(uresp, uroot) || uroot.kind != Json::Obj) return false;
        const Json* ucoll = uroot.get("collection");
        if (!ucoll || ucoll->kind != Json::Arr || ucoll->arr.empty()) return false;

        uint64_t best_uid = 0;
        std::string best_uname;
        double best_uscore = -1e9;
        for (size_t i = 0; i < ucoll->arr.size(); ++i) {
            const Json& u = ucoll->arr[i];
            if (u.kind != Json::Obj) continue;
            const uint64_t uid = (uint64_t)(u.n("id") + 0.5);
            const std::string uname = u.s("username");
            const double tr_cnt = u.n("track_count");
            if (uid == 0 || uname.empty() || tr_cnt < 1.0) continue;
            const std::string nu = norm_alnum_ascii(uname);
            double sc = std::log10(std::max(1.0, u.n("followers_count") + 1.0)) * 4.0 - double(i) * 2.0;
            if (!want_na.empty() && !nu.empty()) {
                if (nu == want_na) sc += 50.0;
                else if (nu.find(want_na) != std::string::npos || want_na.find(nu) != std::string::npos) sc += 22.0;
                else sc -= 30.0;
            }
            if (sc > best_uscore) {
                best_uscore = sc;
                best_uid = uid;
                best_uname = uname;
            }
        }
        if (best_uid == 0) return false;
        out_canonical_artist = best_uname;

        // Fetch artist's SoundCloud Popular Tracks (already includes media.transcodings + track_authorization!)
        std::string tresp;
        if (http_req_utf8(widen("https://api-v2.soundcloud.com/users/" + std::to_string(best_uid) +
                                "/toptracks?limit=30&client_id=" + url_enc_utf8(cid)),
                          L"GET", nullptr, {}, tresp, nullptr, 3200)) {
            Json troot;
            if (parse_json_doc(tresp, troot) && troot.kind == Json::Obj) {
                if (const Json* tcoll = troot.get("collection"); tcoll && tcoll->kind == Json::Arr) {
                    std::vector<std::string> seen;
                    for (const Json& tj : tcoll->arr) {
                        if (out_top_tracks.size() >= 24) break;
                        YtTrack tr;
                        if (!sc_track_from_json(tj, tr)) continue;
                        if (tr.artist.empty()) tr.artist = best_uname;
                        const std::string nt = norm_alnum_ascii(tr.title);
                        if (!nt.empty() && std::find(seen.begin(), seen.end(), nt) != seen.end()) continue;
                        if (!nt.empty()) seen.push_back(nt);
                        out_top_tracks.push_back(std::move(tr));
                    }
                }
            }
        }

        // Fetch artist's SoundCloud Albums & EPs/Playlists
        for (const char* ep : {"/albums?limit=16", "/playlists_without_albums?limit=10"}) {
            if (out_albums.size() >= 16) break;
            std::string aresp;
            if (!http_req_utf8(widen("https://api-v2.soundcloud.com/users/" + std::to_string(best_uid) +
                                     ep + "&client_id=" + url_enc_utf8(cid)),
                               L"GET", nullptr, {}, aresp, nullptr, 3000)) {
                continue;
            }
            Json aroot;
            if (!parse_json_doc(aresp, aroot) || aroot.kind != Json::Obj) continue;
            const Json* acoll = aroot.get("collection");
            if (!acoll || acoll->kind != Json::Arr) continue;
            for (const Json& aj : acoll->arr) {
                if (out_albums.size() >= 16) break;
                if (aj.kind != Json::Obj) continue;
                const uint64_t pid = (uint64_t)(aj.n("id") + 0.5);
                const std::string atitle = aj.s("title");
                const uint32_t tcnt = (uint32_t)(aj.n("track_count") + 0.5);
                if (pid == 0 || atitle.empty() || tcnt == 0) continue;
                ScAlbumInfo info;
                info.sc_playlist_id = pid;
                info.title = atitle;
                info.track_count = tcnt;
                std::string dt = aj.s("release_date");
                if (dt.empty()) dt = aj.s("display_date");
                if (dt.empty()) dt = aj.s("created_at");
                if (dt.size() >= 4) info.year = dt.substr(0, 4);
                info.artwork_url = upgrade_sc_art(aj.s("artwork_url"));
                if (info.artwork_url.empty()) {
                    if (const Json* trs = aj.get("tracks"); trs && trs->kind == Json::Arr) {
                        for (const Json& t0 : trs->arr) {
                            std::string ta = upgrade_sc_art(t0.s("artwork_url"));
                            if (!ta.empty()) { info.artwork_url = std::move(ta); break; }
                        }
                    }
                }
                out_albums.push_back(std::move(info));
            }
        }
        if (log) {
            log("soundcloud: artist '%s' (uid=%llu) -> %zu full songs, %zu albums",
                out_canonical_artist.c_str(), (unsigned long long)best_uid, out_top_tracks.size(), out_albums.size());
        }
        return !out_top_tracks.empty() || !out_albums.empty();
    }
    return false;
}

bool sc_fetch_album_tracks(LogFn log, uint64_t sc_playlist_id, std::string& out_album_title,
                           std::string& out_art_url, std::vector<YtTrack>& out_tracks)
{
    out_tracks.clear();
    if (sc_playlist_id == 0) return false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::string cid = sc_get_client_id(attempt > 0);
        std::string resp;
        DWORD st = 0;
        if (!http_req_utf8(widen("https://api-v2.soundcloud.com/playlists/" + std::to_string(sc_playlist_id) +
                                 "?client_id=" + url_enc_utf8(cid)),
                           L"GET", nullptr, {}, resp, &st, 3500)) {
            if ((st == 401 || st == 403) && attempt == 0) continue;
            return false;
        }
        Json root;
        if (!parse_json_doc(resp, root) || root.kind != Json::Obj) return false;
        const std::string tl = root.s("title");
        if (!tl.empty()) out_album_title = tl;
        const std::string au = upgrade_sc_art(root.s("artwork_url"));
        if (!au.empty()) out_art_url = au;
        if (const Json* trs = root.get("tracks")) {
            sc_hydrate_playlist_tracks(*trs, cid, out_tracks);
        }
        if (out_art_url.empty() && !out_tracks.empty() && !out_tracks[0].art_url.empty()) {
            out_art_url = out_tracks[0].art_url;
        }
        if (log) log("soundcloud: album %llu ('%s') -> %zu tracks", (unsigned long long)sc_playlist_id, out_album_title.c_str(), out_tracks.size());
        return !out_tracks.empty();
    }
    return false;
}

bool sc_resolve_playlist_url(LogFn log, const std::string& url, std::string& out_title,
                             std::string& out_art_url, std::vector<YtTrack>& out_tracks)
{
    out_tracks.clear();
    if (url.empty()) return false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::string cid = sc_get_client_id(attempt > 0);
        std::string resp;
        DWORD st = 0;
        const std::string api_url = "https://api-v2.soundcloud.com/resolve?url=" + url_enc_utf8(url) +
                                    "&client_id=" + url_enc_utf8(cid);
        if (!http_req_utf8(widen(api_url), L"GET", nullptr, {}, resp, &st, 4000)) {
            if ((st == 401 || st == 403) && attempt == 0) continue;
            return false;
        }
        Json root;
        if (!parse_json_doc(resp, root) || root.kind != Json::Obj) return false;
        const std::string kind = root.s("kind");
        if (kind == "playlist") {
            out_title = root.s("title");
            out_art_url = upgrade_sc_art(root.s("artwork_url"));
            if (const Json* trs = root.get("tracks")) {
                sc_hydrate_playlist_tracks(*trs, cid, out_tracks);
            }
            if (out_art_url.empty() && !out_tracks.empty()) out_art_url = out_tracks[0].art_url;
        } else if (kind == "track") {
            YtTrack tr;
            if (sc_track_from_json(root, tr)) {
                out_title = tr.title;
                out_art_url = tr.art_url;
                out_tracks.push_back(std::move(tr));
            }
        }
        if (log && !out_tracks.empty()) {
            log("soundcloud: resolved URL '%s' -> '%s' (%zu tracks)", url.c_str(), out_title.c_str(), out_tracks.size());
        }
        return !out_tracks.empty();
    }
    return false;
}

bool yt_warm_stream_url(YtTrack& track, LogFn log, bool force_refresh)
{
    const ULONGLONG now_ms = GetTickCount64();
    const bool is_sc = (track.id.rfind("sc:", 0) == 0) || !track.sc_transcoding_url.empty();
    const ULONGLONG ttl_ms = is_sc ? (10ULL * 60ULL * 1000ULL) : (90ULL * 60ULL * 1000ULL);
    if (!force_refresh && !track.stream_url.empty() && track.stream_url_tick_ms != 0 &&
        (now_ms - track.stream_url_tick_ms) < ttl_ms) {
        return true;
    }
    track.stream_url.clear();
    track.stream_url_tick_ms = 0;

    if (is_sc) {
        if (sc_mint_stream_url(track)) {
            if (log) log("soundcloud: minted direct stream for %s (%s)", track.id.c_str(), track.title.c_str());
            return true;
        }
        // If a SoundCloud track became geo/Go+ restricted later, fall back automatically to YouTube Music studio audio!
        if (!track.title.empty()) {
            std::vector<YtTrack> yt_fb;
            const std::string q = "ytsearch1:" + (track.artist.empty() ? track.title : (track.artist + " - " + track.title));
            if (fast_ytm_search_http(log, q, yt_fb, track.duration) && !yt_fb.empty()) {
                std::string u;
                if (yt_extract_visionos_hls_http(yt_fb[0].id, u)) {
                    track.id = yt_fb[0].id;
                    track.sc_transcoding_url.clear();
                    track.sc_track_auth.clear();
                    track.stream_url = std::move(u);
                    track.stream_url_tick_ms = GetTickCount64();
                    return true;
                }
            }
        }
        return false;
    }

    if (track.id.size() == 11) {
        std::string u;
        if (yt_extract_visionos_hls_http(track.id, u)) {
            track.stream_url = std::move(u);
            track.stream_url_tick_ms = GetTickCount64();
            if (log) log("youtube: minted direct VISIONOS HLS for %s (%s)", track.id.c_str(), track.title.c_str());
            return true;
        }
        // Automatic instant fallback to SoundCloud API v2 if YouTube gated this videoId (e.g. age-restricted)!
        if (!track.title.empty()) {
            YtTrack sc_fb;
            if (sc_search_track_http(log, track.artist, track.title, track.duration, sc_fb) && sc_mint_stream_url(sc_fb)) {
                track.stream_url = std::move(sc_fb.stream_url);
                track.sc_transcoding_url = std::move(sc_fb.sc_transcoding_url);
                track.sc_track_auth = std::move(sc_fb.sc_track_auth);
                track.stream_url_tick_ms = sc_fb.stream_url_tick_ms;
                if (track.duration <= 0.1) track.duration = sc_fb.duration;
                if (log) log("youtube: age/region fallback -> SoundCloud direct stream for '%s'", track.title.c_str());
                return true;
            }
        }
    }
    return false;
}

void yt_start(LogFn log, const YtConfig& cfg, std::vector<std::string> urls,
              std::function<void(int, std::vector<YtTrack>)> on_list)
{
    g_log = log;
    g_cfg = cfg;
    g_tools = cfg.dir + L"\\tools";
    g_cache = cfg.dir + L"\\cache";
    CreateDirectoryW(g_tools.c_str(), nullptr);
    CreateDirectoryW(g_cache.c_str(), nullptr);
    g_quit = false;
    yt_init_fast_clients(log, cfg.dir);
    g_setup = std::thread(setup, std::move(urls), std::move(on_list));
}

static bool fast_yt_search_http(LogFn log, const std::string& raw_query, std::vector<YtTrack>& out_tracks, double hint_dur_s = 0.0)
{
    // 1. Primary sub-500ms JSON search via YouTube Music WEB_REMIX (official audio tracks, ~40 KB payload vs 2 MB HTML!)
    if (fast_ytm_search_http(log, raw_query, out_tracks, hint_dur_s)) {
        return true;
    }

    if (raw_query.rfind("ytsearch", 0) != 0) return false;
    auto colon = raw_query.find(':');
    if (colon == std::string::npos) return false;
    std::string term = raw_query.substr(colon + 1);
    while (!term.empty() && term.front() == ' ') term.erase(term.begin());
    if (term.empty()) return false;

    std::wstring path = L"/results?search_query=";
    for (unsigned char c : term) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            path.push_back((wchar_t)c);
        } else if (c == ' ') {
            path.push_back(L'+');
        } else {
            wchar_t hex[8];
            swprintf(hex, 8, L"%%%02X", c);
            path += hex;
        }
    }

    HINTERNET ses = WinHttpOpen(
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!ses) return false;
    DWORD timeout_ms = 2500;
    WinHttpSetTimeouts(ses, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    std::string html;
    HINTERNET conn = WinHttpConnect(ses, L"www.youtube.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (conn) {
        HINTERNET req = WinHttpOpenRequest(conn, L"GET", path.c_str(), nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE);
        if (req) {
            const wchar_t* hdrs = L"Accept-Language: en-US,en;q=0.9\r\nCookie: SOCS=CAI; PREF=hl=en\r\n";
            if (WinHttpSendRequest(req, hdrs, (DWORD)-1L, nullptr, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, ssz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &ssz, nullptr);
                if (status >= 200 && status < 300) {
                    DWORD avail = 0;
                    int hit_count = 0;
                    size_t scan_at = 0;
                    while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                        size_t old = html.size();
                        if (old + avail > 2 * 1024 * 1024) break;
                        html.resize(old + avail);
                        DWORD got = 0;
                        if (WinHttpReadData(req, html.data() + old, avail, &got)) {
                            html.resize(old + got);
                        } else {
                            html.resize(old);
                            break;
                        }
                        while (true) {
                            auto p0 = html.find("\"videoRenderer\":{\"videoId\":\"", scan_at);
                            if (p0 == std::string::npos || html.size() - p0 < 3500) break;
                            scan_at = p0 + 30;
                            ++hit_count;
                            if (hit_count >= (hint_dur_s > 1.0 ? 3 : 2)) break;
                        }
                        if (hit_count >= (hint_dur_s > 1.0 ? 3 : 2)) break;
                    }
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(conn);
    }
    WinHttpCloseHandle(ses);
    if (html.empty()) return false;

    auto to_low = [](std::string_view sv) {
        std::string out(sv);
        for (char& c : out) c = (char)std::tolower((unsigned char)c);
        return out;
    };
    const std::string low_term = to_low(term);

    struct Cand {
        std::string vid;
        double dur = 0.0;
        double score = 1e9;
    };
    Cand best;
    const std::string pat = "\"videoRenderer\":{\"videoId\":\"";
    size_t pos = 0;
    int seen = 0;
    while (seen < 6) {
        size_t p = html.find(pat, pos);
        if (p == std::string::npos) break;
        size_t id_start = p + pat.size();
        pos = id_start + 11;
        if (id_start + 11 >= html.size() || html[id_start + 11] != '"') continue;
        std::string vid = html.substr(id_start, 11);
        bool id_ok = true;
        for (char c : vid) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
                id_ok = false;
                break;
            }
        }
        if (!id_ok) continue;
        size_t win_end = std::min<size_t>(html.size(), id_start + 3500);
        std::string_view seg(html.data() + id_start, win_end - id_start);
        if (seg.find("BADGE_STYLE_TYPE_LIVE_NOW") != std::string_view::npos &&
            seg.find("\"lengthText\":") == std::string_view::npos) {
            continue;
        }
        double dur = 0.0;
        size_t lp = seg.find("\"lengthText\":");
        if (lp != std::string_view::npos) {
            size_t st = seg.find("\"simpleText\":\"", lp);
            if (st != std::string_view::npos && st - lp < 400) {
                st += 14;
                size_t eq = seg.find('"', st);
                if (eq != std::string_view::npos && eq > st && eq - st <= 12) {
                    std::string ts(seg.substr(st, eq - st));
                    dur = parse_clock_dur_s(ts);
                }
            }
        }
        ++seen;
        std::string low_seg = to_low(seg);
        double score = (hint_dur_s > 5.0 && dur > 5.0) ? std::fabs(dur - hint_dur_s) : (double(seen) * 4.0);
        if (low_seg.find("- topic") != std::string::npos || low_seg.find("provided to youtube") != std::string::npos) {
            score -= 6.0;
        }
        if (low_seg.find("official audio") != std::string::npos || low_seg.find("audio") != std::string::npos) {
            score -= 2.0;
        }
        for (const char* bad : {"slowed", "reverb", "nightcore", "karaoke", "8d audio", "1 hour"}) {
            if (low_term.find(bad) == std::string::npos && low_seg.find(bad) != std::string::npos) {
                score += 60.0;
            }
        }
        if (low_term.find("live") == std::string::npos && low_seg.find("live at") != std::string::npos) {
            score += 35.0;
        }
        if (score < best.score) {
            best.vid = std::move(vid);
            best.dur = dur;
            best.score = score;
        }
    }
    if (!best.vid.empty()) {
        YtTrack t;
        t.id = best.vid;
        t.duration = best.dur;
        out_tracks.push_back(std::move(t));
        if (log) log("youtube: fast search resolved '%s' -> %s (%.0fs, hint=%.0fs)", term.c_str(), best.vid.c_str(), best.dur, hint_dur_s);
        return true;
    }
    return false;
}

void yt_resolve_query(LogFn log, const YtConfig& cfg, const std::string& raw_query,
                      std::function<void(std::vector<YtTrack>)> on_done, bool fast_single)
{
    std::string query = raw_query;
    double hint_dur_s = 0.0;
    auto dp = query.rfind("#dur=");
    if (dp != std::string::npos) {
        hint_dur_s = std::strtod(query.c_str() + dp + 5, nullptr);
        if (!std::isfinite(hint_dur_s) || hint_dur_s < 0.0) hint_dur_s = 0.0;
        query.resize(dp);
    }
    yt_init_fast_clients(log, cfg.dir);
    {
        std::lock_guard<std::mutex> tlk(g_resolve_tools_mu);
        if (!g_log) g_log = log;
        if (g_tools.empty()) {
            g_cfg = cfg;
            g_tools = cfg.dir + L"\\tools";
            g_cache = cfg.dir + L"\\cache";
            CreateDirectoryW(g_tools.c_str(), nullptr);
            CreateDirectoryW(g_cache.c_str(), nullptr);
        }
        g_quit = false;
        if (!g_ready && !ensure_tools()) {
            if (on_done) on_done({});
            return;
        }
        g_ready = true;
        if (cfg.cache_mb > 0 && !g_cacher.joinable()) {
            g_cacher = std::thread(cacher);
        }
    }

    std::vector<YtTrack> tracks;
    // Fast native SoundCloud URL / playlist / single-track resolution (< 0.8s, zero yt-dlp!)
    if (query.find("soundcloud.com/") != std::string::npos) {
        std::string sc_title, sc_art;
        if (sc_resolve_playlist_url(log, query, sc_title, sc_art, tracks) && !tracks.empty()) {
            if (fast_single) yt_warm_stream_url(tracks[0], log);
            if (on_done) on_done(std::move(tracks));
            return;
        }
    }
    // Fast native SoundCloud search ("scsearch1:Artist - Title") with seamless fallback to YouTube Music studio audio
    // if the track is Go+ 30s-preview-locked on SoundCloud!
    if (query.rfind("scsearch", 0) == 0) {
        const auto colon = query.find(':');
        if (colon != std::string::npos) {
            std::string term = query.substr(colon + 1);
            while (!term.empty() && term.front() == ' ') term.erase(term.begin());
            std::string ar, ti = term;
            const size_t dash = term.find(" - ");
            if (dash != std::string::npos) {
                ar = term.substr(0, dash);
                ti = term.substr(dash + 3);
            }
            YtTrack sct;
            if (sc_search_track_http(log, ar, ti, hint_dur_s, sct) && yt_warm_stream_url(sct, log)) {
                tracks.push_back(std::move(sct));
                if (on_done) on_done(std::move(tracks));
                return;
            }
            query = "ytsearch1:" + term;
        }
    }

    if (fast_single) {
        if (!fast_yt_search_http(log, query, tracks, hint_dur_s)) {
            // Try SoundCloud direct search before cold-starting yt-dlp!
            if (query.rfind("ytsearch", 0) == 0) {
                const auto colon = query.find(':');
                std::string term = (colon != std::string::npos) ? query.substr(colon + 1) : query;
                while (!term.empty() && term.front() == ' ') term.erase(term.begin());
                std::string ar, ti = term;
                const size_t dash = term.find(" - ");
                if (dash != std::string::npos) {
                    ar = term.substr(0, dash);
                    ti = term.substr(dash + 3);
                }
                YtTrack sct;
                if (sc_search_track_http(log, ar, ti, hint_dur_s, sct)) {
                    tracks.push_back(std::move(sct));
                }
            }
            if (tracks.empty()) {
                std::string out;
                DWORD code = 1;
                run(ytdlp_cmd(L"--flat-playlist --no-warnings --ignore-config --print \"%(id)s|%(duration)s\" " + q(widen(query))),
                    out, 15000, &code);
                while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ')) out.pop_back();
                auto nl = out.find_first_of("\r\n");
                if (nl != std::string::npos) out.resize(nl);
                auto bar = out.find('|');
                std::string vid = (bar == std::string::npos) ? out : out.substr(0, bar);
                if (vid.size() == 11) {
                    YtTrack t;
                    t.id = vid;
                    if (bar != std::string::npos) {
                        t.duration = std::strtod(out.substr(bar + 1).c_str(), nullptr);
                        if (t.duration < 0.0 || !std::isfinite(t.duration)) t.duration = 0.0;
                    }
                    tracks.push_back(std::move(t));
                }
            }
        }
        if (!tracks.empty()) {
            std::wstring cached;
            if (tracks[0].id.rfind("sc:", 0) == 0 || !yt_cached(tracks[0].id, cached)) {
                yt_warm_stream_url(tracks[0], log);
            }
        }
    }
    if (tracks.empty() && !fast_single) {
        tracks = list(query);
    }
    if (on_done) on_done(std::move(tracks));
}

void yt_stop()
{
    g_quit = true;
    g_cv.notify_all();
    if (g_setup.joinable()) g_setup.join();
    if (g_cacher.joinable()) g_cacher.join();
}

bool yt_tools_ready() { return g_ready; }

bool yt_cached(const std::string& id, std::wstring& path)
{
    if (id.empty() || id.rfind("sc:", 0) == 0 || g_cache.empty()) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_cache + L"\\" + widen(id) + L".*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    do {
        const std::wstring n = fd.cFileName;
        const size_t dot = n.find_last_of(L'.');
        const std::wstring ext = dot == std::wstring::npos ? L"" : n.substr(dot);
        if (ext == L".part" || ext == L".ytdl" || ext == L".temp" || n.find(L".part-") != std::wstring::npos) continue;
        if (fd.nFileSizeLow == 0 && fd.nFileSizeHigh == 0) continue;
        path = g_cache + L"\\" + n;
        ok = true;
    } while (!ok && FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

void yt_prefetch(const std::vector<std::string>& ids)
{
    if (g_cfg.cache_mb <= 0 || !g_ready) return;
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& id : ids)
        if (!id.empty() && id.rfind("sc:", 0) != 0 && std::find(g_queue.begin(), g_queue.end(), id) == g_queue.end())
            g_queue.push_back(id);
    while (g_queue.size() > 8) g_queue.pop_front();
    g_cv.notify_all();
}

bool PcmProcess::start(const std::string& input, double start_seconds, bool is_page)
{
    stop();
    // A job ends yt-dlp, ffmpeg and anything they started together when the song stops.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out_rd = nullptr, out_wr = nullptr, in_rd = nullptr, in_wr = nullptr;
    HANDLE nul = open_nul();
    auto cleanup = [&] {
        for (HANDLE h : {out_wr, in_rd, in_wr, nul})
            if (h) CloseHandle(h);
    };
    if (!CreatePipe(&out_rd, &out_wr, &sa, 1 << 20)) { cleanup(); if (job) CloseHandle(job); return false; }
    SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = q(g_tools + L"\\ffmpeg.exe") + L" -hide_banner -loglevel error -nostdin";
    if (start_seconds > 0.05) {
        wchar_t ss[32];
        swprintf(ss, 32, L" -ss %.3f", start_seconds);
        cmd += ss;
    }
    if (is_page) {
        // Fallback yt-dlp pipe (only reached if pure-HTTP VISIONOS + SoundCloud v2 direct URLs were unavailable).
        if (!CreatePipe(&in_rd, &in_wr, &sa, 1 << 20) ||
            !start_hidden(ytdlp_cmd(L"-q --extractor-args \"youtube:player_client=visionos,tv\" -f \"234/bestaudio[ext=m4a]/bestaudio[ext=webm]/bestaudio/best\" --no-playlist --no-check-certificates --socket-timeout 10 -o - " + q(widen(input))), nul, in_wr, nul, job, false)) {
            cleanup();
            CloseHandle(out_rd);
            if (job) CloseHandle(job);
            return false;
        }
        cmd += L" -fflags +nobuffer -flags low_delay -probesize 32768 -analyzeduration 100000 -i pipe:0";
    } else {
        const bool is_http = (input.rfind("http://", 0) == 0 || input.rfind("https://", 0) == 0);
        if (is_http) {
            cmd += L" -fflags +nobuffer -flags low_delay -probesize 32768 -analyzeduration 100000 -i " + q(widen(input));
        } else {
            cmd += L" -probesize 65536 -analyzeduration 250000 -i " + q(widen(input));
        }
    }
    cmd += L" -vn -f s16le -ac 2 -ar 48000 pipe:1";
    const HANDLE ff = start_hidden(cmd, is_page ? in_rd : nul, out_wr, nul, job, false);
    cleanup();
    if (!ff) {
        if (job) { TerminateJobObject(job, 1); CloseHandle(job); }
        CloseHandle(out_rd);
        return false;
    }
    job_ = job;
    proc_ = ff;
    pipe_ = out_rd;
    started_ms_ = GetTickCount64();
    has_sound_ = false;
    return true;
}

bool PcmProcess::ready()
{
    if (!pipe_ || has_sound_) return true;
    DWORD avail = 0;
    if (!PeekNamedPipe((HANDLE)pipe_, nullptr, 0, nullptr, &avail, nullptr) || avail ||
        WaitForSingleObject((HANDLE)proc_, 0) == WAIT_OBJECT_0) {
        has_sound_ = true;   // sound, or it ended (read() says so)
        return true;
    }
    if (GetTickCount64() - started_ms_ > 12000) {
        L("youtube: no sound after 12s, advancing");
        stop();
        return true;
    }
    return false;
}

bool PcmProcess::discard(uint64_t& frames)
{
    if (!pipe_) { frames = 0; return false; }
    char buf[65536];
    while (frames) {
        DWORD avail = 0;
        if (!PeekNamedPipe((HANDLE)pipe_, nullptr, 0, nullptr, &avail, nullptr)) { frames = 0; return false; }
        if (avail < 4) return true;   // nothing more yet
        DWORD want = (DWORD)std::min<uint64_t>(std::min<uint64_t>(avail, sizeof buf), frames * 4);
        want -= want % 4;
        DWORD n = 0;
        if (!ReadFile((HANDLE)pipe_, buf, want, &n, nullptr) || !n) { frames = 0; return false; }
        // Keep whole frames: finish a partly read one.
        while (n % 4) {
            DWORD got = 0;
            if (!ReadFile((HANDLE)pipe_, buf + n, 4 - n % 4, &got, nullptr) || !got) { frames = 0; return false; }
            n += got;
        }
        has_sound_ = true;
        frames -= std::min<uint64_t>(frames, n / 4);
    }
    return true;
}

size_t PcmProcess::read(int16_t* out, size_t frames)
{
    if (!pipe_) return 0;
    char* p = reinterpret_cast<char*>(out);
    size_t want = frames * 4, got = 0;
    ULONGLONG wait_start = 0;
    while (got < want) {
        if (g_quit) break;
        DWORD avail = 0;
        if (!PeekNamedPipe((HANDLE)pipe_, nullptr, 0, nullptr, &avail, nullptr)) break;
        if (avail == 0) {
            if (proc_ && WaitForSingleObject((HANDLE)proc_, 0) == WAIT_OBJECT_0) {
                if (!PeekNamedPipe((HANDLE)pipe_, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
            } else {
                const ULONGLONG now = GetTickCount64();
                if (!wait_start) wait_start = now;
                if (now - wait_start > 15000) {
                    L("youtube: audio pipe stalled (>15s), advancing");
                    stop();
                    break;
                }
                Sleep(4);
                continue;
            }
        }
        wait_start = 0;
        const DWORD chunk = (DWORD)std::min<size_t>(avail, want - got);
        DWORD n = 0;
        if (!ReadFile((HANDLE)pipe_, p + got, chunk, &n, nullptr) || n == 0) break;
        got += n;
    }
    return got / 4;
}

void PcmProcess::stop()
{
    if (job_) TerminateJobObject((HANDLE)job_, 0);
    if (proc_) {
        TerminateProcess((HANDLE)proc_, 0);
        WaitForSingleObject((HANDLE)proc_, 2000);
        CloseHandle((HANDLE)proc_);
        proc_ = nullptr;
    }
    if (job_) { CloseHandle((HANDLE)job_); job_ = nullptr; }
    if (pipe_) { CloseHandle((HANDLE)pipe_); pipe_ = nullptr; }
}

} // namespace fm
