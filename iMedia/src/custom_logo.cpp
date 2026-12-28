// Custom's own logo picture: see custom_logo.hpp.
//
// The texture (radio_mudclub, Thrillbilly Mud Club Radio) is 256x256 BC7 in the console's tiled layout
// (Gfx10 S4K: 16 x 16 blocks of 16 bytes per 4 KiB tile), 65536 bytes, one mip. The game reads it
// with DirectStorage when the wheel's logos load; the plugin hands that read the encoded picture.
#include "custom_logo.hpp"
#include "game_adapter.hpp"
#include "wheel_probe.hpp"
#include "imedia_icon.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <random>
#include <thread>

namespace fm {
void text_hook_refresh_wallpapers(bool force);
void rbf_phone_set_wp_visible_count(uint32_t count);
bool rbf_phone_in_wp_screen();
namespace {

using Microsoft::WRL::ComPtr;

constexpr int kSize = 256;                 // pixels
constexpr int kBlocks = kSize / 4;         // 64 x 64 BC7 blocks
constexpr size_t kTexBytes = 65536;
constexpr int kIcon128 = 128;              // 128 x 128 UI icon pixels
constexpr int kBlocks128 = kIcon128 / 4;   // 32 x 32 BC7 blocks (2 x 2 4KB tiles)
constexpr size_t kTex128Bytes = 16384;

std::atomic<uint32_t> g_ambient_rgb_packed{0x005422A4u}; // R | (G<<8) | (B<<16), default Local Music rose-magenta
std::atomic<uint32_t> g_ambient_mid_packed{0x003C2694u}; // Midtone coral-crimson
std::atomic<uint32_t> g_ambient_bot_packed{0x001E184Eu}; // Deep warm sunset ruby
std::atomic<bool>     g_has_track_art{false};

LogFn g_log = nullptr;
std::thread g_thread;
std::atomic<bool> g_stop{false};

// ---- the picture -------------------------------------------------------------------------------
bool convert_and_scale_wic(IWICImagingFactory* f, IWICBitmapDecoder* dec, int dst_w, int dst_h,
                           bool aspect_cover, std::vector<uint8_t>& rgba, std::string& error)
{
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    ComPtr<IWICBitmapScaler> scaler;
    UINT w = 0, h = 0;
    if (FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h) {
        error = "cannot read the picture";
        return false;
    }
    if (FAILED(f->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) {
        error = "cannot convert the picture to RGBA";
        return false;
    }
    IWICBitmapSource* src = conv.Get();
    int scale_w = int(w), scale_h = int(h);
    int crop_x = 0, crop_y = 0;
    if (aspect_cover) {
        if (double(w) * dst_h > double(dst_w) * h) {
            scale_h = dst_h;
            scale_w = std::max(dst_w, int(std::llround(double(w) * dst_h / double(h))));
        } else {
            scale_w = dst_w;
            scale_h = std::max(dst_h, int(std::llround(double(h) * dst_w / double(w))));
        }
        crop_x = (scale_w - dst_w) / 2;
        crop_y = (scale_h - dst_h) / 2;
    } else {
        scale_w = dst_w;
        scale_h = dst_h;
    }
    if (int(w) != scale_w || int(h) != scale_h) {
        if (FAILED(f->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(conv.Get(), UINT(scale_w), UINT(scale_h), WICBitmapInterpolationModeHighQualityCubic))) {
            error = "cannot resize the picture";
            return false;
        }
        src = scaler.Get();
    }
    WICRect rc{crop_x, crop_y, dst_w, dst_h};
    rgba.assign(size_t(dst_w) * dst_h * 4, 0);
    if (src && SUCCEEDED(src->CopyPixels(&rc, UINT(dst_w * 4), (UINT)rgba.size(), rgba.data())))
        return true;
    error = "cannot read the picture's pixels";
    return false;
}

bool load_rgba_scaled(const std::wstring& path, int dst_w, int dst_h, bool aspect_cover,
                      std::vector<uint8_t>& rgba, std::string& error)
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> f;
        ComPtr<IWICBitmapDecoder> dec;
        HRESULT hr = S_OK;
        char code[32];
        if (FAILED(hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) {
            std::snprintf(code, sizeof(code), " (%08lX)", (unsigned long)hr);
            error = std::string("Windows' image decoder is not available") + code;
        } else if (FAILED(hr = f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) {
            std::snprintf(code, sizeof(code), " (%08lX)", (unsigned long)hr);
            error = std::string("cannot open the picture (missing, or not a format Windows can read)") + code;
        } else {
            ok = convert_and_scale_wic(f.Get(), dec.Get(), dst_w, dst_h, aspect_cover, rgba, error);
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}

bool load_rgba_scaled_mem(const uint8_t* data, size_t len, int dst_w, int dst_h, bool aspect_cover,
                          std::vector<uint8_t>& rgba, std::string& error)
{
    if (!data || !len) return false;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> f;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> dec;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(data), (DWORD)len)) &&
            SUCCEEDED(f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec))) {
            ok = convert_and_scale_wic(f.Get(), dec.Get(), dst_w, dst_h, aspect_cover, rgba, error);
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}

bool load_rgba(const std::wstring& path, std::vector<uint8_t>& rgba, std::string& error)
{
    return load_rgba_scaled(path, kSize, kSize, false, rgba, error);
}

std::wstring get_mod_dir();
std::string wide_to_utf8(const std::wstring& ws);
void write_saved_gallery_name(const std::wstring& mod_dir, const std::string& name);

// ---- BC7 mode 6 (one subset, RGBA 7.7.7.7 endpoints with a p-bit each, 4-bit indices) ---------
constexpr int kWeights[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

struct Fit {
    long long err = -1;
    int e0[4]{}, e1[4]{}, pb0 = 0, pb1 = 0, idx[16]{};
};

void encode_block(const int p[16][4], uint8_t out[16])
{
    int lo[4], hi[4];
    for (int c = 0; c < 4; ++c) {
        lo[c] = 255; hi[c] = 0;
        for (int i = 0; i < 16; ++i) { lo[c] = std::min(lo[c], p[i][c]); hi[c] = std::max(hi[c], p[i][c]); }
    }
    Fit best;
    for (int round = 0; round < 2; ++round) {
        for (int pb0 = 0; pb0 < 2; ++pb0)
            for (int pb1 = 0; pb1 < 2; ++pb1) {
                Fit f;
                f.pb0 = pb0; f.pb1 = pb1;
                int c0[4], c1[4];
                for (int c = 0; c < 4; ++c) {
                    f.e0[c] = std::clamp((lo[c] - pb0 + 1) >> 1, 0, 127);
                    f.e1[c] = std::clamp((hi[c] - pb1 + 1) >> 1, 0, 127);
                    c0[c] = (f.e0[c] << 1) | pb0;
                    c1[c] = (f.e1[c] << 1) | pb1;
                }
                int pal[16][4];
                for (int k = 0; k < 16; ++k)
                    for (int c = 0; c < 4; ++c) pal[k][c] = ((64 - kWeights[k]) * c0[c] + kWeights[k] * c1[c] + 32) >> 6;
                f.err = 0;
                for (int i = 0; i < 16; ++i) {
                    int bk = 0;
                    long long bd = -1;
                    for (int k = 0; k < 16; ++k) {
                        long long d = 0;
                        for (int c = 0; c < 4; ++c) { const long long t = p[i][c] - pal[k][c]; d += t * t; }
                        if (bd < 0 || d < bd) { bd = d; bk = k; }
                    }
                    f.idx[i] = bk;
                    f.err += bd;
                }
                if (best.err < 0 || f.err < best.err) best = f;
            }
        // Endpoints refit once by least squares on the chosen indices.
        double a11 = 0, a12 = 0, a22 = 0;
        for (int i = 0; i < 16; ++i) {
            const double w = kWeights[best.idx[i]] / 64.0;
            a11 += (1 - w) * (1 - w); a12 += (1 - w) * w; a22 += w * w;
        }
        const double det = a11 * a22 - a12 * a12;
        if (det > 1e-9) {
            for (int c = 0; c < 4; ++c) {
                double b1 = 0, b2 = 0;
                for (int i = 0; i < 16; ++i) {
                    const double w = kWeights[best.idx[i]] / 64.0;
                    b1 += (1 - w) * p[i][c]; b2 += w * p[i][c];
                }
                lo[c] = std::clamp((int)std::nearbyint((a22 * b1 - a12 * b2) / det), 0, 255);
                hi[c] = std::clamp((int)std::nearbyint((a11 * b2 - a12 * b1) / det), 0, 255);
            }
        }
    }
    // The first pixel's index must have its top bit clear: swap the endpoints if it does not.
    if (best.idx[0] >= 8) {
        for (int c = 0; c < 4; ++c) std::swap(best.e0[c], best.e1[c]);
        std::swap(best.pb0, best.pb1);
        for (int& i : best.idx) i = 15 - i;
    }
    std::memset(out, 0, 16);
    int pos = 0;
    auto put = [&](uint32_t v, int bits) {
        for (int b = 0; b < bits; ++b, ++pos)
            if (v >> b & 1) out[pos >> 3] |= uint8_t(1u << (pos & 7));
    };
    put(1u << 6, 7);                                   // mode 6
    for (int c = 0; c < 4; ++c) { put(best.e0[c], 7); put(best.e1[c], 7); }
    put(best.pb0, 1);
    put(best.pb1, 1);
    put(best.idx[0], 3);
    for (int i = 1; i < 16; ++i) put(best.idx[i], 4);
}

// Byte offset of block (x, y) in the tiled texture: 4 KiB tiles of 16 x 16 blocks, row-major, and
// inside a tile the block's bits in the order y0 y1 x0 x1 y2 x2 y3 x3.
size_t tiled_offset(int x, int y)
{
    static constexpr struct { bool is_x; int bit; } kEq[8] = {
        {false, 0}, {false, 1}, {true, 0}, {true, 1}, {false, 2}, {true, 2}, {false, 3}, {true, 3}};
    unsigned a = 0;
    for (int k = 0; k < 8; ++k) a |= unsigned(((kEq[k].is_x ? x % 16 : y % 16) >> kEq[k].bit) & 1) << k;
    const size_t tile = size_t(y / 16) * (kBlocks / 16) + x / 16;
    return tile * 4096 + a * 16;
}

size_t tiled_offset_128(int x, int y)
{
    static constexpr struct { bool is_x; int bit; } kEq[8] = {
        {false, 0}, {false, 1}, {true, 0}, {true, 1}, {false, 2}, {true, 2}, {false, 3}, {true, 3}};
    unsigned a = 0;
    for (int k = 0; k < 8; ++k) a |= unsigned(((kEq[k].is_x ? x % 16 : y % 16) >> kEq[k].bit) & 1) << k;
    const size_t tile = size_t(y / 16) * (kBlocks128 / 16) + x / 16;
    return tile * 4096 + a * 16;
}

void encode_rgba_128_tiled(const std::vector<uint8_t>& rgba, std::vector<uint8_t>& out_tiled)
{
    out_tiled.assign(kTex128Bytes, 0);
    if (rgba.size() < size_t(kIcon128) * kIcon128 * 4) return;
    int px[16][4];
    uint8_t uniform_zero_blk[16]{};
    bool zero_init = false;
    for (int by = 0; by < kBlocks128; ++by) {
        for (int bx = 0; bx < kBlocks128; ++bx) {
            bool all_zero = true;
            for (int i = 0; i < 16; ++i) {
                const uint8_t* s = &rgba[(size_t(by * 4 + i / 4) * kIcon128 + bx * 4 + i % 4) * 4];
                for (int c = 0; c < 4; ++c) px[i][c] = s[c];
                if (s[3] != 0 || s[0] != 0 || s[1] != 0 || s[2] != 0) all_zero = false;
            }
            uint8_t* dst = &out_tiled[tiled_offset_128(bx, by)];
            if (all_zero) {
                if (!zero_init) {
                    encode_block(px, uniform_zero_blk);
                    zero_init = true;
                }
                std::memcpy(dst, uniform_zero_blk, 16);
            } else {
                encode_block(px, dst);
            }
        }
    }
}

void update_ambient_palette_from_rgba(const std::vector<uint8_t>& rgba)
{
    if (rgba.size() < size_t(kSize) * kSize * 4) return;
    double bucket_w[12]{}, bucket_r[12]{}, bucket_g[12]{}, bucket_b[12]{};
    double all_w = 0.0, all_r = 0.0, all_g = 0.0, all_b = 0.0;
    double gray_w = 0.0, gray_r = 0.0, gray_g = 0.0, gray_b = 0.0;

    for (int y = 8; y < kSize - 8; y += 4) {
        for (int x = 8; x < kSize - 8; x += 4) {
            const uint8_t* p = &rgba[(size_t(y) * kSize + x) * 4];
            if (p[3] < 180) continue;
            const float r = p[0] / 255.0f;
            const float g = p[1] / 255.0f;
            const float b = p[2] / 255.0f;
            const float mx = std::max({r, g, b});
            const float mn = std::min({r, g, b});
            const float d = mx - mn;
            if (mx < 0.09f) continue; // ignore pure black matte borders (e.g. Psane ticket cover)
            const float sat = (mx > 1e-4f) ? (d / mx) : 0.0f;
            const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;

            const float gw = 0.25f + 0.75f * (1.0f - std::fabs(luma - 0.45f));
            gray_w += gw;
            gray_r += r * gw;
            gray_g += g * gw;
            gray_b += b * gw;

            if (sat < 0.11f || (luma > 0.88f && sat < 0.22f)) continue;
            const float cw = (0.18f + sat * sat * 1.6f) * (0.35f + 0.65f * (1.0f - std::fabs(luma - 0.50f)));
            float hue = 0.0f;
            if (d > 1e-4f) {
                if (mx == r) hue = std::fmod((g - b) / d + 6.0f, 6.0f);
                else if (mx == g) hue = (b - r) / d + 2.0f;
                else hue = (r - g) / d + 4.0f;
            }
            int bi = std::clamp(int(hue * 2.0f), 0, 11);
            bucket_w[bi] += cw;
            bucket_r[bi] += r * cw;
            bucket_g[bi] += g * cw;
            bucket_b[bi] += b * cw;
            all_w += cw;
            all_r += r * cw;
            all_g += g * cw;
            all_b += b * cw;
        }
    }

    float fr = 0.26f, fg = 0.18f, fb = 0.23f;
    bool chromatic = (all_w > 6.0);
    if (chromatic) {
        int best_b = 0;
        double best_score = -1.0;
        for (int i = 0; i < 12; ++i) {
            const int prev = (i + 11) % 12;
            const int next = (i + 1) % 12;
            const double sc = bucket_w[i] + 0.45 * (bucket_w[prev] + bucket_w[next]);
            if (sc > best_score) {
                best_score = sc;
                best_b = i;
            }
        }
        const int prev = (best_b + 11) % 12;
        const int next = (best_b + 1) % 12;
        const double nw = bucket_w[best_b] + 0.45 * (bucket_w[prev] + bucket_w[next]);
        const float dom_r = float((bucket_r[best_b] + 0.45 * (bucket_r[prev] + bucket_r[next])) / std::max(1e-5, nw));
        const float dom_g = float((bucket_g[best_b] + 0.45 * (bucket_g[prev] + bucket_g[next])) / std::max(1e-5, nw));
        const float dom_b = float((bucket_b[best_b] + 0.45 * (bucket_b[prev] + bucket_b[next])) / std::max(1e-5, nw));
        const float avg_r = float(all_r / all_w);
        const float avg_g = float(all_g / all_w);
        const float avg_b = float(all_b / all_w);
        // Apple Music blends the dominant chromatic cluster with the overall warm harmonic average
        fr = dom_r * 0.70f + avg_r * 0.30f;
        fg = dom_g * 0.70f + avg_g * 0.30f;
        fb = dom_b * 0.70f + avg_b * 0.30f;
    } else if (gray_w > 1.0) {
        fr = float(gray_r / gray_w);
        fg = float(gray_g / gray_w);
        fb = float(gray_b / gray_w);
    }

    // Boost chroma subtly and clamp luminance into iOS Apple Music's rich contrast-safe range for white lyrics
    float mx = std::max({fr, fg, fb});
    float mn = std::min({fr, fg, fb});
    if (chromatic && mx > 1e-4f) {
        float sat = (mx - mn) / mx;
        float want_sat = std::clamp(sat * 1.24f, 0.24f, 0.78f);
        if (sat > 1e-3f) {
            float scale_s = want_sat / sat;
            fr = mx - (mx - fr) * scale_s;
            fg = mx - (mx - fg) * scale_s;
            fb = mx - (mx - fb) * scale_s;
        }
    }
    float luma = 0.2126f * fr + 0.7152f * fg + 0.0722f * fb;
    if (luma < 0.20f) {
        float gain = 0.24f / std::max(0.03f, luma);
        fr = std::min(1.0f, fr * gain);
        fg = std::min(1.0f, fg * gain);
        fb = std::min(1.0f, fb * gain);
    } else if (luma > 0.44f) {
        float gain = 0.42f / luma;
        fr *= gain;
        fg *= gain;
        fb *= gain;
    }
    const uint32_t R = (uint32_t)std::clamp(int(std::lround(fr * 255.0f)), 18, 175);
    const uint32_t G = (uint32_t)std::clamp(int(std::lround(fg * 255.0f)), 18, 165);
    const uint32_t B = (uint32_t)std::clamp(int(std::lround(fb * 255.0f)), 18, 175);
    g_ambient_rgb_packed.store(R | (G << 8) | (B << 16), std::memory_order_release);

    // Compute a second harmonic tone (secondary hue cluster or warm lower shift) + deep base tone for multi-toned gradient
    float mr = fr * 0.80f, mg = fg * 0.78f, mb = fb * 0.82f;
    if (chromatic) {
        int sec_b = -1;
        double sec_sc = -1.0;
        int dom_b = 0;
        double dom_sc = -1.0;
        for (int i = 0; i < 12; ++i) {
            if (bucket_w[i] > dom_sc) { dom_sc = bucket_w[i]; dom_b = i; }
        }
        for (int i = 0; i < 12; ++i) {
            int dist = std::abs(i - dom_b);
            dist = std::min(dist, 12 - dist);
            if (dist >= 2 && bucket_w[i] > sec_sc) {
                sec_sc = bucket_w[i];
                sec_b = i;
            }
        }
        if (sec_b >= 0 && sec_sc > dom_sc * 0.14 && bucket_w[sec_b] > 1e-4) {
            float sr = float(bucket_r[sec_b] / bucket_w[sec_b]);
            float sg = float(bucket_g[sec_b] / bucket_w[sec_b]);
            float sb = float(bucket_b[sec_b] / bucket_w[sec_b]);
            float sl = 0.2126f * sr + 0.7152f * sg + 0.0722f * sb;
            if (sl > 0.36f) { float g2 = 0.34f / sl; sr *= g2; sg *= g2; sb *= g2; }
            else if (sl < 0.16f) { float g2 = 0.20f / std::max(0.03f, sl); sr = std::min(1.0f, sr * g2); sg = std::min(1.0f, sg * g2); sb = std::min(1.0f, sb * g2); }
            mr = fr * 0.42f + sr * 0.58f;
            mg = fg * 0.42f + sg * 0.58f;
            mb = fb * 0.42f + sb * 0.58f;
        }
    }
    const uint32_t MR = (uint32_t)std::clamp(int(std::lround(mr * 255.0f)), 14, 155);
    const uint32_t MG = (uint32_t)std::clamp(int(std::lround(mg * 255.0f)), 14, 145);
    const uint32_t MB = (uint32_t)std::clamp(int(std::lround(mb * 255.0f)), 14, 155);
    g_ambient_mid_packed.store(MR | (MG << 8) | (MB << 16), std::memory_order_release);

    const uint32_t BR = (uint32_t)std::clamp(int(std::lround((mr * 0.46f) * 255.0f)), 10, 86);
    const uint32_t BG = (uint32_t)std::clamp(int(std::lround((mg * 0.44f) * 255.0f)), 10, 80);
    const uint32_t BB = (uint32_t)std::clamp(int(std::lround((mb * 0.48f) * 255.0f)), 10, 88);
    g_ambient_bot_packed.store(BR | (BG << 8) | (BB << 16), std::memory_order_release);
}

// Fast 4-color BC1 (DXT1) block encoder and Gfx10 512x1024 wallpaper tilers (BC1 8BPE + BC7 16BPE).
void encode_bc1_block(const int p[16][4], uint8_t out[8])
{
    int lo[3]{255, 255, 255}, hi[3]{0, 0, 0};
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 3; ++c) {
            lo[c] = std::min(lo[c], p[i][c]);
            hi[c] = std::max(hi[c], p[i][c]);
        }
    }
    for (int c = 0; c < 3; ++c) {
        const int inset = (hi[c] - lo[c]) >> 4;
        lo[c] = std::clamp(lo[c] + inset, 0, 255);
        hi[c] = std::clamp(hi[c] - inset, 0, 255);
    }
    auto to565 = [](int r, int g, int b) -> uint16_t {
        return uint16_t(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    };
    auto dec565 = [](uint16_t v, int rgb[3]) {
        const int r5 = (v >> 11) & 31, g6 = (v >> 5) & 63, b5 = v & 31;
        rgb[0] = (r5 << 3) | (r5 >> 2);
        rgb[1] = (g6 << 2) | (g6 >> 4);
        rgb[2] = (b5 << 3) | (b5 >> 2);
    };
    uint16_t c0 = to565(hi[0], hi[1], hi[2]);
    uint16_t c1 = to565(lo[0], lo[1], lo[2]);
    if (c0 < c1) std::swap(c0, c1);
    if (c0 == c1) {
        std::memcpy(out, &c0, 2);
        std::memcpy(out + 2, &c1, 2);
        std::memset(out + 4, 0, 4);
        return;
    }
    int pal[4][3]{};
    dec565(c0, pal[0]);
    dec565(c1, pal[1]);
    for (int c = 0; c < 3; ++c) {
        pal[2][c] = (2 * pal[0][c] + pal[1][c] + 1) / 3;
        pal[3][c] = (pal[0][c] + 2 * pal[1][c] + 1) / 3;
    }
    uint32_t mask = 0;
    for (int i = 0; i < 16; ++i) {
        int bk = 0;
        long long bd = -1;
        for (int k = 0; k < 4; ++k) {
            const long long dr = p[i][0] - pal[k][0];
            const long long dg = p[i][1] - pal[k][1];
            const long long db = p[i][2] - pal[k][2];
            const long long d = dr * dr + dg * dg + db * db;
            if (bd < 0 || d < bd) { bd = d; bk = k; }
        }
        mask |= uint32_t(bk) << (2 * i);
    }
    std::memcpy(out, &c0, 2);
    std::memcpy(out + 2, &c1, 2);
    std::memcpy(out + 4, &mask, 4);
}

constexpr int kWpW = 512;
constexpr int kWpH = 1024;
constexpr int kWpBx = kWpW / 4; // 128
constexpr int kWpBy = kWpH / 4; // 256

size_t tiled_offset_wp_bc1(int bx, int by)
{
    static constexpr struct { bool is_x; int bit; } kEq8[15] = {
        {true, 0}, {false, 0}, {true, 1}, {true, 2}, {false, 1},
        {false, 2}, {true, 3}, {false, 3}, {true, 4}, {false, 4},
        {true, 5}, {false, 5}, {true, 6}, {false, 6}, {false, 7}
    };
    unsigned a = 0;
    for (int k = 0; k < 15; ++k)
        a |= unsigned(((kEq8[k].is_x ? bx : by) >> kEq8[k].bit) & 1) << k;
    return size_t(a) * 8;
}

size_t tiled_offset_wp_bc7(int bx, int by)
{
    static constexpr struct { bool is_x; int bit; } kEq16[12] = {
        {true, 0}, {false, 0}, {true, 1}, {false, 1}, {false, 2}, {true, 2},
        {false, 3}, {true, 3}, {false, 4}, {true, 4}, {false, 5}, {true, 5}
    };
    const int mx = bx >> 6, lx = bx & 63;
    const int my = by >> 6, ly = by & 63;
    unsigned a = 0;
    for (int k = 0; k < 12; ++k)
        a |= unsigned(((kEq16[k].is_x ? lx : ly) >> kEq16[k].bit) & 1) << k;
    return (size_t(my) * 2 + size_t(mx)) * 65536 + size_t(a) * 16;
}

// 512x1024 1-mip BC7 in Swizzle::SW_4KB_S (layout = 0 in kDescCreatePlacedSrv, 8 x 16 4KiB tiles = 524,288 bytes),
// identical micro-tile equation to tiled_offset (radio_mudclub) & tiled_offset_128 (all 12 wallpaper portrait cards).
size_t tiled_offset_wp_4kb_bc7(int bx, int by)
{
    static constexpr struct { bool is_x; int bit; } kEq[8] = {
        {false, 0}, {false, 1}, {true, 0}, {true, 1},
        {false, 2}, {true, 2}, {false, 3}, {true, 3}
    };
    unsigned a = 0;
    for (int k = 0; k < 8; ++k)
        a |= unsigned(((kEq[k].is_x ? (bx & 15) : (by & 15)) >> kEq[k].bit) & 1) << k;
    const size_t tile = size_t(by / 16) * (size_t(kWpBx) / 16) + size_t(bx / 16);
    return tile * 4096 + size_t(a) * 16;
}

struct WallpaperSlotSpec {
    uint64_t offset;
    uint32_t packed;
    uint32_t decoded;
    uint8_t fmt_kind; // 0 = BC1 (262KB), 1 = BC7 (524KB), 2 = BC3 (524KB)
};

constexpr WallpaperSlotSpec kWpSlotSpecs[] = {
    {0x26B76100ULL, 113078u, 262144u, 0}, // 0: Cyan Circles [00]
    {0x13D54000ULL, 106779u, 262144u, 0}, // 1: Green Circles
    {0x0EB94400ULL, 109236u, 262144u, 0}, // 2: Teal Circles
    {0x05534000ULL, 128405u, 262144u, 0}, // 3: Livid Circles
    {0x29021200ULL, 110637u, 262144u, 0}, // 4: Orange Circles
    {0x116A0200ULL, 110770u, 262144u, 0}, // 5: Rose Circles
    {0x2C0FD000ULL, 323020u, 524288u, 1}, // 6: iFruit Glow
    {0x23B6A000ULL, 263888u, 524288u, 1}, // 7: Rainbow Strip
    {0x183BA000ULL, 173449u, 524288u, 1}, // 8: Rainbow Rings
    {0x1A9F1800ULL, 202341u, 524288u, 1}, // 9: Rainbow Spiral
    {0x1D927000ULL, 241603u, 524288u, 1}, // 10: Rose Bokeh
    {0x1DD42000ULL, 244592u, 524288u, 1}, // 11: Blue Bokeh
    {0x300E7100ULL, 233903u, 524288u, 1}, // 12: Green Bokeh
    {0x2FE65200ULL, 235939u, 524288u, 1}, // 13: Orange Bokeh
    {0x22760900ULL, 444069u, 524288u, 1}, // 14: Wet Rose Gradient
    {0x010B7B00ULL, 439514u, 524288u, 1}, // 15: Wet Blue Gradient
    {0x07BC4700ULL, 442589u, 524288u, 1}, // 16: Wet Green Gradient
    {0x14E6A400ULL, 447714u, 524288u, 1}, // 17: Wet Orange Gradient
    {0x1D9BE000ULL, 425859u, 524288u, 1}, // 18: Hilltop
    {0x2C071300ULL, 476090u, 524288u, 1}, // 19: Lookout Tower
    {0x117CDC00ULL, 430187u, 524288u, 1}, // 20: Palm Tree Sunrise (Row 10 Left)
    {0x016E5300ULL, 436500u, 524288u, 1}, // 21: Desert Tree (Row 10 Right)
    {0x21EEA000ULL, 452695u, 524288u, 1}, // 22: Beach Sunset
    {0x08CF1900ULL, 164884u, 262144u, 0}, // 23: Family
    {0x2B54FA00ULL, 183228u, 524288u, 2}, // 24: Boardwalk (BC3)
};
constexpr size_t kMaxWpSlots = sizeof(kWpSlotSpecs) / sizeof(kWpSlotSpecs[0]);
constexpr size_t kWpShmMaxSlots = 32;

struct PreparedWallpaper {
    WallpaperSlotSpec spec;
    std::vector<uint8_t> data;
    std::string filename;
    std::wstring source_path;
    std::string ga_basename;
    bool is_gallery = false;
};
PreparedWallpaper g_wp_entries[kMaxWpSlots];
std::atomic<size_t> g_wp_count{0};
std::atomic<bool> g_wp_ready{false};
std::atomic<ULONGLONG> g_ds_diag_until{0};
std::mutex g_wp_state_mu;
std::vector<std::wstring> g_app_wp_paths;
std::wstring g_active_gallery_path;
std::string g_active_gallery_name;
std::string g_active_custom_wp_label;
int g_native_selected_wp_slot = -1;
std::vector<uint8_t> g_override_tiled_bc1;
std::vector<uint8_t> g_override_tiled_bc7;
std::vector<uint8_t> g_override_tiled_bc3;
std::vector<uint8_t> g_override_tiled_bc7_4kb;
alignas(64) uint8_t g_ds_wp_bc1[2][262144];
alignas(64) uint8_t g_ds_wp_bc7[2][524288];
alignas(64) uint8_t g_ds_wp_bc3[2][524288];
alignas(64) uint8_t g_ds_wp_bc7_4kb[2][524288];
std::atomic<uint64_t> g_wp_slot_ds_dst[kMaxWpSlots]{};
std::atomic<int> g_ds_wp_slot{-1};
std::atomic<bool> g_wp_override_on{false};
std::atomic<ULONGLONG> g_wp_screen_until{0};
std::mutex g_wp_notify_mu;
std::string g_wp_notify_msg;

constexpr size_t kWpBc1Bytes = 262144;
constexpr size_t kWpBc7Bytes = 524288;
HANDLE g_wp_map = nullptr;
struct WpBridge {
    uint32_t magic;            // 0x46425750 ("FBWP")
    uint32_t seq;
    uint32_t override_on;
    uint32_t wp_screen_open;
    uint32_t slot_count;
    int32_t  home_slot_override;
    uint8_t  slot_sigs[kWpShmMaxSlots][32];
    uint8_t  linear_bc1[kWpBc1Bytes];
    uint8_t  linear_bc7[kWpBc7Bytes];
    uint32_t page_seq;
    uint32_t page_active;
    uint32_t page_slot_mask;
    uint32_t wp_page_cur;
    uint32_t wp_page_total;
    uint32_t keep_page_textures;
    uint8_t  page_bc1[kWpShmMaxSlots][kWpBc1Bytes];
    uint8_t  page_bc7[kWpShmMaxSlots][kWpBc7Bytes];
    uint64_t slot_guest_addrs[kWpShmMaxSlots];
    uint8_t  slot_fmt_kinds[kWpShmMaxSlots];
    uint32_t settings_session_seq;
    char     cache_dir[260];
    uint32_t stock_cached_mask;
    uint32_t stock_cap_seq;
    uint32_t stock_cap_slot;
    uint32_t stock_cap_fmt; // 1=BC1, 2=BC7, 3=BC3
    uint8_t  stock_cap_bytes[kWpBc7Bytes];
};
WpBridge* g_wp_shm = nullptr;

constexpr uint32_t kWpListMagic = 0x4642574Eu; // "FBWN" (true-aspect 128x204 tall portrait thumbnails, 3.000 px/texel)
constexpr int kWpThumbW = 128;
constexpr int kWpThumbH = 204;
constexpr size_t kWpThumbBytes = size_t(kWpThumbW) * kWpThumbH * 4;
constexpr size_t kWpListMaxItems = 160;

#pragma pack(push, 1)
struct WpListEntryRaw {
    uint8_t kind;      // 0 = Custom, 1 = Gallery, 2 = Bundled Stock, 3 = original game Stock
    uint8_t has_thumb; // 1 when thumb_rgba is populated
    uint8_t _pad[2];
    char key[96];
    char label[64];
    uint8_t thumb_rgba[kWpThumbBytes];
};

struct WpListShm {
    uint32_t magic;
    uint32_t seq;
    uint32_t wp_open;
    uint32_t count;
    char active_key[96];
    WpListEntryRaw items[kWpListMaxItems];
};
#pragma pack(pop)

HANDLE g_wp_list_map = nullptr;
WpListShm* g_wp_list_shm = nullptr;

constexpr const char* kNativeStockNames[kMaxWpSlots] = {
    "Cyan Circles", "Green Circles", "Teal Circles", "Livid Circles", "Orange Circles",
    "Rose Circles", "iFruit Glow", "Rainbow Strip", "Rainbow Rings", "Rainbow Spiral",
    "Rose Bokeh", "Blue Bokeh", "Green Bokeh", "Orange Bokeh", "Wet Rose Gradient",
    "Wet Blue Gradient", "Wet Green Gradient", "Wet Orange Gradient", "Hilltop",
    "Lookout Tower", "Palm Tree Sunrise", "Desert Tree", "Beach Sunset", "Family", "Boardwalk"
};

struct GalleryPhoto {
    std::wstring path;
    std::string basename;
    std::string label;
    uint64_t creat = 0;
};

void encode_wp_all(const std::vector<uint8_t>& rgba,
                   std::vector<uint8_t>* tiled_bc1, std::vector<uint8_t>* tiled_bc7,
                   std::vector<uint8_t>* lin_bc1, std::vector<uint8_t>* lin_bc7,
                   std::vector<uint8_t>* tiled_bc3 = nullptr,
                   std::vector<uint8_t>* tiled_bc7_4kb = nullptr);
bool extract_ga_jpeg(const std::wstring& path, std::vector<uint8_t>& jpeg_out, uint64_t& creat_out, std::string& label_out);

struct WpCatalogItem {
    bool is_gallery = false;
    std::wstring path;
    std::string basename;
    std::string label;
};

struct EncodedWpPair {
    bool attempted = false;
    bool ok = false;
    std::vector<uint8_t> lin_bc1;
    std::vector<uint8_t> lin_bc7;
};
struct WpPageDef {
    std::string section;
    std::vector<size_t> items;
    bool is_native_stock = false;
};
std::vector<GalleryPhoto> g_all_gallery;
std::vector<WpCatalogItem> g_wp_catalog;
std::vector<EncodedWpPair> g_wp_encoded;
std::vector<WpPageDef> g_wp_pages;
size_t g_wp_page = 0;
std::atomic<uint64_t> g_ga_preencode_gen{0};
EncodedWpPair g_empty_slot_enc;

void ensure_empty_slot_encoded_locked()
{
    if (g_empty_slot_enc.attempted) return;
    g_empty_slot_enc.attempted = true;
    std::vector<uint8_t> rgba(size_t(kWpW) * kWpH * 4);
    for (size_t i = 0; i < rgba.size(); i += 4) {
        rgba[i + 0] = 20;
        rgba[i + 1] = 22;
        rgba[i + 2] = 26;
        rgba[i + 3] = 255;
    }
    encode_wp_all(rgba, nullptr, nullptr, &g_empty_slot_enc.lin_bc1, &g_empty_slot_enc.lin_bc7, nullptr);
    g_empty_slot_enc.ok = true;
}

bool ensure_catalog_item_encoded(const WpCatalogItem& item, EncodedWpPair& out_enc)
{
    std::vector<uint8_t> rgba;
    std::string err;
    if (item.is_gallery) {
        std::vector<uint8_t> jpeg;
        uint64_t creat = 0;
        std::string lbl;
        if (!extract_ga_jpeg(item.path, jpeg, creat, lbl)) return false;
        if (!load_rgba_scaled_mem(jpeg.data(), jpeg.size(), kWpW, kWpH, true, rgba, err)) return false;
    } else {
        if (!load_rgba_scaled(item.path, kWpW, kWpH, true, rgba, err)) return false;
    }
    encode_wp_all(rgba, nullptr, nullptr, &out_enc.lin_bc1, &out_enc.lin_bc7, nullptr);
    out_enc.ok = true;
    return true;
}

std::string format_wp_slot_label(const std::string& base_lbl, size_t j_in_page, size_t page, size_t total_pages)
{
    if (total_pages <= 1) return base_lbl;
    if (j_in_page == 0) {
        return base_lbl + " [" + std::to_string(page + 1) + "/" + std::to_string(total_pages) + "]";
    }
    return base_lbl + " (" + std::to_string(page + 1) + "/" + std::to_string(total_pages) + ")";
}

void apply_wp_page_locked()
{
    const size_t per_page = kMaxWpSlots;
    const size_t pages = std::max<size_t>(1, g_wp_pages.size());
    if (g_wp_page >= pages) g_wp_page = 0;
    uint32_t mask = 0;
    uint32_t vis_cnt = uint32_t(per_page);
    if (!g_wp_pages.empty()) {
        const auto& pg = g_wp_pages[g_wp_page];
        if (pg.is_native_stock) {
            vis_cnt = uint32_t(per_page);
            for (size_t slot = 0; slot < per_page; ++slot) {
                auto& dst = g_wp_entries[slot];
                dst.filename.clear();
                dst.source_path.clear();
                dst.ga_basename.clear();
                dst.is_gallery = false;
            }
        } else {
            vis_cnt = uint32_t(std::clamp<size_t>(pg.items.size(), 1, per_page));
            for (size_t slot = 0; slot < per_page; ++slot) {
                auto& dst = g_wp_entries[slot];
                if (slot < pg.items.size()) {
                    const size_t idx = pg.items[slot];
                    const auto& item = g_wp_catalog[idx];
                    dst.filename = format_wp_slot_label(item.label, slot, g_wp_page, pages);
                    dst.source_path = item.path;
                    dst.ga_basename = item.basename;
                    dst.is_gallery = item.is_gallery;
                    if (g_wp_shm && slot < kWpShmMaxSlots && idx < g_wp_encoded.size() && g_wp_encoded[idx].ok) {
                        std::memcpy(g_wp_shm->page_bc1[slot], g_wp_encoded[idx].lin_bc1.data(), kWpBc1Bytes);
                        std::memcpy(g_wp_shm->page_bc7[slot], g_wp_encoded[idx].lin_bc7.data(), kWpBc7Bytes);
                        mask |= (1u << slot);
                    }
                } else {
                    dst.filename.clear();
                    dst.source_path.clear();
                    dst.ga_basename.clear();
                    dst.is_gallery = false;
                }
            }
        }
    }
    if (g_wp_shm) {
        g_wp_shm->page_slot_mask = mask;
        g_wp_shm->page_active = (mask != 0) ? 1u : 0u;
        g_wp_shm->wp_page_cur = uint32_t(g_wp_page);
        g_wp_shm->wp_page_total = uint32_t(pages);
        MemoryBarrier();
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_shm->page_seq));
        if (g_wp_shm->wp_screen_open != 0) {
            rbf_phone_set_wp_visible_count(vis_cnt);
        }
    }
}

void copy_wp_str(char* dst, size_t cap, const std::string& src)
{
    if (cap == 0) return;
    const size_t n = std::min(cap - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

void scale_rgba_bilinear(const uint8_t* src, int sw, int sh, int dw, int dh, std::vector<uint8_t>& dst)
{
    dst.resize(size_t(dw) * size_t(dh) * 4);
    if (!src || sw <= 0 || sh <= 0) {
        std::memset(dst.data(), 0, dst.size());
        return;
    }
    for (int y = 0; y < dh; ++y) {
        const double gy = ((y + 0.5) * double(sh) / double(dh)) - 0.5;
        const int y0 = std::clamp(int(std::floor(gy)), 0, sh - 1);
        const int y1 = std::min(y0 + 1, sh - 1);
        const double fy = std::clamp(gy - y0, 0.0, 1.0);
        for (int x = 0; x < dw; ++x) {
            const double gx = ((x + 0.5) * double(sw) / double(dw)) - 0.5;
            const int x0 = std::clamp(int(std::floor(gx)), 0, sw - 1);
            const int x1 = std::min(x0 + 1, sw - 1);
            const double fx = std::clamp(gx - x0, 0.0, 1.0);
            const size_t i00 = (size_t(y0) * sw + x0) * 4;
            const size_t i10 = (size_t(y0) * sw + x1) * 4;
            const size_t i01 = (size_t(y1) * sw + x0) * 4;
            const size_t i11 = (size_t(y1) * sw + x1) * 4;
            const size_t o = (size_t(y) * dw + x) * 4;
            for (int c = 0; c < 4; ++c) {
                const double top = src[i00 + c] * (1.0 - fx) + src[i10 + c] * fx;
                const double bot = src[i01 + c] * (1.0 - fx) + src[i11 + c] * fx;
                dst[o + c] = uint8_t(std::clamp(int(std::lround(top * (1.0 - fy) + bot * fy)), 0, 255));
            }
        }
    }
}

std::wstring get_wp_cache_dir(const std::wstring& mod_dir)
{
    if (mod_dir.empty()) return {};
    CreateDirectoryW((mod_dir + L"\\iMedia").c_str(), nullptr);
    std::wstring cdir = mod_dir + L"\\iMedia\\wp_cache";
    CreateDirectoryW(cdir.c_str(), nullptr);
    return cdir;
}

bool read_raw_stock_rgba(const std::wstring& cache_dir, size_t idx, std::vector<uint8_t>& out_256x512)
{
    if (cache_dir.empty()) return false;
    wchar_t fn[32];
    swprintf(fn, 32, L"\\wp_stock_%02zu.rgba", idx);
    HANDLE f = CreateFileW((cache_dir + fn).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const DWORD want = 256u * 512u * 4u;
    out_256x512.resize(want);
    DWORD rd = 0;
    const BOOL ok = ReadFile(f, out_256x512.data(), want, &rd, nullptr);
    CloseHandle(f);
    if (!ok || rd != want) {
        out_256x512.clear();
        return false;
    }
    return true;
}

std::string wide_to_utf8(const std::wstring& ws);

void ensure_wp_list_shm()
{
    if (!g_wp_list_shm) {
        g_wp_list_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                           (DWORD)sizeof(WpListShm), adapter::ipc::shm_name(adapter::ipc::ShmChannel::WpList));
        if (g_wp_list_map) {
            g_wp_list_shm = static_cast<WpListShm*>(MapViewOfFile(g_wp_list_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(WpListShm)));
            if (g_wp_list_shm && g_wp_list_shm->magic != kWpListMagic) {
                std::memset(g_wp_list_shm, 0, sizeof(WpListShm));
                g_wp_list_shm->magic = kWpListMagic;
            }
        }
    }
}

std::wstring get_mod_dir();

void ensure_wp_shm()
{
    if (!g_wp_shm) {
        g_wp_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      (DWORD)sizeof(WpBridge), adapter::ipc::shm_name(adapter::ipc::ShmChannel::Wp));
        if (g_wp_map) {
            g_wp_shm = static_cast<WpBridge*>(MapViewOfFile(g_wp_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(WpBridge)));
            if (g_wp_shm && g_wp_shm->magic != 0x46425750u) {
                std::memset(g_wp_shm, 0, offsetof(WpBridge, page_bc1));
                std::memset(g_wp_shm->slot_guest_addrs, 0, sizeof(g_wp_shm->slot_guest_addrs));
                std::memset(g_wp_shm->slot_fmt_kinds, 0, sizeof(g_wp_shm->slot_fmt_kinds));
                g_wp_shm->home_slot_override = -1;
                g_wp_shm->magic = 0x46425750u;
            }
        }
    }
    if (g_wp_shm && g_wp_shm->cache_dir[0] == '\0') {
        std::wstring cdir = get_wp_cache_dir(get_mod_dir());
        if (!cdir.empty()) {
            copy_wp_str(g_wp_shm->cache_dir, sizeof(g_wp_shm->cache_dir), wide_to_utf8(cdir));
        }
    }
    ensure_wp_list_shm();
}

void encode_wp_all(const std::vector<uint8_t>& rgba,
                   std::vector<uint8_t>* tiled_bc1, std::vector<uint8_t>* tiled_bc7,
                   std::vector<uint8_t>* lin_bc1, std::vector<uint8_t>* lin_bc7,
                   std::vector<uint8_t>* tiled_bc3,
                   std::vector<uint8_t>* tiled_bc7_4kb)
{
    if (tiled_bc1) tiled_bc1->resize(kWpBc1Bytes);
    if (tiled_bc7) tiled_bc7->resize(kWpBc7Bytes);
    if (lin_bc1) lin_bc1->resize(kWpBc1Bytes);
    if (lin_bc7) lin_bc7->resize(kWpBc7Bytes);
    if (tiled_bc3) tiled_bc3->resize(kWpBc7Bytes);
    if (tiled_bc7_4kb) tiled_bc7_4kb->resize(kWpBc7Bytes);
    int px[16][4];
    for (int by = 0; by < kWpBy; ++by) {
        for (int bx = 0; bx < kWpBx; ++bx) {
            for (int k = 0; k < 16; ++k) {
                const uint8_t* p = &rgba[(size_t(by * 4 + k / 4) * kWpW + bx * 4 + k % 4) * 4];
                for (int c = 0; c < 4; ++c) px[k][c] = p[c];
            }
            const size_t lidx = size_t(by) * kWpBx + size_t(bx);
            if (tiled_bc1 || lin_bc1 || tiled_bc3) {
                uint8_t blk[8];
                encode_bc1_block(px, blk);
                if (tiled_bc1) std::memcpy(&(*tiled_bc1)[tiled_offset_wp_bc1(bx, by)], blk, 8);
                if (lin_bc1) std::memcpy(&(*lin_bc1)[lidx * 8], blk, 8);
                if (tiled_bc3) {
                    uint8_t bc3[16] = {0xFF, 0xFF, 0, 0, 0, 0, 0, 0};
                    std::memcpy(bc3 + 8, blk, 8);
                    std::memcpy(&(*tiled_bc3)[tiled_offset_wp_bc7(bx, by)], bc3, 16);
                }
            }
            if (tiled_bc7 || lin_bc7 || tiled_bc7_4kb) {
                uint8_t blk[16];
                encode_block(px, blk);
                if (tiled_bc7) std::memcpy(&(*tiled_bc7)[tiled_offset_wp_bc7(bx, by)], blk, 16);
                if (lin_bc7) std::memcpy(&(*lin_bc7)[lidx * 16], blk, 16);
                if (tiled_bc7_4kb) std::memcpy(&(*tiled_bc7_4kb)[tiled_offset_wp_4kb_bc7(bx, by)], blk, 16);
            }
        }
    }
}

void queue_wp_notify(const std::string& msg)
{
    std::lock_guard<std::mutex> lk(g_wp_notify_mu);
    g_wp_notify_msg = msg;
}

// ---- the game's DirectStorage --------------------------------------------------------------------
// The title reads the texture with one DirectStorage request: zlib data from ttdb_ui.ttpf, inflated
// into its memory. Runners provide XCRDAPI.dll's interface (larp in its own code), and the title calls
// it through its objects' method tables; the plugin replaces two methods: opening a file (to know
// ttdb_ui.ttpf's file objects) and enqueuing a request. The texture's request is passed on reading
// the encoded picture from memory instead.

// A read request as the title builds it, 0x48 bytes.
struct DsRequest {
    uint64_t options;
    void* destination;
    uint64_t page_offset;
    uint32_t destination_size;
    uint32_t pad0;
    const void* source;          // a file object, or with kMemorySource an address
    uint64_t offset;
    uint32_t source_size;
    uint32_t intermediate_size;
    uint64_t tag;
    const char* name;
};
static_assert(sizeof(DsRequest) == 0x48, "DirectStorage request layout");

struct DsQueueDesc {
    uint64_t source_type;
    uint16_t capacity;
    int8_t priority;
    const char* name;
    uint64_t unknown;
};

constexpr uint64_t kZlib = 1;
constexpr uint64_t kBcpack = 0xFull << 1;
constexpr uint64_t kPageDestination = 1ull << 21;
constexpr uint64_t kMemorySource = 1ull << 22;

// legacyI 1.0.2.1 (the game binary): where XCRDAPI.dll!DStorageGetFactory's address is kept,
// and where the texture's compressed data lies in ttdb_ui.ttpf.
constexpr uintptr_t kGetFactoryIatRva = adapter::rva::platform::kDStorageGetFactoryIat;
constexpr uint64_t kLogoOffset = 0xDE2B600;
constexpr uint32_t kLogoPacked = 55167;
constexpr uint64_t kHaitianOffset = 0x34FD000; // audio_mix_haitian (slot 15 -> 0x13C0)
constexpr uint32_t kHaitianPacked = 47949;
constexpr uint64_t kVybOffset     = 0x2B1CAC00; // audio_mix_vyb_01 (slot 14 -> 0x1380, iHack)
constexpr uint32_t kVybPacked     = 49472;
constexpr GUID kFactoryIid = {0x62959D11, 0xD45F, 0x4884, {0xA0, 0xA3, 0xF7, 0x86, 0x2E, 0xA2, 0x43, 0xAE}};
constexpr int kOpenFileSlot = 4, kCreateStatusArraySlot = 5, kCreateQueueSlot = 10;
constexpr int kEnqueueSlot = 3, kEnqueueStatusSlot = 4, kSubmitSlot = 6;
constexpr int kObjAddRefSlot = 1, kObjReleaseSlot = 2;
constexpr int kStatusIsCompleteSlot = 3, kStatusGetHResultSlot = 4;

using GetFactoryFn = HRESULT (*)(const GUID*, void**);
using OpenFileFn = HRESULT (*)(void*, const wchar_t*, const GUID*, void**);
using CreateStatusArrayFn = HRESULT (*)(void*, uint32_t, const char*, const GUID*, void**);
using CreateQueueFn = HRESULT (*)(void*, const DsQueueDesc*, const GUID*, void**);
using EnqueueFn = void (*)(void*, const DsRequest*);
using EnqueueStatusFn = void (*)(void*, void*, uint32_t);
using SubmitQueueFn = void (*)(void*);
using ObjAddRefFn = uint32_t (*)(void*);
using ObjReleaseFn = uint32_t (*)(void*);
using StatusIsCompleteFn = bool (*)(void*, uint32_t);
using StatusGetHResultFn = HRESULT (*)(void*, uint32_t);

std::vector<uint8_t> g_picture;                // the encoded tiled picture; set before the hooks go in
uint8_t g_logo_ds_buf[2][kTexBytes]{};         // lock-free double buffer for DirectStorage radio_mudclub reads
std::atomic<int> g_logo_ds_slot{0};
std::vector<uint8_t> g_default_linear;

// Custom 128x128 BC7 Apple Music UI icons + live smooth 2D mesh-gradient background swapped into unused ttdb_ui.ttpf vehicle_* slots
enum AmIconId : size_t {
    kAmIconLyricsOutline = 0, // vehicle_weapon_minigun_off
    kAmIconSmoothBgBot   = 1, // vehicle_searchlight_off (bottom 864x864 tile of full-screen 864x1536 2D mesh gradient!)
    kAmIconRewind        = 2, // vehicle_weapon_rocket_off
    kAmIconForward       = 3, // vehicle_weapon_lmg_off
    kAmIconPlay          = 4, // vehicle_hook_off
    kAmIconPause         = 5, // vehicle_tow_off
    kAmIconVolLow        = 6, // vehicle_trailer_off
    kAmIconVolHigh       = 7, // vehicle_pick_up_bed_off
    kAmIconSource        = 8, // vehicle_anchor_off
    kAmIconQueueList     = 9, // vehicle_suspension_off
    kAmIconMoreCircle    = 10,// vehicle_underglow_off
    kAmIconSmoothBg      = 11,// vehicle_underglow (top 864x864 tile of full-screen 864x1536 2D mesh gradient!)
    kAmIconCount         = 12
};
struct AmIconSlotSpec {
    uint64_t offset;
    uint32_t packed;
    const char* name;
};
constexpr AmIconSlotSpec kAmIconSpecs[kAmIconCount] = {
    {0x1DCB4000ULL, 1626u, "vehicle_weapon_minigun_off"},
    {0x25FF5000ULL, 1263u, "vehicle_searchlight_off"},
    {0x02D05000ULL, 1418u, "vehicle_weapon_rocket_off"},
    {0x25895000ULL, 1713u, "vehicle_weapon_lmg_off"},
    {0x0A991500ULL, 1653u, "vehicle_hook_off"},
    {0x2284A000ULL, 1211u, "vehicle_tow_off"},
    {0x01254500ULL, 1408u, "vehicle_trailer_off"},
    {0x1A6DE000ULL, 1554u, "vehicle_pick_up_bed_off"},
    {0x1D9A5900ULL, 1877u, "vehicle_anchor_off"},
    {0x0057F100ULL, 1433u, "vehicle_suspension_off"},
    {0x0760AC00ULL, 2189u, "vehicle_underglow_off"},
    {0x1DE27700ULL, 2128u, "vehicle_underglow"},
};
std::vector<uint8_t> g_am_icons_tiled[kAmIconCount];
uint8_t g_bg_ds_buf[2][kTex128Bytes]{};
std::atomic<int> g_bg_ds_slot{0};
uint8_t g_bg_bot_ds_buf[2][kTex128Bytes]{};
std::atomic<int> g_bg_bot_ds_slot{0};
std::atomic<bool> g_am_icons_ready{false};
std::atomic<int> g_cur_idle_src_kind{0};

constexpr uint64_t kTexKeyRadioMudclub          = 0x4565E7460CD71E92ULL; // MurmurHash3_x64_128("radio_mudclub", 0).lo
constexpr uint64_t kTexKeyVehicleUnderglow      = 0x9A0D8118DE0ECB57ULL; // MurmurHash3_x64_128("vehicle_underglow", 0).lo
constexpr uint64_t kTexKeyVehicleSearchlightOff = 0xC2C36771D08D6E80ULL; // MurmurHash3_x64_128("vehicle_searchlight_off", 0).lo
constexpr uint64_t kListThumbTexKeys[6] = {
    0x309204106EBBE89CULL, // vehicle_weapon_minigun
    0xE78EB4DF0991ACAFULL, // vehicle_weapon_rocket
    0x63309A7BA302D55CULL, // vehicle_weapon_lmg
    0x5F26C8B4736D092BULL, // vehicle_hook
    0x0BEEA6EB1281E00DULL, // vehicle_tow
    0x42F7C548C4BDF551ULL, // vehicle_trailer
};
constexpr uint64_t kWpCardTexKeys[4] = {
    0x5D2F2B4EB3F792E6ULL, // vehicle_pick_up_bed
    0xC1214258F5801270ULL, // vehicle_anchor
    0x4790A0EE9D37062EULL, // vehicle_suspension
    0x198F742788730AE4ULL, // vehicle_searchlight
};
// Exact 64-bit MurmurHash3 texture keys extracted from ttdb_ui.ttpf ETPF/RDS5 for all 25 native 512x1024 phone wallpapers
constexpr uint64_t kWpTexKeys[kMaxWpSlots] = {
    0xC58E8A5D46542B25ULL, //  0: Cyan Circles        (off=0x26B76100, BC1)
    0x62F941642BF8E671ULL, //  1: Green Circles       (off=0x13D54000, BC1)
    0x4A6B232E06E9087AULL, //  2: Teal Circles        (off=0x0EB94400, BC1)
    0x1A7F96C523543E62ULL, //  3: Livid Circles       (off=0x05534000, BC1)
    0xD1C44F9A2EE513F9ULL, //  4: Orange Circles      (off=0x29021200, BC1)
    0x57D0C6A38EE1206AULL, //  5: Rose Circles        (off=0x116A0200, BC1)
    0xE165444BE32F36ADULL, //  6: iFruit Glow         (off=0x2C0FD000, BC7)
    0xB7DD21803A78E96AULL, //  7: Rainbow Strip       (off=0x23B6A000, BC7)
    0x7B06721C79854198ULL, //  8: Rainbow Rings       (off=0x183BA000, BC7)
    0x87E7EB0953988ECDULL, //  9: Rainbow Spiral      (off=0x1A9F1800, BC7)
    0x9858208A3E390437ULL, // 10: Rose Bokeh          (off=0x1D927000, BC7)
    0x99D1A5C59B067AE1ULL, // 11: Blue Bokeh          (off=0x1DD42000, BC7)
    0xF51175E54863FACEULL, // 12: Green Bokeh         (off=0x300E7100, BC7)
    0xF42823D7CD84BD92ULL, // 13: Orange Bokeh        (off=0x2FE65200, BC7)
    0xB119B9E37B706912ULL, // 14: Wet Rose Gradient   (off=0x22760900, BC7)
    0x051AB219C911B857ULL, // 15: Wet Blue Gradient   (off=0x010B7B00, BC7)
    0x2754C78C4A0D308DULL, // 16: Wet Green Gradient  (off=0x07BC4700, BC7)
    0x68C27CEE5AD6DE04ULL, // 17: Wet Orange Gradient (off=0x14E6A400, BC7)
    0x98BCEDE1C92ACC8BULL, // 18: Hilltop             (off=0x1D9BE000, BC7)
    0xE156948CD2159928ULL, // 19: Lookout Tower       (off=0x2C071300, BC7)
    0x5825ED5F139219A2ULL, // 20: Palm Tree Sunrise   (off=0x117CDC00, BC7)
    0x07045E6146676BD4ULL, // 21: Desert Tree         (off=0x016E5300, BC7)
    0xAE13B2A6DA5552FCULL, // 22: Beach Sunset        (off=0x21EEA000, BC7)
    0x2BB33DB6C6360B63ULL, // 23: Family              (off=0x08CF1900, BC1)
    0xDD39D9BCA697B3E5ULL, // 24: Boardwalk           (off=0x2B54FA00, BC3)
};

void try_install_d3d12x_srv_hook();
void refresh_live_logo_gpu(const std::vector<uint8_t>& tiled_bc7);
void refresh_live_bg_pair_gpu(const std::vector<uint8_t>& top_tiled_bc7_128, const std::vector<uint8_t>& bot_tiled_bc7_128);
void build_smooth_mesh_bg_pair_128(std::vector<uint8_t>& top_tiled128, std::vector<uint8_t>& bot_tiled128,
                                   int src_kind, const std::vector<uint8_t>* art_rgba);
// D3D12X CreatePlacedResourceSRV (device vtable[70], offset 0x230) + Vodka 0.8.1..0.9.1+ g_tex_mip_slots live GPU texture refresh
using CreatePlacedSrvFn = void (*)(void* dev, const uint32_t* res, const uint32_t* desc, uint64_t handle);
constexpr size_t kCreatePlacedSrvSlot = 70;
std::atomic<CreatePlacedSrvFn> g_orig_create_placed_srv{nullptr};
void** g_create_placed_srv_slot = nullptr;
std::mutex g_placed_logo_mu;
void* g_placed_logo_dev = nullptr;
uint32_t g_placed_logo_res[14]{};
uint32_t g_placed_logo_desc[16]{};
uint64_t g_placed_logo_addr = 0;
uint64_t g_placed_logo_handle = 0;
std::atomic<bool> g_have_placed_logo{false};

HANDLE g_logo_map = nullptr;
struct LogoBridge {
    uint32_t magic;        // 0x46424C47 ("FBLG")
    uint32_t seq;
    uint64_t guest_addr;
    uint8_t  boot_sig[32];
    uint8_t  _pad[16];
    uint8_t  linear_bc7[kTexBytes];
};
LogoBridge* g_logo_shm = nullptr;

HANDLE g_art_map = nullptr;
struct ArtBridge {
    uint32_t magic;        // 0x46424152 ("FBAR")
    uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint8_t  rgba[size_t(kSize) * kSize * 4];
};
ArtBridge* g_art_shm = nullptr;

void encode_block(const int p[16][4], uint8_t out[16]);
size_t tiled_offset(int bx, int by);

void ensure_logo_shm()
{
    if (!g_logo_shm) {
        g_logo_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        (DWORD)sizeof(LogoBridge), adapter::ipc::shm_name(adapter::ipc::ShmChannel::Logo));
        if (g_logo_map) {
            g_logo_shm = static_cast<LogoBridge*>(MapViewOfFile(g_logo_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LogoBridge)));
            if (g_logo_shm && g_logo_shm->magic != 0x46424C47u) {
                std::memset(g_logo_shm, 0, sizeof(LogoBridge));
                g_logo_shm->magic = 0x46424C47u;
            }
        }
    }
    if (!g_art_shm) {
        g_art_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                       (DWORD)sizeof(ArtBridge), adapter::ipc::shm_name(adapter::ipc::ShmChannel::Art));
        if (g_art_map) {
            g_art_shm = static_cast<ArtBridge*>(MapViewOfFile(g_art_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ArtBridge)));
            if (g_art_shm && g_art_shm->magic != 0x46424152u) {
                std::memset(g_art_shm, 0, sizeof(ArtBridge));
                g_art_shm->magic = 0x46424152u;
            }
        }
    }
}

void apply_round_corners(std::vector<uint8_t>& rgba, float radius)
{
    if (rgba.size() < size_t(kSize) * kSize * 4) return;
    const float r = std::clamp(radius, 1.0f, float(kSize) * 0.5f);
    const float center = float(kSize - 1) * 0.5f;
    const float lim = center - r;
    for (int y = 0; y < kSize; ++y) {
        const float dy = std::max(0.0f, std::fabs(float(y) - center) - lim);
        for (int x = 0; x < kSize; ++x) {
            const float dx = std::max(0.0f, std::fabs(float(x) - center) - lim);
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float cov = std::clamp((r - dist) / 1.25f + 0.5f, 0.0f, 1.0f);
            uint8_t& a = rgba[(size_t(y) * kSize + x) * 4 + 3];
            a = static_cast<uint8_t>(std::nearbyint(float(a) * cov));
        }
    }
}

void build_default_rgba(std::vector<uint8_t>& rgba)
{
    rgba.assign(size_t(kSize) * kSize * 4, 255);
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            float nx = (x - 128.0f) / 128.0f;
            float ny = (y - 128.0f) / 128.0f;
            float d = std::sqrt(nx * nx + ny * ny);
            float t = float(y) / 255.0f;
            uint8_t r = (uint8_t)std::clamp(250.0f - t * 30.0f, 0.0f, 255.0f);
            uint8_t g = (uint8_t)std::clamp(142.0f - t * 44.0f, 0.0f, 255.0f);
            uint8_t b = (uint8_t)std::clamp(38.0f - t * 20.0f, 0.0f, 255.0f);
            if (d < 0.62f && d > 0.54f) { r = 255; g = 248; b = 238; }
            else if (d <= 0.54f) { r = 28; g = 24; b = 22; }
            if (d <= 0.30f && d >= 0.22f) { r = 255; g = 168; b = 76; }
            if (d <= 0.14f) { r = 255; g = 168; b = 76; }
            size_t idx = (size_t(y) * kSize + x) * 4;
            rgba[idx + 0] = r; rgba[idx + 1] = g; rgba[idx + 2] = b; rgba[idx + 3] = 255;
        }
    }
    apply_round_corners(rgba, 32.0f);
}

void build_apple_music_rgba(std::vector<uint8_t>& rgba)
{
    rgba.assign(size_t(kSize) * kSize * 4, 255);
    constexpr float ang = -18.0f * 3.14159265f / 180.0f;
    const float ca = std::cos(ang), sa = std::sin(ang);
    auto rot_ell = [&](float u, float v, float cx, float cy, float rx, float ry) {
        const float du = u - cx, dv = v - cy;
        const float eu = ca * du + sa * dv, ev = -sa * du + ca * dv;
        return (eu * eu) / (rx * rx) + (ev * ev) / (ry * ry) <= 1.0f;
    };
    for (int y = 0; y < kSize; ++y) {
        const float ty = float(y) / float(kSize - 1);
        for (int x = 0; x < kSize; ++x) {
            const float sx = float(x) / float(kSize - 1);
            const float br = 251.0f - ty * 14.0f - (1.0f - sx) * 6.0f;
            const float bg = 92.0f - ty * 62.0f;
            const float bb = 116.0f - ty * 56.0f;
            int hits = 0;
            for (int qy = 0; qy < 4; ++qy) {
                for (int qx = 0; qx < 4; ++qx) {
                    const float fx = float(x) + (float(qx) + 0.5f) * 0.25f - 0.5f;
                    const float fy = float(y) + (float(qy) + 0.5f) * 0.25f - 0.5f;
                    const float u = (fx / float(kSize - 1)) * 2.0f - 1.0f;
                    const float v = (fy / float(kSize - 1)) * 2.0f - 1.0f;
                    bool in = rot_ell(u, v, -0.26f, 0.30f, 0.165f, 0.125f) ||
                              rot_ell(u, v, 0.20f, 0.21f, 0.165f, 0.125f);
                    if (!in) {
                        const float btop = -0.37f - 0.20f * u;
                        const float bbot = btop + 0.155f;
                        if ((u >= -0.175f && u <= -0.095f && v >= btop && v <= 0.30f) ||
                            (u >= 0.285f && u <= 0.365f && v >= btop && v <= 0.21f) ||
                            (u >= -0.175f && u <= 0.365f && v >= btop && v <= bbot))
                            in = true;
                    }
                    if (in) ++hits;
                }
            }
            const float w = float(hits) * (1.0f / 16.0f);
            const size_t idx = (size_t(y) * kSize + x) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(br * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(bg * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(bb * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 3] = 255;
        }
    }
    apply_round_corners(rgba, 32.0f);
}

void build_spotify_rgba(std::vector<uint8_t>& rgba)
{
    rgba.assign(size_t(kSize) * kSize * 4, 255);
    constexpr float tilt = 7.0f * 3.14159265f / 180.0f;
    const float ct = std::cos(tilt), st = std::sin(tilt);
    struct Arc { float cy, r, hw, ma; };
    constexpr Arc kArcs[3] = {
        {0.92f, 1.20f, 0.068f, 0.44f},
        {0.92f, 0.95f, 0.060f, 0.41f},
        {0.92f, 0.70f, 0.052f, 0.37f},
    };
    for (int y = 0; y < kSize; ++y) {
        const float ty = float(y) / float(kSize - 1);
        const float br = 30.0f - ty * 7.0f;
        const float bg = 215.0f - ty * 42.0f;
        const float bb = 96.0f - ty * 22.0f;
        for (int x = 0; x < kSize; ++x) {
            int hits = 0;
            for (int qy = 0; qy < 4; ++qy) {
                for (int qx = 0; qx < 4; ++qx) {
                    const float fx = float(x) + (float(qx) + 0.5f) * 0.25f - 0.5f;
                    const float fy = float(y) + (float(qy) + 0.5f) * 0.25f - 0.5f;
                    const float u0 = (fx / float(kSize - 1)) * 2.0f - 1.0f;
                    const float v0 = (fy / float(kSize - 1)) * 2.0f - 1.0f;
                    const float u = ct * u0 + st * v0;
                    const float v = -st * u0 + ct * v0;
                    bool in = false;
                    for (const auto& a : kArcs) {
                        const float dv = v - a.cy;
                        if (dv >= 0.0f) continue;
                        const float ang = std::atan2(u, -dv);
                        if (std::fabs(ang) <= a.ma) {
                            const float dist = std::sqrt(u * u + dv * dv);
                            if (std::fabs(dist - a.r) <= a.hw) { in = true; break; }
                        } else {
                            const float ca_ = (ang > 0.0f) ? a.ma : -a.ma;
                            const float cu = a.r * std::sin(ca_), cv = a.cy - a.r * std::cos(ca_);
                            const float du = u - cu, dcv = v - cv;
                            if (du * du + dcv * dcv <= a.hw * a.hw) { in = true; break; }
                        }
                    }
                    if (in) ++hits;
                }
            }
            const float w = float(hits) * (1.0f / 16.0f);
            const size_t idx = (size_t(y) * kSize + x) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(br * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(bg * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(bb * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 3] = 255;
        }
    }
    apply_round_corners(rgba, 32.0f);
}

void build_soundcloud_rgba(std::vector<uint8_t>& rgba)
{
    rgba.assign(size_t(kSize) * kSize * 4, 255);
    // Crisp official-style SoundCloud orange gradient (#FF7A00 -> #FF3A00) + 8 rounded vertical waveform bars & cloud silhouette
    struct Bar { float x0, x1, y_top; };
    constexpr Bar kBars[8] = {
        {-0.76f, -0.715f,  0.07f},
        {-0.67f, -0.625f, -0.05f},
        {-0.58f, -0.535f,  0.01f},
        {-0.49f, -0.445f, -0.15f},
        {-0.40f, -0.355f, -0.09f},
        {-0.31f, -0.265f, -0.24f},
        {-0.22f, -0.175f, -0.19f},
        {-0.13f, -0.085f, -0.27f},
    };
    constexpr float kBaseY = 0.27f;
    for (int y = 0; y < kSize; ++y) {
        const float ty = float(y) / float(kSize - 1);
        const float br = 255.0f;
        const float bg = 126.0f - ty * 74.0f;
        const float bb = 14.0f - ty * 14.0f;
        for (int x = 0; x < kSize; ++x) {
            int hits = 0;
            for (int qy = 0; qy < 4; ++qy) {
                for (int qx = 0; qx < 4; ++qx) {
                    const float fx = float(x) + (float(qx) + 0.5f) * 0.25f - 0.5f;
                    const float fy = float(y) + (float(qy) + 0.5f) * 0.25f - 0.5f;
                    const float u = (fx / float(kSize - 1)) * 2.0f - 1.0f;
                    const float v = (fy / float(kSize - 1)) * 2.0f - 1.0f;
                    bool in = false;
                    for (const auto& b : kBars) {
                        const float cx = 0.5f * (b.x0 + b.x1);
                        const float r = 0.5f * (b.x1 - b.x0);
                        if (u >= b.x0 && u <= b.x1 && v >= b.y_top + r && v <= kBaseY - r) {
                            in = true;
                            break;
                        }
                        const float dy1 = v - (b.y_top + r);
                        const float dy2 = v - (kBaseY - r);
                        const float dx = u - cx;
                        if (dx * dx + dy1 * dy1 <= r * r || dx * dx + dy2 * dy2 <= r * r) {
                            in = true;
                            break;
                        }
                    }
                    // Right cloud body (main upper dome + mid shoulder + rounded right nose + flat bottom)
                    if (!in && v <= kBaseY && u >= -0.025f) {
                        const float d_main  = (u - 0.20f) * (u - 0.20f) + (v + 0.04f) * (v + 0.04f);
                        const float d_left  = (u - 0.03f) * (u - 0.03f) + (v + 0.01f) * (v + 0.01f);
                        const float d_right = (u - 0.52f) * (u - 0.52f) + (v - 0.085f) * (v - 0.085f);
                        if (d_main <= 0.315f * 0.315f || d_left <= 0.22f * 0.22f || d_right <= 0.185f * 0.185f) {
                            in = true;
                        } else if (u >= -0.01f && u <= 0.52f && v >= -0.08f && v <= kBaseY) {
                            in = true;
                        }
                    }
                    if (in) ++hits;
                }
            }
            const float w = float(hits) * (1.0f / 16.0f);
            const size_t idx = (size_t(y) * kSize + x) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(br * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(bg * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(bb * (1.0f - w) + 255.0f * w), 0.0f, 255.0f));
            rgba[idx + 3] = 255;
        }
    }
    apply_round_corners(rgba, 32.0f);
}

std::vector<uint8_t> g_spotify_rgba, g_spotify_linear;
std::vector<uint8_t> g_apple_rgba, g_apple_linear;
std::vector<uint8_t> g_soundcloud_rgba, g_soundcloud_linear;
std::vector<uint8_t> g_ihack_icon_tiled;

void build_ihack_icon_rgba(std::vector<uint8_t>& rgba)
{
    rgba.assign(size_t(kSize) * kSize * 4, 0);
    const float cx = 127.5f, cy = 127.5f;
    auto dist_seg = [](float px, float py, float ax, float ay, float bx, float by) -> float {
        float dx = bx - ax, dy = by - ay;
        float l2 = dx * dx + dy * dy;
        float t = (l2 > 0.0f) ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
        float qx = ax + t * dx, qy = ay + t * dy;
        return std::sqrt((px - qx) * (px - qx) + (py - qy) * (py - qy));
    };
    auto in_ihack_glyph = [&](float u, float v) -> int {
        // 1 = cyan cyber reticle / signal arcs, 2 = bright music note + core
        const float r = std::sqrt(u * u + v * v);
        // Outer broken scanner reticle ring + corner ticks
        if (r >= 0.66f && r <= 0.74f && (std::abs(u) > 0.22f && std::abs(v) > 0.22f)) return 1;
        // Inner broadcast arcs (left & right signal waves)
        if (r >= 0.43f && r <= 0.495f && std::abs(u) > std::abs(v) * 0.78f && std::abs(v) < 0.36f) return 1;
        // Music note: vertical stem, angled flag, tilted oval notehead
        if (dist_seg(u, v, 0.04f, -0.34f, 0.04f, 0.22f) <= 0.052f) return 2;
        if (dist_seg(u, v, 0.04f, -0.34f, 0.26f, -0.20f) <= 0.052f) return 2;
        if (dist_seg(u, v, 0.26f, -0.20f, 0.23f, -0.05f) <= 0.042f) return 2;
        const float hx = (u + 0.07f), hy = (v - 0.23f);
        const float rx = hx * 0.90f + hy * 0.42f;
        const float ry = -hx * 0.42f + hy * 0.90f;
        if ((rx * rx) / (0.165f * 0.165f) + (ry * ry) / (0.115f * 0.115f) <= 1.0f) return 2;
        return 0;
    };
    for (int y = 0; y < kSize; ++y) {
        const float ty = float(y) / float(kSize - 1);
        for (int x = 0; x < kSize; ++x) {
            const float dx = float(x) - cx, dy = float(y) - cy;
            const float rdist = std::sqrt(dx * dx + dy * dy);
            const float disc_a = std::clamp((128.25f - rdist) / 0.8f + 0.5f, 0.0f, 1.0f);
            // Deep cyber midnight-teal dark disc gradient + subtle grid scanline
            float br = 12.0f + (1.0f - ty) * 14.0f;
            float bg = 24.0f + (1.0f - ty) * 26.0f;
            float bb = 38.0f + (1.0f - ty) * 34.0f;
            if ((y % 6) == 0) { br *= 1.12f; bg *= 1.12f; bb *= 1.12f; }
            int hit1 = 0, hit2 = 0;
            for (int qy = 0; qy < 4; ++qy) {
                for (int qx = 0; qx < 4; ++qx) {
                    const float fx = float(x) + (float(qx) + 0.5f) * 0.25f - 0.5f;
                    const float fy = float(y) + (float(qy) + 0.5f) * 0.25f - 0.5f;
                    const float u = (fx - cx) / 118.0f;
                    const float v = (fy - cy) / 118.0f;
                    const int g = in_ihack_glyph(u, v);
                    if (g == 1) ++hit1;
                    else if (g == 2) ++hit2;
                }
            }
            const float w1 = float(hit1) * (1.0f / 16.0f);
            const float w2 = float(hit2) * (1.0f / 16.0f);
            const float wt = std::min(1.0f, w1 + w2);
            // Teal/cyan reticle + luminous mint-cyan note
            const float r1 = 22.0f, g1 = 214.0f, b1 = 232.0f;
            const float r2 = 88.0f, g2 = 255.0f, b2 = 210.0f;
            float cr = br, cg = bg, cb = bb;
            if (wt > 0.0f) {
                const float fg_r = (w1 * r1 + w2 * r2) / wt;
                const float fg_g = (w1 * g1 + w2 * g2) / wt;
                const float fg_b = (w1 * b1 + w2 * b2) / wt;
                cr = br * (1.0f - wt) + fg_r * wt;
                cg = bg * (1.0f - wt) + fg_g * wt;
                cb = bb * (1.0f - wt) + fg_b * wt;
            }
            const size_t idx = (size_t(y) * kSize + x) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(cr), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(cg), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(cb), 0.0f, 255.0f));
            rgba[idx + 3] = uint8_t(std::clamp(std::nearbyint(disc_a * 255.0f), 0.0f, 255.0f));
        }
    }
}

void build_apple_music_icons_128();
void build_smooth_mesh_bg_pair_128(std::vector<uint8_t>& top_tiled128, std::vector<uint8_t>& bot_tiled128,
                                   int idle_src_kind, const std::vector<uint8_t>* art_rgba256);

void build_apple_music_icons_128()
{
    auto sd_round_box = [](float px, float py, float bx, float by, float r) -> float {
        float qx = std::fabs(px) - bx + r;
        float qy = std::fabs(py) - by + r;
        float out_d = std::sqrt(std::max(qx, 0.0f) * std::max(qx, 0.0f) + std::max(qy, 0.0f) * std::max(qy, 0.0f));
        float in_d = std::min(std::max(qx, qy), 0.0f);
        return out_d + in_d - r;
    };
    auto sd_seg = [](float px, float py, float ax, float ay, float bx, float by) -> float {
        float dx = bx - ax, dy = by - ay;
        float l2 = dx * dx + dy * dy;
        float t = (l2 > 0.0f) ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
        float qx = ax + t * dx, qy = ay + t * dy;
        return std::sqrt((px - qx) * (px - qx) + (py - qy) * (py - qy));
    };
    // Signed distance to triangle (CCW vertices a, b, c) with rounded radius r
    auto sd_round_tri = [&](float px, float py, float ax, float ay, float bx, float by, float cx, float cy, float r) -> float {
        float e0x = bx - ax, e0y = by - ay;
        float e1x = cx - bx, e1y = cy - by;
        float e2x = ax - cx, e2y = ay - cy;
        float v0x = px - ax, v0y = py - ay;
        float v1x = px - bx, v1y = py - by;
        float v2x = px - cx, v2y = py - cy;
        float d0 = sd_seg(px, py, ax, ay, bx, by);
        float d1 = sd_seg(px, py, bx, by, cx, cy);
        float d2 = sd_seg(px, py, cx, cy, ax, ay);
        float s = (e0x * (cy - ay) - e0y * (cx - ax) >= 0.0f) ? 1.0f : -1.0f;
        bool inside = (s * (e0x * v0y - e0y * v0x) >= 0.0f) &&
                      (s * (e1x * v1y - e1y * v1x) >= 0.0f) &&
                      (s * (e2x * v2y - e2y * v2x) >= 0.0f);
        float md = std::min({d0, d1, d2});
        return (inside ? -md : md) - r;
    };
    // Single rounded '9'-style Apple Music quotation mark centered at (qx, qy)
    auto in_quote_mark = [&](float u, float v, float qx, float qy, float sc) -> bool {
        float x = (u - qx) / sc;
        float y = (v - qy) / sc;
        // Circular top lobe
        float hd = std::sqrt(x * x + (y + 0.065f) * (y + 0.065f));
        if (hd <= 0.095f) return true;
        // Curved comma tail sweeping from right side of lobe down-left
        if (sd_seg(x, y, 0.048f, -0.030f, 0.020f, 0.070f) <= 0.044f) return true;
        if (sd_seg(x, y, 0.020f, 0.070f, -0.042f, 0.135f) <= 0.036f) return true;
        return false;
    };
    // Speech bubble SDF (rounded box + bottom-left Apple Music speech tail)
    auto sd_speech_bubble = [&](float u, float v, float scale) -> float {
        float x = u / scale;
        float y = (v + 0.04f * scale) / scale;
        float d_box = sd_round_box(x, y + 0.05f, 0.56f, 0.42f, 0.19f);
        float d_tail = sd_round_tri(x, y, -0.35f, 0.31f, -0.11f, 0.31f, -0.39f, 0.56f, 0.038f);
        return std::min(d_box, d_tail) * scale;
    };

    for (size_t id = 0; id < kAmIconSmoothBg; ++id) {
        if (id == kAmIconSmoothBgBot) continue;
        std::vector<uint8_t> rgba(size_t(kIcon128) * kIcon128 * 4, 0);
        for (int y = 0; y < kIcon128; ++y) {
            for (int x = 0; x < kIcon128; ++x) {
                float sum_a = 0.0f;
                for (int qy = 0; qy < 4; ++qy) {
                    for (int qx = 0; qx < 4; ++qx) {
                        const float fx = float(x) + (float(qx) + 0.5f) * 0.25f;
                        const float fy = float(y) + (float(qy) + 0.5f) * 0.25f;
                        const float u = (fx / float(kIcon128)) * 2.0f - 1.0f;
                        const float v = (fy / float(kIcon128)) * 2.0f - 1.0f;
                        float sa = 0.0f;

                        if (id == kAmIconLyricsOutline) {
                            // Exact Apple Music inactive Lyrics icon: speech-bubble outline + two '99' quotes inside
                            float db = sd_speech_bubble(u, v, 1.0f);
                            bool ring = (db <= 0.0f && db >= -0.105f);
                            bool qm = in_quote_mark(u, v, -0.165f, -0.09f, 1.0f) ||
                                      in_quote_mark(u, v,  0.165f, -0.09f, 1.0f);
                            if (ring || qm) sa = 1.0f;
                        } else if (id == kAmIconPlay) {
                            float d = sd_round_tri(u, v, -0.34f, -0.46f, -0.34f, 0.46f, 0.46f, 0.0f, 0.065f);
                            if (d <= 0.0f) sa = 1.0f;
                        } else if (id == kAmIconPause) {
                            float d1 = sd_round_box(u + 0.24f, v, 0.125f, 0.46f, 0.065f);
                            float d2 = sd_round_box(u - 0.24f, v, 0.125f, 0.46f, 0.065f);
                            if (std::min(d1, d2) <= 0.0f) sa = 1.0f;
                        } else if (id == kAmIconForward) {
                            float d1 = sd_round_tri(u, v, -0.62f, -0.37f, -0.62f, 0.37f, 0.01f, 0.0f, 0.052f);
                            float d2 = sd_round_tri(u, v,  0.02f, -0.37f,  0.02f, 0.37f, 0.65f, 0.0f, 0.052f);
                            if (std::min(d1, d2) <= 0.0f) sa = 1.0f;
                        } else if (id == kAmIconRewind) {
                            float d1 = sd_round_tri(u, v,  0.62f, -0.37f,  0.62f, 0.37f, -0.01f, 0.0f, 0.052f);
                            float d2 = sd_round_tri(u, v, -0.02f, -0.37f, -0.02f, 0.37f, -0.65f, 0.0f, 0.052f);
                            if (std::min(d1, d2) <= 0.0f) sa = 1.0f;
                        } else if (id == kAmIconVolLow || id == kAmIconVolHigh) {
                            float sx = (id == kAmIconVolHigh) ? (u + 0.18f) : u;
                            float d_body = sd_round_box(sx + 0.18f, v, 0.14f, 0.17f, 0.04f);
                            float d_cone = sd_round_tri(sx, v, -0.14f, 0.0f, 0.18f, -0.36f, 0.18f, 0.36f, 0.04f);
                            if (std::min(d_body, d_cone) <= 0.0f) sa = 1.0f;
                            if (id == kAmIconVolHigh && sa < 1.0f) {
                                float dx = u + 0.02f;
                                float rd = std::sqrt(dx * dx + v * v);
                                float ang = std::atan2(std::fabs(v), dx);
                                if (dx > 0.0f && ang <= 0.68f) {
                                    if (std::fabs(rd - 0.36f) <= 0.048f || std::fabs(rd - 0.58f) <= 0.048f) sa = 1.0f;
                                }
                            }
                        } else if (id == kAmIconSource) {
                            // Apple AirPlay / Audio Output icon: concentric broadcast arcs + upward solid triangle at bottom
                            float cy = -0.08f;
                            float dy = v - cy;
                            float rd = std::sqrt(u * u + dy * dy);
                            float ang = std::atan2(dy, u); // -pi..pi, bottom opening is around +pi/2
                            bool gap_bot = (dy > 0.08f && std::fabs(u) < dy * 0.92f);
                            if (!gap_bot) {
                                if (std::fabs(rd - 0.62f) <= 0.055f || std::fabs(rd - 0.37f) <= 0.055f) sa = 1.0f;
                            }
                            if (rd <= 0.12f) sa = 1.0f;
                            float d_tri = sd_round_tri(u, v, 0.0f, 0.18f, -0.31f, 0.64f, 0.31f, 0.64f, 0.04f);
                            if (d_tri <= 0.0f) sa = 1.0f;
                            (void)ang;
                        } else if (id == kAmIconQueueList) {
                            // Apple Music Up Next bullet list: 3 circular dots on left + 3 horizontal rounded bars on right
                            constexpr float rows[3] = {-0.34f, 0.0f, 0.34f};
                            for (float ry : rows) {
                                float dd = std::sqrt((u + 0.48f) * (u + 0.48f) + (v - ry) * (v - ry));
                                if (dd <= 0.085f) { sa = 1.0f; break; }
                                if (sd_round_box(u - 0.12f, v - ry, 0.44f, 0.058f, 0.055f) <= 0.0f) { sa = 1.0f; break; }
                            }
                        } else if (id == kAmIconMoreCircle) {
                            // Apple Music '•••' circle button
                            float r = std::sqrt(u * u + v * v);
                            if (r <= 0.86f) sa = 0.22f;
                            for (float cx_dot : {-0.34f, 0.0f, 0.34f}) {
                                float dd = std::sqrt((u - cx_dot) * (u - cx_dot) + v * v);
                                if (dd <= 0.105f) { sa = 1.0f; break; }
                            }
                        }
                        sum_a += sa;
                    }
                }
                const float a = std::clamp(sum_a * (1.0f / 16.0f), 0.0f, 1.0f);
                const size_t idx = (size_t(y) * kIcon128 + x) * 4;
                if (a > 0.002f) {
                    rgba[idx + 0] = 255;
                    rgba[idx + 1] = 255;
                    rgba[idx + 2] = 255;
                    rgba[idx + 3] = uint8_t(std::clamp(std::nearbyint(a * 255.0f), 0.0f, 255.0f));
                }
            }
        }
        encode_rgba_128_tiled(rgba, g_am_icons_tiled[id]);
    }
    build_smooth_mesh_bg_pair_128(g_am_icons_tiled[kAmIconSmoothBg], g_am_icons_tiled[kAmIconSmoothBgBot], 0, nullptr);
    if (g_am_icons_tiled[kAmIconSmoothBg].size() == kTex128Bytes) {
        std::memcpy(g_bg_ds_buf[0], g_am_icons_tiled[kAmIconSmoothBg].data(), kTex128Bytes);
        std::memcpy(g_bg_ds_buf[1], g_am_icons_tiled[kAmIconSmoothBg].data(), kTex128Bytes);
        g_bg_ds_slot.store(0, std::memory_order_release);
    }
    if (g_am_icons_tiled[kAmIconSmoothBgBot].size() == kTex128Bytes) {
        std::memcpy(g_bg_bot_ds_buf[0], g_am_icons_tiled[kAmIconSmoothBgBot].data(), kTex128Bytes);
        std::memcpy(g_bg_bot_ds_buf[1], g_am_icons_tiled[kAmIconSmoothBgBot].data(), kTex128Bytes);
        g_bg_bot_ds_slot.store(0, std::memory_order_release);
    }
    g_am_icons_ready.store(true, std::memory_order_release);
}

void build_smooth_mesh_bg_rgba_pair_128(std::vector<uint8_t>& top_rgba128, std::vector<uint8_t>& bot_rgba128,
                                        int src_kind, const std::vector<uint8_t>* art_rgba)
{
    // 5-anchor 2D Apple Music atmospheric mesh gradient (top-left, top-right, center-bloom, bottom-left, bottom-right)
    // rendered in floating-point with 4x4 Bayer ordered dithering before BC7 encoding -> silky smooth bilinear blend, zero lines!
    float c_tl[3], c_tr[3], c_mid[3], c_bl[3], c_br[3];
    auto set_rgb = [](float dst[3], float r, float g, float b) { dst[0] = r; dst[1] = g; dst[2] = b; };

    const bool use_art = g_has_track_art.load(std::memory_order_acquire) &&
                         art_rgba && art_rgba->size() >= size_t(kSize) * kSize * 4;
    if (use_art) {
        auto sample_quadrant = [&](int x0, int x1, int y0, int y1, float out_c[3]) {
            double wr = 0.0, wg = 0.0, wb = 0.0, wt = 0.0;
            double gr = 0.0, gg = 0.0, gb = 0.0, gt = 0.0;
            for (int y = y0; y < y1; y += 4) {
                for (int x = x0; x < x1; x += 4) {
                    const uint8_t* p = &(*art_rgba)[(size_t(y) * kSize + x) * 4];
                    if (p[3] < 160) continue;
                    const float r = p[0] / 255.0f, g = p[1] / 255.0f, b = p[2] / 255.0f;
                    const float mx = std::max({r, g, b}), mn = std::min({r, g, b});
                    if (mx < 0.07f) continue;
                    const float sat = (mx > 1e-4f) ? ((mx - mn) / mx) : 0.0f;
                    const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                    const float gw = 0.25f + 0.75f * (1.0f - std::fabs(lum - 0.45f));
                    gr += r * gw; gg += g * gw; gb += b * gw; gt += gw;
                    if (sat >= 0.10f) {
                        const float cw = (0.25f + sat * 1.4f) * gw;
                        wr += r * cw; wg += g * cw; wb += b * cw; wt += cw;
                    }
                }
            }
            float fr = 0.24f, fg = 0.18f, fb = 0.22f;
            if (wt > 2.5) {
                fr = float(wr / wt) * 0.78f + float(gr / std::max(1e-4, gt)) * 0.22f;
                fg = float(wg / wt) * 0.78f + float(gg / std::max(1e-4, gt)) * 0.22f;
                fb = float(wb / wt) * 0.78f + float(gb / std::max(1e-4, gt)) * 0.22f;
            } else if (gt > 0.5) {
                fr = float(gr / gt); fg = float(gg / gt); fb = float(gb / gt);
            }
            // Contrast-safe luminance & saturation shaping for crisp white typography
            float mx = std::max({fr, fg, fb}), mn = std::min({fr, fg, fb});
            if (mx > 1e-4f && (mx - mn) / mx > 0.06f) {
                const float sat = (mx - mn) / mx;
                const float tsat = std::clamp(sat * 1.25f, 0.20f, 0.80f);
                const float sc = tsat / sat;
                fr = mx - (mx - fr) * sc;
                fg = mx - (mx - fg) * sc;
                fb = mx - (mx - fb) * sc;
            }
            const float lum = 0.2126f * fr + 0.7152f * fg + 0.0722f * fb;
            if (lum > 0.43f) {
                const float k = 0.41f / lum;
                fr *= k; fg *= k; fb *= k;
            } else if (lum < 0.15f) {
                const float k = 0.18f / std::max(0.03f, lum);
                fr = std::min(1.0f, fr * k); fg = std::min(1.0f, fg * k); fb = std::min(1.0f, fb * k);
            }
            out_c[0] = fr * 255.0f;
            out_c[1] = fg * 255.0f;
            out_c[2] = fb * 255.0f;
        };
        sample_quadrant(12, 136, 12, 136, c_tl);
        sample_quadrant(120, 244, 12, 136, c_tr);
        sample_quadrant(48, 208, 48, 208, c_mid);
        sample_quadrant(12, 136, 120, 244, c_bl);
        sample_quadrant(120, 244, 120, 244, c_br);
        // Gently deepen the lower player controls region just like iOS Apple Music so white controls & dock shine
        for (int c = 0; c < 3; ++c) {
            c_bl[c] *= 0.64f;
            c_br[c] *= 0.54f;
        }
    } else if (src_kind == 3) {
        // SoundCloud idle multi-toned mesh (burnt orange -> amber glow -> deep rust-sienna -> warm espresso)
        set_rgb(c_tl,  188.0f,  76.0f,  18.0f);
        set_rgb(c_tr,  146.0f,  46.0f,  22.0f);
        set_rgb(c_mid, 162.0f,  58.0f,  18.0f);
        set_rgb(c_bl,   88.0f,  30.0f,  16.0f);
        set_rgb(c_br,   48.0f,  18.0f,  15.0f);
    } else if (src_kind == 1) {
        // Spotify idle multi-toned mesh (emerald jade -> deep forest -> dark pine-teal -> charcoal green)
        set_rgb(c_tl,   28.0f, 128.0f,  66.0f);
        set_rgb(c_tr,   20.0f,  92.0f,  62.0f);
        set_rgb(c_mid,  24.0f, 108.0f,  56.0f);
        set_rgb(c_bl,   15.0f,  56.0f,  36.0f);
        set_rgb(c_br,   12.0f,  34.0f,  24.0f);
    } else if (src_kind == 2) {
        // Apple Music idle multi-toned mesh (crimson rose -> berry wine -> warm burgundy -> dark plum)
        set_rgb(c_tl,  176.0f,  38.0f,  74.0f);
        set_rgb(c_tr,  138.0f,  32.0f,  86.0f);
        set_rgb(c_mid, 152.0f,  36.0f,  66.0f);
        set_rgb(c_bl,   84.0f,  22.0f,  42.0f);
        set_rgb(c_br,   48.0f,  16.0f,  30.0f);
    } else {
        // Local Music idle multi-toned mesh (blending warm amber-gold, coral-terracotta, rose-crimson & dark espresso from the Local Music icon!)
        set_rgb(c_tl,  178.0f,  82.0f,  42.0f);
        set_rgb(c_tr,  148.0f,  44.0f,  62.0f);
        set_rgb(c_mid, 156.0f,  64.0f,  44.0f);
        set_rgb(c_bl,   88.0f,  34.0f,  32.0f);
        set_rgb(c_br,   44.0f,  20.0f,  24.0f);
    }

    static constexpr float kBayer4x4[4][4] = {
        {-0.46875f,  0.03125f, -0.34375f,  0.15625f},
        { 0.28125f, -0.21875f,  0.40625f, -0.09375f},
        {-0.28125f,  0.21875f, -0.40625f,  0.09375f},
        { 0.46875f, -0.03125f,  0.34375f, -0.15625f},
    };
    auto smooth01 = [](float t) -> float {
        t = std::clamp(t, 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };

    // Full-bleed 864x1536 (exact 9:16 portrait phone screen) covered seamlessly by two overlapping 864x864 GPU-bilinear quads:
    //   Top tile (IMG_AmSmoothBgTop, VALIGN_TOP):    screen y =   0 .. 864
    //   Bot tile (IMG_AmSmoothBgBot, VALIGN_BOTTOM): screen y = 672 .. 1536 (192-unit overlap across y = 672 .. 864)
    // Both tiles sample the exact same continuous 2D mesh field (u, sy / 1536.0f), and Bot smoothly alpha-fades 0 -> 255
    // across y = 0..25 (screen y = 675..844, strictly over solid Top), guaranteeing ZERO black bars and ZERO seam!
    auto fill_tile = [&](std::vector<uint8_t>& dst_rgba, float y_off_fwui, bool fade_overlap) {
        dst_rgba.assign(size_t(kIcon128) * kIcon128 * 4, 255);
        for (int y = 0; y < kIcon128; ++y) {
            const float sy = y_off_fwui + ((float(y) + 0.5f) / float(kIcon128)) * 864.0f;
            const float v = std::clamp(sy / 1536.0f, 0.0f, 1.0f);
            const float sv = smooth01(v);
            uint8_t a_byte = 255;
            if (fade_overlap && y < 26) {
                const float at = (y == 0) ? 0.0f : smooth01(float(y) / 25.0f);
                a_byte = uint8_t(std::clamp(std::nearbyint(at * 255.0f), 0.0f, 255.0f));
            }
            for (int x = 0; x < kIcon128; ++x) {
                const float u = (float(x) + 0.5f) / float(kIcon128);
                const float su = smooth01(u);
                const float dx = u - 0.44f;
                const float dy = v - 0.32f;
                const float bloom = std::exp(-(dx * dx * 3.2f + dy * dy * 2.5f)) * 0.44f;
                const float dith = kBayer4x4[y & 3][x & 3] * 0.45f;
                const size_t idx = (size_t(y) * kIcon128 + x) * 4;
                for (int c = 0; c < 3; ++c) {
                    const float top = c_tl[c] * (1.0f - su) + c_tr[c] * su;
                    const float bot = c_bl[c] * (1.0f - su) + c_br[c] * su;
                    const float base = top * (1.0f - sv) + bot * sv;
                    const float val = base * (1.0f - bloom) + c_mid[c] * bloom + dith;
                    dst_rgba[idx + c] = uint8_t(std::clamp(std::nearbyint(val), 0.0f, 255.0f));
                }
                dst_rgba[idx + 3] = a_byte;
            }
        }
    };
    fill_tile(top_rgba128, 0.0f,   false);
    fill_tile(bot_rgba128, 672.0f, true);
}

void build_smooth_mesh_bg_pair_128(std::vector<uint8_t>& top_tiled128, std::vector<uint8_t>& bot_tiled128,
                                   int idle_src_kind, const std::vector<uint8_t>* art_rgba256)
{
    std::vector<uint8_t> top_rgba, bot_rgba;
    build_smooth_mesh_bg_rgba_pair_128(top_rgba, bot_rgba, idle_src_kind, art_rgba256);
    encode_rgba_128_tiled(top_rgba, top_tiled128);
    encode_rgba_128_tiled(bot_rgba, bot_tiled128);
}

void encode_rgba_both(const std::vector<uint8_t>& rgba, std::vector<uint8_t>* tiled, std::vector<uint8_t>* linear);

std::vector<uint8_t> g_last_widget_rgba;
std::vector<uint8_t> g_last_bg_top_rgba128;
std::vector<uint8_t> g_last_bg_bot_rgba128;
std::atomic<uint64_t> g_art_fade_gen{0};

void publish_shm_art(const std::vector<uint8_t>& lin, const std::vector<uint8_t>* app_rgba,
                     const std::vector<uint8_t>* pre_tiled = nullptr)
{
    ensure_logo_shm();
    const bool valid_rgba = (app_rgba && app_rgba->size() == size_t(kSize) * kSize * 4);
    std::vector<uint8_t> next_bg_top_rgba, next_bg_bot_rgba;
    std::vector<uint8_t> final_bg_top_tiled, final_bg_bot_tiled;
    std::vector<uint8_t> final_tiled;
    if (valid_rgba) {
        if (g_has_track_art.load(std::memory_order_acquire)) {
            update_ambient_palette_from_rgba(*app_rgba);
        }
        build_smooth_mesh_bg_rgba_pair_128(next_bg_top_rgba, next_bg_bot_rgba,
                                           g_cur_idle_src_kind.load(std::memory_order_acquire), app_rgba);
        encode_rgba_128_tiled(next_bg_top_rgba, final_bg_top_tiled);
        encode_rgba_128_tiled(next_bg_bot_rgba, final_bg_bot_tiled);
        if (pre_tiled && pre_tiled->size() == kTexBytes) {
            final_tiled = *pre_tiled;
        } else {
            encode_rgba_both(*app_rgba, &final_tiled, nullptr);
        }
    }
    if (g_art_shm) {
        if (valid_rgba) {
            memcpy(g_art_shm->rgba, app_rgba->data(), app_rgba->size());
            g_art_shm->width = kSize;
            g_art_shm->height = kSize;
        } else {
            g_art_shm->width = 0;
            g_art_shm->height = 0;
        }
        MemoryBarrier();
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_art_shm->seq));
    }
    const uint64_t my_gen = g_art_fade_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
    const bool can_crossfade =
        valid_rgba &&
        g_last_widget_rgba.size() == app_rgba->size() &&
        std::memcmp(g_last_widget_rgba.data(), app_rgba->data(), app_rgba->size()) != 0;
    if (can_crossfade) {
        std::vector<uint8_t> from_rgba = g_last_widget_rgba;
        std::vector<uint8_t> to_rgba = *app_rgba;
        std::vector<uint8_t> from_bg_top = (g_last_bg_top_rgba128.size() == next_bg_top_rgba.size()) ? g_last_bg_top_rgba128 : next_bg_top_rgba;
        std::vector<uint8_t> to_bg_top   = next_bg_top_rgba;
        std::vector<uint8_t> from_bg_bot = (g_last_bg_bot_rgba128.size() == next_bg_bot_rgba.size()) ? g_last_bg_bot_rgba128 : next_bg_bot_rgba;
        std::vector<uint8_t> to_bg_bot   = next_bg_bot_rgba;
        std::vector<uint8_t> fin_lin = lin;
        g_last_widget_rgba = *app_rgba;
        g_last_bg_top_rgba128 = std::move(next_bg_top_rgba);
        g_last_bg_bot_rgba128 = std::move(next_bg_bot_rgba);
        std::thread([from_rgba = std::move(from_rgba), to_rgba = std::move(to_rgba),
                     from_bg_top = std::move(from_bg_top), to_bg_top = std::move(to_bg_top),
                     from_bg_bot = std::move(from_bg_bot), to_bg_bot = std::move(to_bg_bot),
                     final_tiled = std::move(final_tiled),
                     final_bg_top_tiled = std::move(final_bg_top_tiled),
                     final_bg_bot_tiled = std::move(final_bg_bot_tiled),
                     fin_lin = std::move(fin_lin), my_gen]() {
            std::vector<uint8_t> blend_logo(to_rgba.size());
            std::vector<uint8_t> blend_bg_top(to_bg_top.size());
            std::vector<uint8_t> blend_bg_bot(to_bg_bot.size());
            std::vector<uint8_t> step_tiled, step_lin, step_bg_top_tiled, step_bg_bot_tiled;
            constexpr int kSteps = 10;
            for (int s = 1; s < kSteps; ++s) {
                if (g_stop.load() || g_art_fade_gen.load(std::memory_order_acquire) != my_gen) return;
                const float t = float(s) / float(kSteps);
                const float e = t * t * (3.0f - 2.0f * t); // smoothstep S-curve for natural Apple Music crossfade
                const int ie = int(e * 256.0f + 0.5f);
                const int inv = 256 - ie;
                for (size_t i = 0; i < blend_logo.size(); ++i) {
                    blend_logo[i] = uint8_t((int(from_rgba[i]) * inv + int(to_rgba[i]) * ie) >> 8);
                }
                for (size_t i = 0; i < blend_bg_top.size(); ++i) {
                    blend_bg_top[i] = uint8_t((int(from_bg_top[i]) * inv + int(to_bg_top[i]) * ie) >> 8);
                }
                for (size_t i = 0; i < blend_bg_bot.size(); ++i) {
                    blend_bg_bot[i] = uint8_t((int(from_bg_bot[i]) * inv + int(to_bg_bot[i]) * ie) >> 8);
                }
                encode_rgba_both(blend_logo, &step_tiled, g_logo_shm ? &step_lin : nullptr);
                encode_rgba_128_tiled(blend_bg_top, step_bg_top_tiled);
                encode_rgba_128_tiled(blend_bg_bot, step_bg_bot_tiled);
                if (g_stop.load() || g_art_fade_gen.load(std::memory_order_acquire) != my_gen) return;
                refresh_live_bg_pair_gpu(step_bg_top_tiled, step_bg_bot_tiled);
                refresh_live_logo_gpu(step_tiled);
                if (g_logo_shm && step_lin.size() == kTexBytes) {
                    memcpy(g_logo_shm->linear_bc7, step_lin.data(), kTexBytes);
                    MemoryBarrier();
                    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_logo_shm->seq));
                }
                Sleep(24); // ~0.24s silky smoothstep GPU crossfade on album cover and full-screen 864x1536 atmospheric background
            }
            if (!g_stop.load() && g_art_fade_gen.load(std::memory_order_acquire) == my_gen) {
                refresh_live_bg_pair_gpu(final_bg_top_tiled, final_bg_bot_tiled);
                refresh_live_logo_gpu(final_tiled);
                if (g_logo_shm && fin_lin.size() == kTexBytes) {
                    memcpy(g_logo_shm->linear_bc7, fin_lin.data(), kTexBytes);
                    MemoryBarrier();
                    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_logo_shm->seq));
                }
            }
        }).detach();
    } else {
        if (valid_rgba) {
            g_last_widget_rgba = *app_rgba;
            g_last_bg_top_rgba128 = std::move(next_bg_top_rgba);
            g_last_bg_bot_rgba128 = std::move(next_bg_bot_rgba);
            refresh_live_bg_pair_gpu(final_bg_top_tiled, final_bg_bot_tiled);
            refresh_live_logo_gpu(final_tiled);
        }
        if (g_logo_shm && lin.size() == kTexBytes) {
            memcpy(g_logo_shm->linear_bc7, lin.data(), kTexBytes);
            MemoryBarrier();
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_logo_shm->seq));
        }
    }
}

void encode_rgba_both(const std::vector<uint8_t>& rgba, std::vector<uint8_t>* tiled, std::vector<uint8_t>* linear)
{
    if (tiled) tiled->resize(kTexBytes);
    if (linear) linear->resize(kTexBytes);
    int px[16][4];
    for (int by = 0; by < kBlocks; ++by) {
        for (int bx = 0; bx < kBlocks; ++bx) {
            for (int i = 0; i < 16; ++i) {
                const uint8_t* s = &rgba[(size_t(by * 4 + i / 4) * kSize + bx * 4 + i % 4) * 4];
                for (int c = 0; c < 4; ++c) px[i][c] = s[c];
            }
            uint8_t blk[16];
            encode_block(px, blk);
            if (tiled) memcpy(&(*tiled)[tiled_offset(bx, by)], blk, 16);
            if (linear) memcpy(&(*linear)[(size_t(by) * kBlocks + bx) * 16], blk, 16);
        }
    }
}

void crop_square_trim_black_rgba(std::vector<uint8_t>& rgba, int& w, int& h)
{
    if (w <= 0 || h <= 0 || rgba.size() < size_t(w) * size_t(h) * 4) return;
    auto px = [&](int x, int y) -> const uint8_t* {
        return &rgba[(size_t(y) * size_t(w) + size_t(x)) * 4];
    };
    auto row_is_black = [&](int y) {
        int non_black = 0;
        const int step = std::max(1, w / 48);
        int samples = 0;
        for (int x = 0; x < w; x += step) {
            const uint8_t* c = px(x, y);
            const int mx = std::max({c[0], c[1], c[2]});
            if (mx > 20) ++non_black;
            ++samples;
        }
        return samples > 0 && non_black * 25 <= samples; // >=96% near-black
    };
    auto col_is_black = [&](int x, int y0, int y1) {
        int non_black = 0;
        const int span = std::max(1, y1 - y0);
        const int step = std::max(1, span / 48);
        int samples = 0;
        for (int y = y0; y < y1; y += step) {
            const uint8_t* c = px(x, y);
            const int mx = std::max({c[0], c[1], c[2]});
            if (mx > 20) ++non_black;
            ++samples;
        }
        return samples > 0 && non_black * 25 <= samples;
    };
    int top = 0, bot = h;
    int left = 0, right = w;
    // Only trim black letterbox/pillarbox bars on non-square images (e.g. 16:9 YouTube hqdefault.jpg thumbnails);
    // never trim already-square 1:1 album covers or dark-edged covers get shifted and zoomed off-center!
    if (std::abs(w - h) > std::max(w, h) / 16) {
        while (top < h / 3 && row_is_black(top)) ++top;
        while (bot > (h * 2) / 3 && row_is_black(bot - 1)) --bot;
        if (bot - top < (h * 2) / 5) { top = 0; bot = h; }

        while (left < w / 3 && col_is_black(left, top, bot)) ++left;
        while (right > (w * 2) / 3 && col_is_black(right - 1, top, bot)) --right;
        if (right - left < (w * 2) / 5) { left = 0; right = w; }
    }

    const int cw = right - left;
    const int ch = bot - top;
    const int side = std::min(cw, ch);
    const int sx0 = left + (cw - side) / 2;
    const int sy0 = top + (ch - side) / 2;

    std::vector<uint8_t> sq(size_t(kSize) * kSize * 4);
    for (int dy = 0; dy < kSize; ++dy) {
        const float fy = (float(dy) + 0.5f) * float(side) / float(kSize) - 0.5f;
        const int iy0 = std::clamp(int(std::floor(fy)), 0, side - 1);
        const int iy1 = std::min(iy0 + 1, side - 1);
        const float wy = std::clamp(fy - float(iy0), 0.0f, 1.0f);
        for (int dx = 0; dx < kSize; ++dx) {
            const float fx = (float(dx) + 0.5f) * float(side) / float(kSize) - 0.5f;
            const int ix0 = std::clamp(int(std::floor(fx)), 0, side - 1);
            const int ix1 = std::min(ix0 + 1, side - 1);
            const float wx = std::clamp(fx - float(ix0), 0.0f, 1.0f);
            const uint8_t* p00 = px(sx0 + ix0, sy0 + iy0);
            const uint8_t* p10 = px(sx0 + ix1, sy0 + iy0);
            const uint8_t* p01 = px(sx0 + ix0, sy0 + iy1);
            const uint8_t* p11 = px(sx0 + ix1, sy0 + iy1);
            uint8_t* dst = &sq[(size_t(dy) * kSize + size_t(dx)) * 4];
            for (int c = 0; c < 4; ++c) {
                const float v0 = float(p00[c]) * (1.0f - wx) + float(p10[c]) * wx;
                const float v1 = float(p01[c]) * (1.0f - wx) + float(p11[c]) * wx;
                dst[c] = uint8_t(std::clamp(std::nearbyint(v0 * (1.0f - wy) + v1 * wy), 0.0f, 255.0f));
            }
        }
    }
    rgba = std::move(sq);
    w = kSize;
    h = kSize;
}

bool decode_memory_rgba(const uint8_t* data, size_t len, std::vector<uint8_t>& rgba)
{
    if (!data || !len) return false;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> f;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> conv;
        UINT w = 0, h = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(data), (DWORD)len)) &&
            SUCCEEDED(f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0 &&
            SUCCEEDED(f->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            std::vector<uint8_t> raw(size_t(w) * size_t(h) * 4, 0);
            if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)raw.size(), raw.data()))) {
                int iw = int(w), ih = int(h);
                crop_square_trim_black_rgba(raw, iw, ih);
                rgba = std::move(raw);
                ok = true;
            }
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}

std::atomic<OpenFileFn> g_open_file{nullptr};
std::atomic<EnqueueFn> g_enqueue{nullptr};
std::atomic<void*> g_own_ds_factory{nullptr};
std::atomic<void*> g_own_ds_queue{nullptr};
std::atomic<CreateStatusArrayFn> g_create_status_array{nullptr};
std::atomic<EnqueueStatusFn> g_enqueue_status{nullptr};
std::atomic<SubmitQueueFn> g_submit_queue{nullptr};
std::atomic<void*> g_main_ui_ds_file{nullptr};
std::vector<std::wstring> g_ttdb_ui_paths; // guarded by g_stock_ds_mu
std::atomic<bool> g_stock_extract_attempted{false};
void** g_open_file_slot = nullptr;
void** g_enqueue_slot = nullptr;
std::atomic<void*> g_ui_files[32]{};           // ttdb_ui.ttpf's file objects, as they are opened
std::atomic<int> g_logged{0};
std::atomic<int> g_swapped{0};
std::atomic<bool> g_seen_read{false};

struct DsStockCapJob {
    uint32_t slot = 0;
    uint8_t* buf = nullptr;
    uint32_t size = 0;
    bool active = false;
    ULONGLONG start_ms = 0;
};
constexpr size_t kNumDsStockJobs = 8;
std::mutex g_stock_ds_mu;
void* g_wp_ds_file = nullptr;
std::atomic<void*> g_wp_ds_queue{nullptr};
uint64_t g_wp_ds_opts = 0;
DsStockCapJob g_stock_ds_jobs[kNumDsStockJobs];
uint32_t g_stock_ds_staged_mask = 0;
uint32_t g_stock_ds_inflight_mask = 0;
uint32_t g_stock_ds_failed_mask = 0;
std::vector<uint8_t> g_stock_staged_lin[kMaxWpSlots];

bool untile_wp_to_linear(const uint8_t* tiled, uint8_t fmt_kind, std::vector<uint8_t>& out_lin)
{
    if (!tiled) return false;
    if (fmt_kind == 0) {
        out_lin.resize(kWpBc1Bytes);
        for (int by = 0; by < kWpBy; ++by) {
            for (int bx = 0; bx < kWpBx; ++bx) {
                const size_t lidx = size_t(by) * kWpBx + size_t(bx);
                std::memcpy(&out_lin[lidx * 8], &tiled[tiled_offset_wp_bc1(bx, by)], 8);
            }
        }
        return true;
    }
    out_lin.resize(kWpBc7Bytes);
    for (int by = 0; by < kWpBy; ++by) {
        for (int bx = 0; bx < kWpBx; ++bx) {
            const size_t lidx = size_t(by) * kWpBx + size_t(bx);
            std::memcpy(&out_lin[lidx * 16], &tiled[tiled_offset_wp_bc7(bx, by)], 16);
        }
    }
    return true;
}

uint32_t read_cached_stock_mask(const std::wstring& cdir)
{
    uint32_t m = 0;
    if (cdir.empty()) return 0;
    for (size_t si = 0; si < kMaxWpSlots; ++si) {
        wchar_t fn[32];
        swprintf(fn, 32, L"\\wp_stock_%02zu.rgba", si);
        if (GetFileAttributesW((cdir + fn).c_str()) != INVALID_FILE_ATTRIBUTES) {
            m |= (1u << si);
        }
    }
    return m;
}

std::atomic<uint32_t> g_cached_stock_mask{0};
std::atomic<bool> g_stock_ds_all_done{true};
std::atomic<ULONGLONG> g_last_ds_pump_ms{0};

void reap_ds_stock_jobs_locked()
{
    // Disabled: synthetic DirectStorage queue injection & runtime VirtualFree caused DMA use-after-free crashes during boot.
    g_stock_ds_all_done.store(true, std::memory_order_release);
}

void pump_ds_stock_captures(void* /*queue*/, EnqueueFn /*next*/, const DsRequest* /*cur_req*/)
{
    // Never inject synthetic background reads onto the game's IDStorageQueue or VirtualFree in-flight DMA buffers.
}

bool ends_with_ui_pool(const wchar_t* path)
{
    static constexpr wchar_t kName[] = L"ttdb_ui.ttpf";
    constexpr size_t n = sizeof(kName) / sizeof(kName[0]) - 1;
    const size_t len = std::wcslen(path);
    return len >= n && _wcsicmp(path + len - n, kName) == 0 && (len == n || path[len - n - 1] == L'\\' || path[len - n - 1] == L'/');
}

HRESULT hooked_open_file(void* factory, const wchar_t* path, const GUID* iid, void** out)
{
    const HRESULT hr = g_open_file.load()(factory, path, iid, out);
    if (SUCCEEDED(hr) && path && out && *out && ends_with_ui_pool(path)) {
        for (auto& slot : g_ui_files) {
            void* expected = nullptr;
            if (slot.compare_exchange_strong(expected, *out)) break;
        }
        std::lock_guard<std::mutex> slk(g_stock_ds_mu);
        if (g_ttdb_ui_paths.size() < 8) {
            bool dup = false;
            for (const auto& p : g_ttdb_ui_paths) {
                if (_wcsicmp(p.c_str(), path) == 0) { dup = true; break; }
            }
            if (!dup) g_ttdb_ui_paths.emplace_back(path);
        }
    }
    return hr;
}

void capture_main_ui_ds_file_seh(const void* src)
{
    if (!src || g_main_ui_ds_file.load(std::memory_order_relaxed) != nullptr) return;
    __try {
        void* f = const_cast<void*>(src);
        void** vt = *static_cast<void***>(f);
        if (vt && vt[kObjAddRefSlot]) {
            void* exp = nullptr;
            if (g_main_ui_ds_file.compare_exchange_strong(exp, f, std::memory_order_acq_rel)) {
                reinterpret_cast<ObjAddRefFn>(vt[kObjAddRefSlot])(f);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// 0: not our texture; 1: from a known ttdb_ui.ttpf; 2: matched offset+size+options directly.
int match_ui_tex_request(const DsRequest& r, uint64_t want_off, uint32_t want_packed)
{
    if (r.offset != want_off || r.source_size != want_packed || r.destination_size != kTexBytes) return 0;
    if ((r.options & (kMemorySource | kPageDestination | kBcpack)) != 0 || (r.options & kZlib) == 0) return 0;
    for (auto& slot : g_ui_files) {
        void* f = slot.load();
        if (!f) break;
        if (f == r.source) return 1;
    }
    return 2;
}

bool is_known_ui_file(const void* src)
{
    if (!src) return false;
    for (const auto& slot : g_ui_files) {
        void* f = slot.load();
        if (!f) break;
        if (f == src) return true;
    }
    return false;
}

void maybe_capture_ui_ds_source(void* queue, const DsRequest* request, bool force_known_ui = false)
{
    if (!queue || !request || !request->source) return;
    if ((request->options & (kMemorySource | kPageDestination | kBcpack)) != 0 ||
        (request->options & kZlib) == 0) {
        return;
    }
    if (!force_known_ui && !is_known_ui_file(request->source)) return;
    g_wp_ds_queue.store(queue, std::memory_order_release);
    std::lock_guard<std::mutex> slk(g_stock_ds_mu);
    if (!g_wp_ds_file) {
        g_wp_ds_file = const_cast<void*>(request->source);
        g_wp_ds_opts = (request->options & ~(kPageDestination | kMemorySource));
    }
}

void hooked_enqueue(void* queue, const DsRequest* request)
{
    const EnqueueFn next = g_enqueue.load();
    if (!g_seen_read.exchange(true)) g_log("logo: the game's DirectStorage reads now pass through the plugin");
    if (request && g_ds_diag_until.load(std::memory_order_relaxed) != 0 &&
        (request->options & kMemorySource) == 0 && request->destination_size >= 65536 &&
        request->offset != kLogoOffset && request->offset != kHaitianOffset && request->offset != kVybOffset &&
        GetTickCount64() < g_ds_diag_until.load(std::memory_order_relaxed)) {
        static std::atomic<uint64_t> seen_ds[48]{};
        static std::atomic<int> seen_cnt{0};
        bool dup = false;
        for (auto& s : seen_ds) {
            uint64_t cur = s.load(std::memory_order_relaxed);
            if (cur == request->offset) { dup = true; break; }
            if (cur == 0 && s.compare_exchange_strong(cur, request->offset)) break;
        }
        if (!dup && seen_cnt.fetch_add(1) < 40 && g_log) {
            g_log("wp_ds: off=0x%llX src=%u dst=%u opt=0x%llX",
                  (unsigned long long)request->offset, request->source_size,
                  request->destination_size, (unsigned long long)request->options);
        }
    }
    if (request && request->offset == kLogoOffset) {
        if (const int how = match_ui_tex_request(*request, kLogoOffset, kLogoPacked)) {
            capture_main_ui_ds_file_seh(request->source);
            try_install_d3d12x_srv_hook();
            const int cur_slot = g_logo_ds_slot.load(std::memory_order_acquire) & 1;
            DsRequest mine = *request;
            mine.options = (request->options & ~kZlib) | kMemorySource;
            mine.source = g_logo_ds_buf[cur_slot];
            mine.offset = 0;
            mine.source_size = uint32_t(kTexBytes);
            mine.intermediate_size = 0;
            ensure_logo_shm();
            if (g_logo_shm && request->destination) {
                g_logo_shm->guest_addr = (uint64_t)(uintptr_t)request->destination;
                MemoryBarrier();
                InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_logo_shm->seq));
            }
            if (g_swapped.fetch_add(1) < 4)
                g_log("logo: the game is loading the logo texture; it gets your picture%s (dst=%p)",
                      how == 2 ? " (pool opened earlier)" : "", request->destination);
            next(queue, &mine);
            return;
        }
        if (g_logged.fetch_add(1) < 4)
            g_log("logo: a read at the logo's position that is not the logo (options %llX, %u -> %u bytes); left alone",
                  (unsigned long long)request->options, request->source_size, request->destination_size);
    } else if (request && request->destination_size == kTex128Bytes &&
               (request->options & (kMemorySource | kPageDestination | kBcpack)) == 0 &&
               (request->options & kZlib) != 0 &&
               g_am_icons_ready.load(std::memory_order_acquire)) {
        for (size_t ic = 0; ic < kAmIconCount; ++ic) {
            if (request->offset == kAmIconSpecs[ic].offset &&
                request->source_size == kAmIconSpecs[ic].packed &&
                g_am_icons_tiled[ic].size() == kTex128Bytes) {
                DsRequest mine = *request;
                mine.options = (request->options & ~kZlib) | kMemorySource;
                if (ic == kAmIconSmoothBg) {
                    const int bslot = g_bg_ds_slot.load(std::memory_order_acquire) & 1;
                    mine.source = g_bg_ds_buf[bslot];
                } else if (ic == kAmIconSmoothBgBot) {
                    const int bbslot = g_bg_bot_ds_slot.load(std::memory_order_acquire) & 1;
                    mine.source = g_bg_bot_ds_buf[bbslot];
                } else {
                    mine.source = g_am_icons_tiled[ic].data();
                }
                mine.offset = 0;
                mine.source_size = uint32_t(kTex128Bytes);
                mine.intermediate_size = 0;
                next(queue, &mine);
                return;
            }
        }
    } else if (request && request->offset == kHaitianOffset) {
        if (const int how = match_ui_tex_request(*request, kHaitianOffset, kHaitianPacked)) {
            capture_main_ui_ds_file_seh(request->source);
            DsRequest mine = *request;
            mine.options = (request->options & ~kZlib) | kMemorySource;
            mine.source = kIMediaIconTiledBc7;
            mine.offset = 0;
            mine.source_size = uint32_t(kTexBytes);
            mine.intermediate_size = 0;
            if (g_log) g_log("logo: swapped audio_mix_haitian -> custom iMedia 256x256 icon%s (dst=%p)",
                             how == 2 ? " (pool opened earlier)" : "", request->destination);
            next(queue, &mine);
            return;
        }
        if (g_log && g_logged.fetch_add(1) < 8)
            g_log("logo: haitian read left alone (opt=%llX %u->%u)",
                  (unsigned long long)request->options, request->source_size, request->destination_size);
    } else if (request && request->offset == kVybOffset && g_ihack_icon_tiled.size() == kTexBytes) {
        if (const int how = match_ui_tex_request(*request, kVybOffset, kVybPacked)) {
            capture_main_ui_ds_file_seh(request->source);
            DsRequest mine = *request;
            mine.options = (request->options & ~kZlib) | kMemorySource;
            mine.source = g_ihack_icon_tiled.data();
            mine.offset = 0;
            mine.source_size = uint32_t(kTexBytes);
            mine.intermediate_size = 0;
            if (g_log) g_log("logo: swapped audio_mix_vyb_01 -> custom iHack 256x256 icon%s (dst=%p)",
                             how == 2 ? " (pool opened earlier)" : "", request->destination);
            next(queue, &mine);
            return;
        }
        if (g_log && g_logged.fetch_add(1) < 8)
            g_log("logo: vyb_01 read left alone (opt=%llX %u->%u)",
                  (unsigned long long)request->options, request->source_size, request->destination_size);
    } else if (request && (request->options & kMemorySource) == 0 &&
               (request->options & (kZlib | kBcpack)) != 0 && !(request->options & kPageDestination) &&
               (request->destination_size == 262144u || request->destination_size == 524288u)) {
        for (size_t wi = 0; wi < kMaxWpSlots; ++wi) {
            const auto& spec = kWpSlotSpecs[wi];
            if (request->offset == spec.offset && request->source_size == spec.packed &&
                request->destination_size == spec.decoded) {
                const uint64_t dst_addr = reinterpret_cast<uint64_t>(request->destination);
                if (dst_addr != 0) {
                    for (size_t k = 0; k < kMaxWpSlots; ++k) {
                        if (k != wi) {
                            uint64_t exp_d = dst_addr;
                            g_wp_slot_ds_dst[k].compare_exchange_strong(exp_d, 0ULL, std::memory_order_relaxed);
                        }
                    }
                    g_wp_slot_ds_dst[wi].store(dst_addr, std::memory_order_release);
                }
                if (g_wp_shm && wi < kWpShmMaxSlots) {
                    for (size_t k = 0; k < kWpShmMaxSlots; ++k) {
                        if (k != wi && g_wp_shm->slot_guest_addrs[k] == dst_addr) {
                            g_wp_shm->slot_guest_addrs[k] = 0;
                        }
                    }
                    g_wp_shm->slot_fmt_kinds[wi] = uint8_t(spec.fmt_kind + 1);
                    g_wp_shm->slot_guest_addrs[wi] = dst_addr;
                    MemoryBarrier();
                    if (g_wp_override_on.load(std::memory_order_acquire)) {
                        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_shm->seq));
                    }
                }
                static std::atomic<int> wp_swap_log{0};
                const int ds_slot = g_ds_wp_slot.load(std::memory_order_acquire);
                if (g_wp_override_on.load(std::memory_order_acquire) &&
                    !rbf_phone_in_wp_screen() &&
                    (ds_slot == 0 || ds_slot == 1)) {
                    DsRequest mine = *request;
                    mine.options = (request->options & ~(kZlib | kBcpack)) | kMemorySource;
                    mine.source = (spec.fmt_kind == 0) ? static_cast<const void*>(g_ds_wp_bc1[ds_slot])
                                : (spec.fmt_kind == 2) ? static_cast<const void*>(g_ds_wp_bc3[ds_slot])
                                                       : static_cast<const void*>(g_ds_wp_bc7[ds_slot]);
                    mine.offset = 0;
                    mine.source_size = spec.decoded;
                    mine.intermediate_size = 0;
                    if (g_wp_shm && wi < kWpShmMaxSlots && mine.source) {
                        std::memcpy(g_wp_shm->slot_sigs[wi], mine.source, 32);
                        MemoryBarrier();
                    }
                    if (g_log && wp_swap_log.fetch_add(1) < 32)
                        g_log("logo: swapped native phone wallpaper slot #%zu in DirectStorage (off=0x%llX dst=%p)",
                              wi, (unsigned long long)spec.offset, request->destination);
                    next(queue, &mine);
                } else {
                    if (g_log && wp_swap_log.fetch_add(1) < 32)
                        g_log("logo: tracked native phone wallpaper slot #%zu (off=0x%llX dst=%p)",
                              wi, (unsigned long long)spec.offset, request->destination);
                    next(queue, request);
                }
                return;
            }
        }
    }
    next(queue, request);
}

bool readable_ptr(const void* p, size_t n, bool exec)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    if (exec && !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

bool writable_ptr(void* p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    if (!(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

bool seh_read_srv_words(const uint32_t* res, const uint32_t* desc, uint32_t out_res[14], uint32_t out_desc[16])
{
    __try {
        std::memcpy(out_res, res, 14 * sizeof(uint32_t));
        std::memcpy(out_desc, desc, 16 * sizeof(uint32_t));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct PlacedWpSrvState {
    void* dev = nullptr;
    uint32_t res[14]{};
    uint32_t desc[16]{};
    uint64_t orig_addr = 0;
    uint64_t handle = 0;
    uint8_t* alt_buf[2]{nullptr, nullptr};
    int flip = 0;
    bool valid = false;
};
std::mutex g_placed_wp_mu;
PlacedWpSrvState g_placed_wp_srv[kMaxWpSlots];

uint8_t* alloc_low_placed_bytes(size_t nbytes)
{
    for (uint64_t hint = 0x0000001800000000ULL; hint < 0x000000FE00000000ULL; hint += 0x0000000400000000ULL) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(static_cast<uintptr_t>(hint)),
                               nbytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (p) return static_cast<uint8_t*>(p);
    }
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, nbytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
}

uint64_t seh_call_get_tex_placed_gpu_addr(uint8_t* game, const void* tex_ptr)
{
    if (!game || !tex_ptr) return 0;
    __try {
        using GetPlacedAddrFn = uint64_t(__fastcall*)(const void*);
        return reinterpret_cast<GetPlacedAddrFn>(game + adapter::rva::platform::kGetTexPlacedGpuAddr)(tex_ptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

uint64_t seh_remap_ds_dst_to_placed_gpu_addr(uint8_t* game, uint64_t raw_dst)
{
    if (!game || raw_dst == 0) return 0;
    // Matches 0x04ECC8F0: +0x18 = raw_dst, +0x20 = 0 (m_MemObj == nullptr) -> applies engine streaming-pool remap!
    alignas(16) uint64_t fake_tex[6]{0, 0, 0, raw_dst, 0, 0};
    return seh_call_get_tex_placed_gpu_addr(game, fake_tex);
}

uint64_t seh_get_tex_raw_guest_addr(uintptr_t t)
{
    __try {
        const uint64_t mem_obj = *reinterpret_cast<const uint64_t*>(t + 0x20);
        if (mem_obj >= 0x10000ULL && mem_obj < 0x00007FFFFFFFFFFFULL) {
            const uint64_t vtbl = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(mem_obj));
            if (vtbl >= 0x10000ULL && vtbl < 0x00007FFFFFFFFFFFULL) {
                using GetMemAddrFn = uint64_t(__fastcall*)(uint64_t);
                const auto fn = *reinterpret_cast<const GetMemAddrFn*>(static_cast<uintptr_t>(vtbl + 0x58));
                if (fn) return fn(mem_obj);
            }
        }
        return *reinterpret_cast<const uint64_t*>(t + 0x18);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void hooked_create_placed_srv(void* dev, const uint32_t* res, const uint32_t* desc, uint64_t handle)
{
    const auto orig = g_orig_create_placed_srv.load(std::memory_order_relaxed);
    if (orig) orig(dev, res, desc, handle);
    if (!dev || !res || !desc) return;
    uint32_t lres[14], ldesc[16];
    if (!seh_read_srv_words(res, desc, lres, ldesc)) return;
    const uint64_t addr = uint64_t(ldesc[10]) | (uint64_t(ldesc[11]) << 32);
    if (addr == 0) return;

    uint8_t* const game = adapter::game_base();
    if (g_logo_shm) {
        const uint64_t want_addr = g_logo_shm->guest_addr;
        const uint64_t want_gpu  = (want_addr != 0) ? seh_remap_ds_dst_to_placed_gpu_addr(game, want_addr) : 0;
        if (want_addr != 0 && (addr == want_addr || (want_gpu != 0 && addr == want_gpu))) {
            std::lock_guard<std::mutex> lk(g_placed_logo_mu);
            g_placed_logo_dev = dev;
            std::memcpy(g_placed_logo_res, lres, sizeof(g_placed_logo_res));
            std::memcpy(g_placed_logo_desc, ldesc, sizeof(g_placed_logo_desc));
            g_placed_logo_addr = want_addr;
            g_placed_logo_handle = handle;
            g_have_placed_logo.store(true, std::memory_order_release);
        }
    }
    for (size_t wi = 0; wi < kMaxWpSlots; ++wi) {
        uint64_t dst_wi = g_wp_slot_ds_dst[wi].load(std::memory_order_acquire);
        if (dst_wi == 0 && g_wp_shm && wi < kWpShmMaxSlots) {
            dst_wi = g_wp_shm->slot_guest_addrs[wi];
        }
        if (dst_wi == 0) continue;
        const uint64_t gpu_wi = seh_remap_ds_dst_to_placed_gpu_addr(game, dst_wi);
        if (addr == dst_wi || (gpu_wi != 0 && addr == gpu_wi)) {
            std::lock_guard<std::mutex> wlk(g_placed_wp_mu);
            auto& st = g_placed_wp_srv[wi];
            st.dev = dev;
            std::memcpy(st.res, lres, sizeof(st.res));
            std::memcpy(st.desc, ldesc, sizeof(st.desc));
            st.orig_addr = dst_wi;
            st.handle = handle;
            st.valid = true;
        }
    }
}

bool seh_push_placed_bytes(CreatePlacedSrvFn fn, void* dev, const uint32_t res[14], const uint32_t desc[16],
                           uint64_t handle, void* dst, const uint8_t* src, size_t nbytes)
{
    __try {
        std::memcpy(dst, src, nbytes);
        MemoryBarrier();
        fn(dev, res, desc, handle);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void seh_try_memcpy(void* dst, const void* src, size_t nbytes)
{
    __try {
        std::memcpy(dst, src, nbytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

struct LiveWpTexSlotState {
    uintptr_t cached_texinfo = 0;
    uint8_t* placed_buf[2]{nullptr, nullptr};
    int flip = 0;
    uint64_t last_seen_tex = 0;
};
LiveWpTexSlotState g_live_wp_tex[kMaxWpSlots];
bool seh_find_texinfo_by_key(uint8_t* game, uint64_t want_key, uintptr_t& out_texinfo);

bool seh_push_live_wp_grctex_srv(uint8_t* game, uintptr_t tex_addr, const uint8_t* placed_bc7_4kb,
                                 uint32_t& out_fmt, uint32_t& out_tile, uint64_t& out_srv_slot)
{
    out_fmt = 0;
    out_tile = 0;
    out_srv_slot = 0;
    __try {
        if (tex_addr < 0x10000ULL || tex_addr >= 0x00007FFFFFFFFFFFULL) return false;
        const uintptr_t t = tex_addr;
        // 1-mip 64KB reserved tiled textures (wp[0..24]) have [t + 8] == 0 and [t + 0x18] == 0,
        // while [t + 0x20] holds the reserved ID3D12Resource* and [t + 0x28] -> [+0x18] holds srv_slot.
        if (*reinterpret_cast<const uint64_t*>(t + 0x18) == 0 &&
            *reinterpret_cast<const uint64_t*>(t + 0x20) == 0) {
            return false;
        }
        const uint16_t w = *reinterpret_cast<const uint16_t*>(t + 0x38);
        const uint16_t h = *reinterpret_cast<const uint16_t*>(t + 0x3A);
        if (w != kWpW || h != kWpH) return false;

        const uint64_t view_obj = *reinterpret_cast<const uint64_t*>(t + 0x28);
        if (view_obj < 0x10000ULL) return false;
        const uint64_t srv_slot = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(view_obj + 0x18));
        if (srv_slot < 0x10000ULL) return false;

        const uint32_t orig_fmt = *reinterpret_cast<const uint8_t*>(t + 0x3F);
        const uint8_t tile_mode = *reinterpret_cast<const uint8_t*>(t + 0x40);
        const uint16_t bind = *reinterpret_cast<const uint16_t*>(t + 0x0E);
        const int8_t flags13 = *reinterpret_cast<const int8_t*>(t + 0x45);
        // Upgrade BC1/BC3/BC7 slot to full 8-bpp BC7 (preserving sRGB-ness) in Swizzle::SW_4KB_S (res_words[11] = 0),
        // the exact same format + 4KB standard swizzle proven crisp on radio_mudclub and all 12 wallpaper portrait cards!
        const uint32_t bc7_fmt = (orig_fmt == 0x48u || orig_fmt == 0x4Eu || orig_fmt == 0x63u || orig_fmt == 0x1Du)
                               ? 0x63u  // DXGI_FORMAT_BC7_UNORM_SRGB
                               : 0x62u; // DXGI_FORMAT_BC7_UNORM
        out_fmt = bc7_fmt;
        out_tile = tile_mode;
        out_srv_slot = srv_slot;

        alignas(16) uint32_t srv[10]{};
        srv[0] = bc7_fmt;
        srv[1] = 4u;      // D3D12_SRV_DIMENSION_TEXTURE2D
        srv[2] = 0x1688u; // D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
        srv[4] = 0u;      // MostDetailedMip = 0
        srv[5] = 1u;      // MipLevels = 1
        srv[6] = 0u;

        alignas(16) uint32_t view_words[16]{};
        alignas(16) uint32_t res_words[14]{};
        alignas(8)  uint8_t  desc_copy[16]{};
        std::memcpy(desc_copy, reinterpret_cast<const void*>(t + 0x38), sizeof(desc_copy));
        desc_copy[7] = static_cast<uint8_t>(bc7_fmt);
        desc_copy[8] = 5u;         // tile_mode 5 = SW_4KB_S
        desc_copy[0xC] &= ~0x10u;  // clear reserved-resource flag

        using D3dDescFn = void (__fastcall*)(uint32_t*, const void*, uint64_t, uint64_t);
        using ViewWordsFn = void (__fastcall*)(uint32_t*, const uint32_t*);
        using CreatePlacedFn = void (__fastcall*)(const uint32_t*, const uint32_t*, uint64_t);

        reinterpret_cast<ViewWordsFn>(game + adapter::rva::platform::kDescViewWords)(view_words, srv);
        const uint64_t paddr = reinterpret_cast<uint64_t>(placed_bc7_4kb);
        view_words[10] = static_cast<uint32_t>(paddr);
        view_words[11] = static_cast<uint32_t>(paddr >> 32);
        view_words[15] = (flags13 & 0x40) ? 0xFFFFFFFCu : 3u;

        reinterpret_cast<D3dDescFn>(game + adapter::rva::platform::kTexDescToD3dDesc)(
            res_words, desc_copy, bind, 1ULL);
        res_words[7]  = (res_words[7] & 0xFFFFu) | (1u << 16); // depth_or_array_size = 1, mip_levels = 1
        res_words[8]  = bc7_fmt;
        res_words[11] = 0u;                                    // layout = 0 -> Swizzle::SW_4KB_S (matches tiled_offset_wp_4kb_bc7!)
        res_words[12] &= ~3u;
        res_words[13] = 0u;
        MemoryBarrier();
        reinterpret_cast<CreatePlacedFn>(game + adapter::rva::platform::kDescCreatePlacedSrv)(
            res_words, view_words, srv_slot);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool seh_lookup_live_wp_slot_tex(uint8_t* game, uintptr_t texinfo, uintptr_t& out_tex)
{
    out_tex = 0;
    if (!game || !texinfo) return false;
    __try {
        const uint16_t slot_idx = *reinterpret_cast<const uint16_t*>(texinfo + 6);
        if (slot_idx == 0) return false; // 0 = unallocated in kTexMipSlots (0x000E9C0C)
        const uint64_t slots_base = *reinterpret_cast<const uint64_t*>(game + adapter::rva::platform::kTexMipSlots);
        if (slots_base < 0x10000ULL) return false;
        const uint64_t tex = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(slots_base + 16ULL * slot_idx));
        if (tex < 0x10000ULL || tex >= 0x00007FFFFFFFFFFFULL) return false;
        out_tex = static_cast<uintptr_t>(tex);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_tex = 0;
        return false;
    }
}

void refresh_live_wp_gpu(const uint8_t* tiled_bc7_4kb, bool only_if_new_tex = false)
{
    if (!tiled_bc7_4kb) return;
    uint8_t* const game = adapter::game_base();
    if (!game) return;

    std::lock_guard<std::mutex> wlk(g_placed_wp_mu);
    for (size_t wi = 0; wi < kMaxWpSlots; ++wi) {
        auto& lst = g_live_wp_tex[wi];
        if (!lst.cached_texinfo) {
            seh_find_texinfo_by_key(game, kWpTexKeys[wi], lst.cached_texinfo);
        }

        uintptr_t live_tex = 0;
        seh_lookup_live_wp_slot_tex(game, lst.cached_texinfo, live_tex);

        // Push exclusively into our own dedicated < 1 TiB VirtualAlloc placed buffer (NEVER touch DirectStorage's
        // transient staging destination buffer, which Vodka frees and reuses for slab metadata right after upload!).
        if (live_tex != 0) {
            if (only_if_new_tex && live_tex == lst.last_seen_tex) {
                continue;
            }
            if (!lst.placed_buf[0]) lst.placed_buf[0] = alloc_low_placed_bytes(kWpBc7Bytes);
            if (!lst.placed_buf[1]) lst.placed_buf[1] = alloc_low_placed_bytes(kWpBc7Bytes);
            const int bidx = (lst.flip ^= 1) & 1;
            uint8_t* dst = lst.placed_buf[bidx];
            if (dst) {
                std::memcpy(dst, tiled_bc7_4kb, kWpBc7Bytes);
                MemoryBarrier();
                uint32_t fmt = 0, tile = 0;
                uint64_t srv_slot = 0;
                if (seh_push_live_wp_grctex_srv(game, live_tex, dst, fmt, tile, srv_slot)) {
                    lst.last_seen_tex = live_tex;
                    if (g_log) {
                        g_log("logo: live-updated homescreen wallpaper GPU SRV slot #%zu (tex=%p tile=%u fmt=0x%02X srv=0x%llX paddr=%p)",
                              wi, reinterpret_cast<void*>(live_tex), tile, fmt,
                              (unsigned long long)srv_slot, dst);
                    }
                }
            }
        } else {
            lst.last_seen_tex = 0;
        }
    }
}

void try_install_d3d12x_srv_hook()
{
    // No-op: all live UI textures (album art, smooth background, list/card thumbnails, and all 25 phone wallpapers)
    // update directly via kTexMipSlots + < 1 TiB placed buffers without hooking vtbl[70] or writing staging memory.
}

bool seh_push_placed_logo(CreatePlacedSrvFn fn, void* dev, const uint32_t res[14], const uint32_t desc[16],
                          uint64_t handle, void* dst, const uint8_t* tiled_src)
{
    __try {
        std::memcpy(dst, tiled_src, kTexBytes);
        MemoryBarrier();
        fn(dev, res, desc, handle);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint8_t* alloc_low_placed_64k()
{
    // Allocate a 64 KiB placed-texture buffer below 1 TiB (1ULL << 40) so Vodka's 40-bit inline placed_words
    // representation works directly without even needing a fallback table slot.
    for (uint64_t hint = 0x0000001800000000ULL; hint < 0x000000FE00000000ULL; hint += 0x0000000400000000ULL) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(static_cast<uintptr_t>(hint)),
                               kTexBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (p) return static_cast<uint8_t*>(p);
    }
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, kTexBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
}

struct LiveMipTexState {
    uint64_t key = 0;
    uintptr_t cached_texinfo = 0;
    uint8_t* placed_buf[2]{nullptr, nullptr};
    int buf_flip = 0;
    uint64_t last_seen_tex = 0;
    uint32_t push_seq = 0;
    ULONGLONG next_lookup_ms = 0;
};
std::mutex g_live_mip_mu;
LiveMipTexState g_live_logo_mip{kTexKeyRadioMudclub};
LiveMipTexState g_live_bg_mip{kTexKeyVehicleUnderglow};
LiveMipTexState g_live_bg_bot_mip{kTexKeyVehicleSearchlightOff};
LiveMipTexState g_live_list_mip[6]{
    {kListThumbTexKeys[0]},
    {kListThumbTexKeys[1]},
    {kListThumbTexKeys[2]},
    {kListThumbTexKeys[3]},
    {kListThumbTexKeys[4]},
    {kListThumbTexKeys[5]},
};
LiveMipTexState g_live_wp_card_mip[4]{
    {kWpCardTexKeys[0]},
    {kWpCardTexKeys[1]},
    {kWpCardTexKeys[2]},
    {kWpCardTexKeys[3]},
};
std::atomic<bool> g_in_settings_ui{false};
std::string g_wp_card_key[6];
std::vector<uint8_t> g_wp_card_tiled[6];
std::vector<uint8_t> g_wp_card_bot_tiled[6];
bool g_wp_card_live[6]{};
bool g_wp_card_bot_live[6]{};
struct CachedWpBc7Tiles {
    uint32_t seq = 0;
    std::vector<uint8_t> top128;
    std::vector<uint8_t> bot128;
};
std::mutex g_wp_bc7_cache_mu;
std::unordered_map<std::string, CachedWpBc7Tiles> g_wp_bc7_cache;

inline LiveMipTexState& wp_card_top_mip(int slot) {
    if (slot < 4) return g_live_wp_card_mip[slot];
    if (slot == 4) return g_live_list_mip[4]; // vehicle_tow
    return g_live_bg_mip;                     // vehicle_underglow (while Settings is open)
}
inline LiveMipTexState& wp_card_bot_mip(int slot) {
    if (slot < 4) return g_live_list_mip[slot]; // minigun / rocket / lmg / hook
    if (slot == 4) return g_live_list_mip[5];   // vehicle_trailer
    return g_live_bg_bot_mip;                   // vehicle_searchlight_off (while Settings is open)
}
uint64_t g_list_row_hash[6]{};
std::vector<uint8_t> g_list_row_tiled[6];
bool g_list_row_live[6]{};

struct PendingListThumb {
    uint64_t want_hash = 0;
    int side_px = 0;
    std::vector<uint8_t> rgba;
    bool dirty = false;
};
std::mutex g_list_thumb_q_mu;
std::condition_variable g_list_thumb_cv;
PendingListThumb g_list_row_pending[6];
std::atomic<uint64_t> g_list_row_ready_hash[6]{};
std::atomic<bool> g_list_row_ready_live[6]{};
std::thread g_list_thumb_thread;
std::atomic<bool> g_list_thumb_quit{false};
std::atomic<bool> g_list_thumb_started{false};

bool seh_find_texinfo_by_key(uint8_t* game, uint64_t want_key, uintptr_t& out_texinfo)
{
    __try {
        const uint32_t raw_cnt = *reinterpret_cast<const uint32_t*>(game + adapter::rva::platform::kTexMipFileCount);
        const uint32_t n_files = (raw_cnt > 0 && raw_cnt <= 256u) ? raw_cnt : 256u;
        auto* files = reinterpret_cast<const uint64_t*>(game + adapter::rva::platform::kTexMipFiles);
        for (uint32_t fi = 0; fi < n_files; ++fi) {
            const uint64_t f = files[fi];
            if (f < 0x10000ULL || f >= 0x00007FFFFFFFFFFFULL) continue;
            const uint64_t texinfos = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f));
            const uint64_t hashes   = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f + 0x10));
            const uint32_t n_tex    = *reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(f + 0x20));
            if (texinfos < 0x10000ULL || hashes < 0x10000ULL || n_tex == 0 || n_tex > 65536u) continue;
            const auto* harr = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(hashes));
            for (uint32_t idx = 0; idx < n_tex; ++idx) {
                if (harr[idx] == want_key) {
                    out_texinfo = static_cast<uintptr_t>(texinfos + uint64_t(idx) * 8ULL);
                    return true;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

bool seh_push_live_mip_srv(uint8_t* game, uintptr_t texinfo, const uint8_t* placed_addr, uint64_t& out_tex)
{
    out_tex = 0;
    __try {
        const uint64_t slots_base = *reinterpret_cast<const uint64_t*>(game + adapter::rva::platform::kTexMipSlots);
        if (slots_base < 0x10000ULL) return false;
        const uint16_t slot_idx = *reinterpret_cast<const uint16_t*>(texinfo + 6);
        const uintptr_t slot_ent = static_cast<uintptr_t>(slots_base + 16ULL * slot_idx);
        const uint64_t tex = *reinterpret_cast<const uint64_t*>(slot_ent);
        out_tex = tex;
        if (tex < 0x10000ULL) return false;
        const uintptr_t t = static_cast<uintptr_t>(tex);
        // Wait until initial levels are resident (+8 pitch != 0 and +0x18 memory/handle != 0)
        if (*reinterpret_cast<const uint32_t*>(t + 8) == 0 ||
            *reinterpret_cast<const uint64_t*>(t + 0x18) == 0) {
            return false;
        }
        const uint64_t view_obj = *reinterpret_cast<const uint64_t*>(t + 0x28);
        if (view_obj < 0x10000ULL) return false;
        const uint64_t srv_slot = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(view_obj + 0x18));
        if (srv_slot < 0x10000ULL) return false;

        const uint32_t fmt = *reinterpret_cast<const uint8_t*>(t + 0x3F);
        const uint16_t bind = *reinterpret_cast<const uint16_t*>(t + 0x0E);
        const int8_t flags13 = *reinterpret_cast<const int8_t*>(t + 0x45);

        alignas(16) uint32_t srv[10]{};
        srv[0] = fmt;
        srv[1] = 4u;      // D3D12_SRV_DIMENSION_TEXTURE2D
        srv[2] = 0x1688u; // D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING (mode == 2)
        srv[4] = 0u;      // MostDetailedMip = 0
        srv[5] = 1u;      // MipLevels = 1 (our placed BC7 buffer holds a single top-level mip at offset 0)
        srv[6] = (fmt == 0x16u) ? 1u : 0u;

        alignas(16) uint32_t view_words[16]{};
        alignas(16) uint32_t res_words[14]{};

        using D3dDescFn = void (__fastcall*)(uint32_t*, const void*, uint64_t, uint64_t);
        using ViewWordsFn = void (__fastcall*)(uint32_t*, const uint32_t*);
        using CreatePlacedFn = void (__fastcall*)(const uint32_t*, const uint32_t*, uint64_t);

        reinterpret_cast<ViewWordsFn>(game + adapter::rva::platform::kDescViewWords)(view_words, srv);
        const uint64_t paddr = reinterpret_cast<uint64_t>(placed_addr);
        view_words[10] = static_cast<uint32_t>(paddr);
        view_words[11] = static_cast<uint32_t>(paddr >> 32);
        view_words[15] = (flags13 & 0x40) ? 0xFFFFFFFCu : 3u;

        reinterpret_cast<D3dDescFn>(game + adapter::rva::platform::kTexDescToD3dDesc)(
            res_words, reinterpret_cast<const void*>(t + 0x38), bind, 1ULL);
        // CRITICAL: tiled_offset and tiled_offset_128 encode 1-mip 4KB-standard-swizzled BC7 (Swizzle::SW_4KB_S).
        // Stock multi-mip grcTexture descriptors report mip_levels > 1 (putting a mip tail at offset 0!) and
        // SW_64KB_S (0x100|9), which caused GPU detiling to transpose macro-tile rows into horizontal bars.
        res_words[7]  = (res_words[7] & 0xFFFFu) | (1u << 16); // depth_or_array_size = 1, mip_levels = 1
        res_words[11] = 0u;                                    // layout = 0 -> Swizzle::SW_4KB_S
        res_words[12] &= ~3u;                                  // clear RT/Depth flags
        res_words[13] = 0u;
        MemoryBarrier();
        reinterpret_cast<CreatePlacedFn>(game + adapter::rva::platform::kDescCreatePlacedSrv)(
            res_words, view_words, srv_slot);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool push_live_mip_texture_locked(LiveMipTexState& st, const uint8_t* tiled_data, size_t byte_len, bool only_if_new_tex = false)
{
    uint8_t* const game = adapter::game_base();
    if (!game || !tiled_data || byte_len == 0 || byte_len > kTexBytes) return false;
    if (!st.cached_texinfo) {
        const ULONGLONG now_ms = GetTickCount64();
        if (now_ms < st.next_lookup_ms) return false;
        if (!seh_find_texinfo_by_key(game, st.key, st.cached_texinfo)) {
            st.next_lookup_ms = now_ms + 500ULL;
            return false;
        }
    }
    if (!st.placed_buf[0]) st.placed_buf[0] = alloc_low_placed_64k();
    if (!st.placed_buf[1]) st.placed_buf[1] = alloc_low_placed_64k();
    if (!st.placed_buf[0] || !st.placed_buf[1]) return false;

    if (only_if_new_tex) {
        uint64_t cur_tex = 0;
        __try {
            const uint64_t slots_base = *reinterpret_cast<const uint64_t*>(game + adapter::rva::platform::kTexMipSlots);
            const uint16_t slot_idx = *reinterpret_cast<const uint16_t*>(st.cached_texinfo + 6);
            if (slots_base >= 0x10000ULL) {
                cur_tex = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(slots_base + 16ULL * slot_idx));
                if (cur_tex >= 0x10000ULL && *reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(cur_tex + 8)) == 0) {
                    cur_tex = 0;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { cur_tex = 0; }
        if (cur_tex == 0 || cur_tex == st.last_seen_tex) return false;
    }

    const int bidx = (st.buf_flip ^= 1) & 1;
    std::memcpy(st.placed_buf[bidx], tiled_data, byte_len);
    MemoryBarrier();
    uint64_t live_tex = 0;
    const bool ok = seh_push_live_mip_srv(game, st.cached_texinfo, st.placed_buf[bidx], live_tex);
    if (ok) {
        st.last_seen_tex = live_tex;
        ++st.push_seq;
    } else if (live_tex == 0) {
        st.last_seen_tex = 0;
    }
    return ok;
}

void refresh_live_bg_pair_gpu(const std::vector<uint8_t>& top_tiled_bc7_128,
                              const std::vector<uint8_t>& bot_tiled_bc7_128)
{
    if (top_tiled_bc7_128.size() == kTex128Bytes) {
        const int next_slot = (g_bg_ds_slot.load(std::memory_order_relaxed) == 0) ? 1 : 0;
        std::memcpy(g_bg_ds_buf[next_slot], top_tiled_bc7_128.data(), kTex128Bytes);
        g_bg_ds_slot.store(next_slot, std::memory_order_release);
        if (g_am_icons_tiled[kAmIconSmoothBg].size() == kTex128Bytes) {
            std::memcpy(g_am_icons_tiled[kAmIconSmoothBg].data(), top_tiled_bc7_128.data(), kTex128Bytes);
        }
    }
    if (bot_tiled_bc7_128.size() == kTex128Bytes) {
        const int next_bslot = (g_bg_bot_ds_slot.load(std::memory_order_relaxed) == 0) ? 1 : 0;
        std::memcpy(g_bg_bot_ds_buf[next_bslot], bot_tiled_bc7_128.data(), kTex128Bytes);
        g_bg_bot_ds_slot.store(next_bslot, std::memory_order_release);
        if (g_am_icons_tiled[kAmIconSmoothBgBot].size() == kTex128Bytes) {
            std::memcpy(g_am_icons_tiled[kAmIconSmoothBgBot].data(), bot_tiled_bc7_128.data(), kTex128Bytes);
        }
    }
    if (g_in_settings_ui.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_live_mip_mu);
    if (top_tiled_bc7_128.size() == kTex128Bytes) {
        push_live_mip_texture_locked(g_live_bg_mip, top_tiled_bc7_128.data(), kTex128Bytes, false);
    }
    if (bot_tiled_bc7_128.size() == kTex128Bytes) {
        push_live_mip_texture_locked(g_live_bg_bot_mip, bot_tiled_bc7_128.data(), kTex128Bytes, false);
    }
}

void refresh_live_logo_gpu(const std::vector<uint8_t>& tiled_bc7)
{
    if (tiled_bc7.size() != kTexBytes) return;
    const int next_slot = (g_logo_ds_slot.load(std::memory_order_relaxed) == 0) ? 1 : 0;
    std::memcpy(g_logo_ds_buf[next_slot], tiled_bc7.data(), kTexBytes);
    g_logo_ds_slot.store(next_slot, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(g_live_mip_mu);
        if (push_live_mip_texture_locked(g_live_logo_mip, tiled_bc7.data(), kTexBytes, false)) {
            return;
        }
    }

    try_install_d3d12x_srv_hook();
    if (!g_have_placed_logo.load(std::memory_order_acquire)) return;
    const auto orig = g_orig_create_placed_srv.load(std::memory_order_acquire);
    if (!orig) return;

    void* dev = nullptr;
    uint32_t lres[14], ldesc[16];
    uint64_t addr = 0, hdl = 0;
    {
        std::lock_guard<std::mutex> lk(g_placed_logo_mu);
        dev = g_placed_logo_dev;
        std::memcpy(lres, g_placed_logo_res, sizeof(lres));
        std::memcpy(ldesc, g_placed_logo_desc, sizeof(ldesc));
        addr = g_placed_logo_addr;
        hdl = g_placed_logo_handle;
    }
    if (!dev || addr == 0) return;
    void* dst = reinterpret_cast<void*>(static_cast<uintptr_t>(addr));
    if (!writable_ptr(dst, kTexBytes)) return;
    seh_push_placed_logo(orig, dev, lres, ldesc, hdl, dst, tiled_bc7.data());
}
HRESULT seh_get_factory(GetFactoryFn fn, void** out)
{
    __try {
        return fn(&kFactoryIid, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

HRESULT seh_create_queue(CreateQueueFn fn, void* factory, const DsQueueDesc* desc, void** out)
{
    __try {
        return fn(factory, desc, nullptr, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

bool patch_slot(void** slot, void* fn, void** old)
{
    return adapter::hooks::swap_iat_ptr(slot, fn, old);
}

// Finds the runner's DirectStorage methods and puts the hooks in. Empty on success, else why not.
std::string install_hooks()
{
    uint8_t* const game = adapter::game_base();
    if (!game) return "the game was not found in memory";
    auto** const iat = reinterpret_cast<void**>(game + kGetFactoryIatRva);
    if (!readable_ptr(iat, sizeof(void*), false)) return "the game's DirectStorage import is not readable (another game version?)";
    auto* const get_factory = reinterpret_cast<GetFactoryFn>(*iat);
    if (!readable_ptr(reinterpret_cast<void*>(get_factory), 1, true)) return "DirectStorage is not set up yet";

    void* factory = nullptr;
    if (FAILED(seh_get_factory(get_factory, &factory)) || !readable_ptr(factory, sizeof(void*), false))
        return "DirectStorage did not hand out its factory";
    auto** const factory_methods = *static_cast<void***>(factory);
    if (!readable_ptr(factory_methods, sizeof(void*) * (kCreateQueueSlot + 1), false)) return "DirectStorage's factory looks different";

    // A queue of our own shows the method table every queue shares. It stays open and empty.
    const DsQueueDesc desc{0, 128, 0, "custom-radio logo", 1};
    void* queue = nullptr;
    auto* const create_queue = reinterpret_cast<CreateQueueFn>(factory_methods[kCreateQueueSlot]);
    if (!readable_ptr(reinterpret_cast<void*>(create_queue), 1, true) ||
        FAILED(seh_create_queue(create_queue, factory, &desc, &queue)) || !readable_ptr(queue, sizeof(void*), false))
        return "DirectStorage did not make a queue";
    auto** const queue_methods = *static_cast<void***>(queue);
    if (!readable_ptr(queue_methods, sizeof(void*) * (kEnqueueSlot + 1), false) ||
        !readable_ptr(queue_methods[kEnqueueSlot], 1, true) || !readable_ptr(factory_methods[kOpenFileSlot], 1, true))
        return "DirectStorage's queue looks different";

    g_enqueue = reinterpret_cast<EnqueueFn>(queue_methods[kEnqueueSlot]);
    g_open_file = reinterpret_cast<OpenFileFn>(factory_methods[kOpenFileSlot]);
    g_own_ds_factory.store(factory, std::memory_order_release);
    g_own_ds_queue.store(queue, std::memory_order_release);
    if (readable_ptr(factory_methods[kCreateStatusArraySlot], 1, true) &&
        readable_ptr(queue_methods, sizeof(void*) * (kSubmitSlot + 1), false) &&
        readable_ptr(queue_methods[kEnqueueStatusSlot], 1, true) &&
        readable_ptr(queue_methods[kSubmitSlot], 1, true)) {
        g_create_status_array.store(reinterpret_cast<CreateStatusArrayFn>(factory_methods[kCreateStatusArraySlot]), std::memory_order_release);
        g_enqueue_status.store(reinterpret_cast<EnqueueStatusFn>(queue_methods[kEnqueueStatusSlot]), std::memory_order_release);
        g_submit_queue.store(reinterpret_cast<SubmitQueueFn>(queue_methods[kSubmitSlot]), std::memory_order_release);
    }
    void* old = nullptr;
    if (!patch_slot(&factory_methods[kOpenFileSlot], reinterpret_cast<void*>(&hooked_open_file), &old))
        return "cannot change DirectStorage's file method";
    g_open_file_slot = &factory_methods[kOpenFileSlot];
    if (!patch_slot(&queue_methods[kEnqueueSlot], reinterpret_cast<void*>(&hooked_enqueue), &old)) {
        patch_slot(g_open_file_slot, reinterpret_cast<void*>(g_open_file.load()), &old);
        g_open_file_slot = nullptr;
        return "cannot change DirectStorage's queue method";
    }
    g_enqueue_slot = &queue_methods[kEnqueueSlot];
    try_install_d3d12x_srv_hook();
    return {};
}

void remove_hooks()
{
    void* old = nullptr;
    if (g_create_placed_srv_slot) {
        patch_slot(g_create_placed_srv_slot, reinterpret_cast<void*>(g_orig_create_placed_srv.load()), &old);
        g_create_placed_srv_slot = nullptr;
    }
    if (g_enqueue_slot) patch_slot(g_enqueue_slot, reinterpret_cast<void*>(g_enqueue.load()), &old);
    if (g_open_file_slot) patch_slot(g_open_file_slot, reinterpret_cast<void*>(g_open_file.load()), &old);
    g_enqueue_slot = g_open_file_slot = nullptr;
}

void sleep_for(double seconds)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
    while (!g_stop.load() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

std::wstring get_mod_dir()
{
    wchar_t mod_dir[MAX_PATH]{};
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&get_mod_dir), &hm))
        return {};
    GetModuleFileNameW(hm, mod_dir, MAX_PATH);
    if (wchar_t* slash = std::wcsrchr(mod_dir, L'\\')) *slash = L'\0';
    return mod_dir;
}

bool is_default_wallpaper(const std::wstring& fn)
{
    static constexpr const wchar_t* kDefaults[] = {
        L"bluewaves.png", L"bubble.jpg", L"bubble2.webp", L"cyanwaves.jpg", L"greenwaves.jpg",
        L"lines.jpg", L"maroon.webp", L"midnightwaves.jpg", L"red.jpg", L"silverstone.png",
    };
    for (const wchar_t* d : kDefaults) {
        if (_wcsicmp(fn.c_str(), d) == 0) return true;
    }
    return false;
}

std::string wide_to_utf8(const std::wstring& ws)
{
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring read_vodka_launcher_data_dir(const std::wstring& roam_app)
{
    if (roam_app.empty()) return {};
    const std::wstring cfg_path = roam_app + L"\\app.skuza.vodka\\launcher-config.json";
    HANDLE f = CreateFileW(cfg_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    char buf[8192]{};
    DWORD rd = 0;
    const BOOL ok = ReadFile(f, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(f);
    if (!ok || rd == 0) return {};
    const std::string txt(buf, rd);
    const size_t kpos = txt.find("\"dataDir\"");
    if (kpos == std::string::npos) return {};
    size_t colon = txt.find(':', kpos + 9);
    if (colon == std::string::npos) return {};
    size_t q0 = txt.find('"', colon + 1);
    if (q0 == std::string::npos) return {};
    std::string unescaped;
    for (size_t i = q0 + 1; i < txt.size(); ++i) {
        const char c = txt[i];
        if (c == '\\' && i + 1 < txt.size()) {
            const char nx = txt[++i];
            if (nx == '\\' || nx == '"' || nx == '/') unescaped.push_back(nx);
            else { unescaped.push_back('\\'); unescaped.push_back(nx); }
        } else if (c == '"') {
            break;
        } else {
            unescaped.push_back(c);
        }
    }
    if (unescaped.empty()) return {};
    const int wn = MultiByteToWideChar(CP_UTF8, 0, unescaped.c_str(), -1, nullptr, 0);
    if (wn <= 1) return {};
    std::wstring wout(size_t(wn - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, unescaped.c_str(), -1, wout.data(), wn);
    return wout;
}

std::vector<std::wstring> find_gallery_storage_dirs(const std::wstring& mod_dir)
{
    std::vector<std::wstring> raw_roots;
    wchar_t env_buf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LARP_DATA_DIR", env_buf, MAX_PATH) > 0) {
        raw_roots.emplace_back(env_buf);
    }
    std::wstring roam_app;
    if (GetEnvironmentVariableW(L"APPDATA", env_buf, MAX_PATH) > 0) {
        roam_app.assign(env_buf);
        // Vodka 0.9.1+ "Saves -> Use this folder" can point paths.dataDir to an external folder in-place without copying.
        std::wstring cfg_data = read_vodka_launcher_data_dir(roam_app);
        if (!cfg_data.empty()) {
            raw_roots.push_back(std::move(cfg_data));
        }
    }
    if (!mod_dir.empty()) {
        raw_roots.push_back(mod_dir + L"\\..\\data");
    }
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", env_buf, MAX_PATH) > 0) {
        std::wstring local_app(env_buf);
        raw_roots.push_back(local_app + L"\\larp\\data");
        raw_roots.push_back(local_app + L"\\vodka\\data");
    }
    if (!roam_app.empty()) {
        raw_roots.push_back(roam_app + L"\\app.skuza.vodka\\data");
    }
    std::vector<std::wstring> data_roots;
    for (const auto& r : raw_roots) {
        wchar_t canon[MAX_PATH]{};
        DWORD len = GetFullPathNameW(r.c_str(), MAX_PATH, canon, nullptr);
        std::wstring clean = (len > 0 && len < MAX_PATH) ? std::wstring(canon) : r;
        while (!clean.empty() && (clean.back() == L'\\' || clean.back() == L'/')) {
            clean.pop_back();
        }
        bool seen = false;
        for (const auto& ex : data_roots) {
            if (_wcsicmp(ex.c_str(), clean.c_str()) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen && !clean.empty()) {
            data_roots.push_back(std::move(clean));
        }
    }
    // Also accept a dataDir pointed directly at a <TitleID> folder (containing \storage directly)
    // and prioritize active Title-ID folders (7952987A\storage on Vodka 0.9.0/0.9.1+) ahead of legacy 00000000\storage!
    std::vector<std::wstring> active_out;
    std::vector<std::wstring> legacy_zero_out;
    auto push_unique_dir = [&](std::vector<std::wstring>& vec, const std::wstring& st) {
        for (const auto& ex : active_out) {
            if (_wcsicmp(ex.c_str(), st.c_str()) == 0) return;
        }
        for (const auto& ex : legacy_zero_out) {
            if (_wcsicmp(ex.c_str(), st.c_str()) == 0) return;
        }
        vec.push_back(st);
    };
    for (const auto& root : data_roots) {
        const std::wstring direct_st = root + L"\\storage";
        const DWORD direct_attr = GetFileAttributesW(direct_st.c_str());
        if (direct_attr != INVALID_FILE_ATTRIBUTES && (direct_attr & FILE_ATTRIBUTE_DIRECTORY)) {
            push_unique_dir(active_out, direct_st);
        }
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (fd.cFileName[0] == L'.') continue;
            std::wstring st = root + L"\\" + fd.cFileName + L"\\storage";
            DWORD attr = GetFileAttributesW(st.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                const bool is_zero_id = (_wcsicmp(fd.cFileName, L"00000000") == 0);
                push_unique_dir(is_zero_id ? legacy_zero_out : active_out, st);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    active_out.insert(active_out.end(), legacy_zero_out.begin(), legacy_zero_out.end());
    return active_out;
}

bool extract_ga_jpeg(const std::wstring& path, std::vector<uint8_t>& jpeg_out, uint64_t& creat_out, std::string& label_out)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0x200 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(f);
        return false;
    }
    std::vector<uint8_t> raw(size_t(sz.QuadPart));
    DWORD rd = 0;
    const BOOL ok = ReadFile(f, raw.data(), DWORD(raw.size()), &rd, nullptr);
    CloseHandle(f);
    if (!ok || rd < 0x200) return false;
    size_t j0 = std::string::npos;
    for (size_t i = 0x100; i + 3 < rd && i < 0x500; ++i) {
        if (raw[i] == 0xFF && raw[i + 1] == 0xD8 && raw[i + 2] == 0xFF) { j0 = i; break; }
    }
    if (j0 == std::string::npos) return false;
    size_t j1 = rd;
    for (size_t i = j0 + 2; i + 1 < rd; ++i) {
        if (raw[i] == 0xFF && raw[i + 1] == 0xD9) { j1 = i + 2; break; }
    }
    if (j1 <= j0 + 16) return false;
    jpeg_out.assign(raw.begin() + j0, raw.begin() + j1);

    creat_out = 0;
    label_out.clear();
    std::string tail(reinterpret_cast<const char*>(raw.data() + j1), rd - j1);
    auto find_u64 = [&](const char* key) -> uint64_t {
        size_t p = tail.find(key);
        if (p == std::string::npos) return 0;
        p += std::strlen(key);
        while (p < tail.size() && (tail[p] == ' ' || tail[p] == ':')) ++p;
        return strtoull(tail.c_str() + p, nullptr, 10);
    };
    creat_out = find_u64("\"creat\"");
    if (creat_out == 0) {
        FILETIME ft{};
        HANDLE hf2 = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hf2 != INVALID_HANDLE_VALUE) {
            GetFileTime(hf2, nullptr, nullptr, &ft);
            CloseHandle(hf2);
            creat_out = (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        }
    }
    size_t hp = tail.find("\"hour\"");
    size_t mp = tail.find("\"minute\"");
    if (hp != std::string::npos && mp != std::string::npos) {
        uint64_t hr = find_u64("\"hour\"");
        uint64_t mn = find_u64("\"minute\"");
        char buf[48];
        std::snprintf(buf, sizeof(buf), "Gallery %02llu:%02llu",
                      (unsigned long long)(hr % 24), (unsigned long long)(mn % 60));
        label_out = buf;
    }
    return true;
}

std::vector<GalleryPhoto> scan_gallery_photos(const std::wstring& mod_dir)
{
    struct CandidatePhoto {
        GalleryPhoto gp;
        size_t jpeg_size = 0;
        uint64_t jpeg_hash = 0;
        std::string uid_suffix;
    };
    auto fnv1a_bytes = [](const uint8_t* p, size_t n) -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return h;
    };
    std::vector<CandidatePhoto> raw;
    for (const auto& dir : find_gallery_storage_dirs(mod_dir)) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\GA4*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            // Guard against NTFS 8.3 short names matching GA8* thumbnails under "GA4*".
            if (_wcsnicmp(fd.cFileName, L"GA4", 3) != 0) continue;
            std::wstring full = dir + L"\\" + fd.cFileName;
            std::vector<uint8_t> jpeg;
            uint64_t creat = 0;
            std::string lbl;
            if (!extract_ga_jpeg(full, jpeg, creat, lbl)) continue;
        const uint8_t* hash_ptr = jpeg.data();
        size_t hash_len = jpeg.size();
        for (size_t i = 2; i + 4 < jpeg.size(); ++i) {
            if (jpeg[i] == 0xFF && jpeg[i + 1] == 0xDA) {
                hash_ptr = jpeg.data() + i;
                hash_len = jpeg.size() - i;
                break;
            }
        }
        CandidatePhoto cp;
        cp.gp.path = std::move(full);
        cp.gp.basename = wide_to_utf8(fd.cFileName);
        cp.gp.creat = creat;
        cp.gp.label = lbl.empty() ? ("Gallery " + cp.gp.basename) : lbl;
        cp.jpeg_size = hash_len;
        cp.jpeg_hash = fnv1a_bytes(hash_ptr, hash_len);
            const size_t us = cp.gp.basename.find('_');
            if (us != std::string::npos) {
                cp.uid_suffix = cp.gp.basename.substr(us + 1);
            }
            raw.push_back(std::move(cp));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(raw.begin(), raw.end(), [](const CandidatePhoto& a, const CandidatePhoto& b) {
        if (a.gp.creat != b.gp.creat) return a.gp.creat > b.gp.creat;
        return a.gp.basename > b.gp.basename;
    });
    std::vector<GalleryPhoto> photos;
    std::vector<CandidatePhoto> accepted;
    photos.reserve(raw.size());
    for (auto& cp : raw) {
        bool dup = false;
        for (const auto& ex : accepted) {
            if (!cp.uid_suffix.empty() && cp.uid_suffix == ex.uid_suffix) {
                dup = true;
                break;
            }
            if (cp.jpeg_size == ex.jpeg_size && cp.jpeg_hash == ex.jpeg_hash) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        photos.push_back(cp.gp);
        accepted.push_back(std::move(cp));
    }
    return photos;
}

std::wstring gallery_ini_path(const std::wstring& mod_dir)
{
    return mod_dir + L"\\iMedia\\gallery_wallpaper.ini";
}

std::string read_saved_gallery_name(const std::wstring& mod_dir)
{
    HANDLE f = CreateFileW(gallery_ini_path(mod_dir).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    char buf[512]{};
    DWORD rd = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(f);
    std::string s(buf, rd);
    size_t p = s.find("gallery_file=");
    if (p == std::string::npos) return {};
    p += 13;
    size_t e = s.find_first_of("\r\n", p);
    return s.substr(p, e == std::string::npos ? std::string::npos : e - p);
}

void write_saved_gallery_name(const std::wstring& mod_dir, const std::string& name)
{
    std::string body = "gallery_file=" + name + "\r\n";
    HANDLE f = CreateFileW(gallery_ini_path(mod_dir).c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, body.data(), DWORD(body.size()), &wr, nullptr);
        CloseHandle(f);
    }
}

void publish_wp_override(const std::vector<uint8_t>& rgba)
{
    encode_wp_all(rgba, &g_override_tiled_bc1, &g_override_tiled_bc7, nullptr, nullptr,
                  &g_override_tiled_bc3, &g_override_tiled_bc7_4kb);
    const int next_slot = (g_ds_wp_slot.load(std::memory_order_relaxed) == 0) ? 1 : 0;
    if (g_override_tiled_bc1.size() == kWpBc1Bytes)
        std::memcpy(g_ds_wp_bc1[next_slot], g_override_tiled_bc1.data(), kWpBc1Bytes);
    if (g_override_tiled_bc7.size() == kWpBc7Bytes)
        std::memcpy(g_ds_wp_bc7[next_slot], g_override_tiled_bc7.data(), kWpBc7Bytes);
    if (g_override_tiled_bc3.size() == kWpBc7Bytes)
        std::memcpy(g_ds_wp_bc3[next_slot], g_override_tiled_bc3.data(), kWpBc7Bytes);
    if (g_override_tiled_bc7_4kb.size() == kWpBc7Bytes)
        std::memcpy(g_ds_wp_bc7_4kb[next_slot], g_override_tiled_bc7_4kb.data(), kWpBc7Bytes);
    g_ds_wp_slot.store(next_slot, std::memory_order_release);
    ensure_wp_shm();
    if (g_wp_shm) {
        g_wp_shm->override_on = 1;
        MemoryBarrier();
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_shm->seq));
    }
    g_wp_override_on.store(true, std::memory_order_release);
    refresh_live_wp_gpu(g_ds_wp_bc7_4kb[next_slot], false);
}

bool pick_random_app_wallpaper_locked(std::string& out_name)
{
    if (g_app_wp_paths.empty()) return false;
    static std::mt19937 rng{uint32_t(GetTickCount64() ^ GetCurrentProcessId())};
    std::uniform_int_distribution<size_t> dist(0, g_app_wp_paths.size() - 1);
    const size_t start = dist(rng);
    for (size_t k = 0; k < g_app_wp_paths.size(); ++k) {
        const std::wstring& p = g_app_wp_paths[(start + k) % g_app_wp_paths.size()];
        std::vector<uint8_t> rgba;
        std::string err;
        if (load_rgba_scaled(p, kWpW, kWpH, true, rgba, err)) {
            publish_wp_override(rgba);
            const size_t sl = p.find_last_of(L"\\/");
            out_name = wide_to_utf8(sl == std::wstring::npos ? p : p.substr(sl + 1));
            return true;
        }
    }
    return false;
}

std::vector<std::vector<uint8_t>> g_wp_thumbs_96;
std::string g_active_stock_key;

std::string current_active_wp_key_locked()
{
    if (!g_active_gallery_name.empty()) return g_active_gallery_name;
    if (!g_active_custom_wp_label.empty()) return std::string("WP:") + g_active_custom_wp_label;
    if (!g_active_stock_key.empty()) return g_active_stock_key;
    return "STOCK:0";
}

void build_procedural_stock_swatch(size_t si, int w, int h, std::vector<uint8_t>& out_rgba)
{
    static constexpr uint8_t kPal[25][2][3] = {
        {{ 24,148,176}, { 10, 56, 86}}, {{ 76,164, 88}, { 28, 78, 42}}, {{ 46,168,142}, { 18, 72, 68}},
        {{102,118,214}, { 26, 78,148}}, {{218,128, 52}, {108, 44, 20}}, {{198, 78,118}, { 88, 24, 48}},
        {{148, 86,232}, { 36, 22, 86}}, {{224, 72,112}, { 54,116,210}}, {{ 64,186,212}, {168, 62,184}},
        {{232,154, 62}, { 92, 48,178}}, {{210, 88,132}, { 72, 26, 52}}, {{ 68,136,226}, { 22, 46,102}},
        {{ 74,186,108}, { 24, 68, 40}}, {{228,142, 58}, { 92, 42, 18}}, {{196, 72,112}, { 58, 20, 38}},
        {{ 58,124,218}, { 18, 38, 86}}, {{ 62,172,102}, { 20, 58, 34}}, {{222,128, 48}, { 84, 36, 16}},
        {{ 96,152,196}, { 46, 72, 54}}, {{186,128, 88}, { 52, 64, 92}}, {{236,142, 86}, { 58, 86,132}},
        {{214,162, 96}, { 92, 62, 42}}, {{238,118, 78}, { 48, 42, 96}}, {{142,116, 98}, { 54, 44, 42}},
        {{ 82,148,198}, {148,116, 82}},
    };
    const size_t pi = si < 25 ? si : 0;
    out_rgba.resize(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; ++y) {
        const float v = float(y) / float(std::max(1, h - 1));
        for (int x = 0; x < w; ++x) {
            const float u = float(x) / float(std::max(1, w - 1));
            const float d1 = std::hypot(u - 0.18f, (v - 0.36f) * 1.4f);
            const float d2 = std::hypot(u - 0.85f, (v - 0.72f) * 1.4f);
            const float arc = (std::fabs(d1 - 0.56f) < 0.025f || std::fabs(d2 - 0.62f) < 0.025f) ? 0.24f : 0.0f;
            const float t = std::clamp(v * 0.78f + u * 0.22f, 0.0f, 1.0f);
            uint8_t* p = &out_rgba[(size_t(y) * size_t(w) + size_t(x)) * 4u];
            for (int c = 0; c < 3; ++c) {
                const float base = float(kPal[pi][0][c]) * (1.0f - t) + float(kPal[pi][1][c]) * t;
                p[c] = static_cast<uint8_t>(std::clamp(std::nearbyint(base * (1.0f - arc) + 255.0f * arc), 0.0f, 255.0f));
            }
            p[3] = 255u;
        }
    }
}

void decode_bc1_color_block(const uint8_t blk[8], uint8_t out_px[16][4], bool force_opaque)
{
    const uint16_t c0 = uint16_t(blk[0]) | (uint16_t(blk[1]) << 8);
    const uint16_t c1 = uint16_t(blk[2]) | (uint16_t(blk[3]) << 8);
    auto exp565 = [](uint16_t c, uint8_t rgb[3]) {
        const uint8_t r5 = (c >> 11) & 31u, g6 = (c >> 5) & 63u, b5 = c & 31u;
        rgb[0] = uint8_t((r5 << 3) | (r5 >> 2));
        rgb[1] = uint8_t((g6 << 2) | (g6 >> 4));
        rgb[2] = uint8_t((b5 << 3) | (b5 >> 2));
    };
    uint8_t pal[4][4]{};
    exp565(c0, pal[0]); pal[0][3] = 255;
    exp565(c1, pal[1]); pal[1][3] = 255;
    if (c0 > c1 || force_opaque) {
        for (int k = 0; k < 3; ++k) {
            pal[2][k] = uint8_t((2u * pal[0][k] + pal[1][k] + 1u) / 3u);
            pal[3][k] = uint8_t((pal[0][k] + 2u * pal[1][k] + 1u) / 3u);
        }
        pal[2][3] = pal[3][3] = 255;
    } else {
        for (int k = 0; k < 3; ++k) {
            pal[2][k] = uint8_t((uint32_t(pal[0][k]) + pal[1][k]) / 2u);
            pal[3][k] = 0;
        }
        pal[2][3] = 255;
        pal[3][3] = 255;
    }
    uint32_t idx_bits = 0;
    std::memcpy(&idx_bits, blk + 4, 4);
    for (int i = 0; i < 16; ++i) {
        const uint32_t ci = (idx_bits >> (i * 2)) & 3u;
        std::memcpy(out_px[i], pal[ci], 4);
    }
}

void decode_bc7_block_rgba(const uint8_t blk[16], uint8_t out_px[16][4])
{
    static constexpr uint16_t kPart2[64] = {
        0xCCCC,0x8888,0xEEEE,0xECC8,0xC880,0xFEEC,0xFEC8,0xEC80,0xC800,0xFFEC,0xFE80,0xE800,0xFFE8,0xFF00,0xFFF0,0xF000,
        0xF710,0x008E,0x7100,0x08CE,0x008C,0x7310,0x3100,0x8CCE,0x088C,0x3110,0x6666,0x366C,0x17E8,0x0FF0,0x718E,0x399C,
        0xAAAA,0xF0F0,0x5A5A,0x33CC,0x3C3C,0x55AA,0x9696,0xA55A,0x73CE,0x13C8,0x324C,0x3BDC,0x6996,0xC33C,0x9966,0x0660,
        0x0272,0x04E4,0x4E40,0x2720,0xC936,0x936C,0x39C6,0x639C,0x9336,0x9CC6,0x817E,0xE718,0xCCF0,0x0FCC,0x7744,0xEE22
    };
    static constexpr uint32_t kPart3[64] = {
        0xAA685050,0x6A5A5040,0x5A5A4200,0x5450A0A8,0xA5A50000,0xA0A05050,0x5555A0A0,0x5A5A5050,
        0xAA550000,0xAA555500,0xAAAA5500,0x90909090,0x94949494,0xA4A4A4A4,0xA9A59450,0x2A0A4250,
        0xA5945040,0x0A425054,0xA5A5A500,0x55A0A0A0,0xA8A85454,0x6A6A4040,0xA4A45000,0x1A1A0500,
        0x0050A4A4,0xAAA59090,0x14696914,0x69691400,0xA08585A0,0xAA821414,0x50A4A450,0x6A5A0200,
        0xA9A58000,0x5090A0A8,0xA8A09050,0x24242424,0x00AA5500,0x24924924,0x24499224,0x50A50A50,
        0x500AA550,0xAAAA4444,0x66660000,0xA5A0A5A0,0x50A050A0,0x69286928,0x44AAAA44,0x66666600,
        0xAA444444,0x54A854A8,0x95809580,0x96969600,0xA85454A8,0x80959580,0xAA141414,0x96960000,
        0xAAAA1414,0xA05050A0,0xA0A5A5A0,0x96000000,0x40804080,0xA9A8A9A8,0xAAAAAA44,0x2A4A5254
    };
    static constexpr uint8_t kAnc2[64] = {
        15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15, 2, 8, 2, 2, 8, 8,15, 2, 8, 2, 2, 8, 8, 2, 2,
        15,15, 6, 8, 2, 8,15,15, 2, 8, 2, 2, 2,15,15, 6, 6, 2, 6, 8,15,15, 2, 2,15,15,15,15,15, 2, 2,15
    };
    static constexpr uint8_t kAnc3a[64] = {
         3, 3,15,15, 8, 3,15,15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8,15, 3, 3, 6,10, 5, 8, 8, 6, 8, 5,15,15,
         8,15, 3, 5, 6,10, 8,15,15, 3,15, 5,15,15,15,15, 3,15, 5, 5, 5, 8, 5,10, 5,10, 8,13,15,12, 3, 3
    };
    static constexpr uint8_t kAnc3b[64] = {
        15, 8, 8, 3,15,15, 3, 8,15,15,15,15,15,15,15, 8,15, 8,15, 3,15, 8,15, 8, 3,15, 6,10,15,15,10, 8,
        15, 3,15,10,10, 8, 9,10, 6,15, 8,15, 3, 6, 6, 8,15, 3,15,15,15,15,15,15,15,15,15,15, 3,15,15, 8
    };
    static constexpr uint8_t kW2[4]  = {0, 21, 43, 64};
    static constexpr uint8_t kW3[8]  = {0, 9, 18, 27, 37, 46, 55, 64};
    static constexpr uint8_t kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

    uint64_t lo = 0, hi = 0;
    std::memcpy(&lo, blk, 8);
    std::memcpy(&hi, blk + 8, 8);
    if ((lo & 0xFFu) == 0) {
        for (int i = 0; i < 16; ++i) { out_px[i][0] = out_px[i][1] = out_px[i][2] = 0; out_px[i][3] = 255; }
        return;
    }
    int mode = 0;
    while (mode < 8 && ((lo >> mode) & 1ULL) == 0) ++mode;
    if (mode >= 8) {
        for (int i = 0; i < 16; ++i) { out_px[i][0] = out_px[i][1] = out_px[i][2] = 0; out_px[i][3] = 255; }
        return;
    }
    int bitpos = mode + 1;
    auto rd = [&](int nb) -> uint32_t {
        if (nb <= 0) return 0;
        uint32_t v = 0;
        if (bitpos < 64) {
            v = static_cast<uint32_t>(lo >> bitpos);
            if (bitpos + nb > 64) v |= static_cast<uint32_t>(hi << (64 - bitpos));
        } else {
            v = static_cast<uint32_t>(hi >> (bitpos - 64));
        }
        bitpos += nb;
        return v & ((1u << nb) - 1u);
    };
    static constexpr int kSub[8]  = {3, 2, 3, 2, 1, 1, 1, 2};
    static constexpr int kPart[8] = {4, 6, 6, 6, 0, 0, 0, 6};
    static constexpr int kRot[8]  = {0, 0, 0, 0, 2, 2, 0, 0};
    static constexpr int kIM[8]   = {0, 0, 0, 0, 1, 0, 0, 0};
    static constexpr int kCB[8]   = {4, 6, 5, 7, 5, 7, 7, 5};
    static constexpr int kAB[8]   = {0, 0, 0, 0, 6, 8, 7, 5};
    static constexpr int kEP[8]   = {1, 0, 0, 1, 0, 0, 1, 1};
    static constexpr int kSP[8]   = {0, 1, 0, 0, 0, 0, 0, 0};
    static constexpr int kIB[8]   = {3, 3, 2, 2, 2, 2, 4, 2};
    static constexpr int kIB2[8]  = {0, 0, 0, 0, 3, 2, 0, 0};

    const int ns = kSub[mode];
    const uint32_t part = rd(kPart[mode]) & 63u;
    const uint32_t rot  = rd(kRot[mode]);
    const uint32_t imod = rd(kIM[mode]);
    uint8_t ep[6][4]{};
    for (int ch = 0; ch < 3; ++ch) {
        for (int e = 0; e < ns * 2; ++e) ep[e][ch] = uint8_t(rd(kCB[mode]));
    }
    if (kAB[mode] > 0) {
        for (int e = 0; e < ns * 2; ++e) ep[e][3] = uint8_t(rd(kAB[mode]));
    } else {
        for (int e = 0; e < ns * 2; ++e) ep[e][3] = 255;
    }
    uint8_t pbit[6]{};
    if (kEP[mode]) {
        for (int e = 0; e < ns * 2; ++e) pbit[e] = uint8_t(rd(1));
    } else if (kSP[mode]) {
        for (int s = 0; s < ns; ++s) pbit[s * 2] = pbit[s * 2 + 1] = uint8_t(rd(1));
    }
    const bool has_p = (kEP[mode] || kSP[mode]);
    for (int e = 0; e < ns * 2; ++e) {
        for (int ch = 0; ch < 3; ++ch) {
            int cb = kCB[mode];
            uint32_t v = ep[e][ch];
            if (has_p) { v = (v << 1) | pbit[e]; ++cb; }
            v = (v << (8 - cb)) | (v >> (2 * cb - 8));
            ep[e][ch] = uint8_t(v);
        }
        if (kAB[mode] > 0) {
            int ab = kAB[mode];
            uint32_t v = ep[e][3];
            if (has_p) { v = (v << 1) | pbit[e]; ++ab; }
            if (ab < 8) v = (v << (8 - ab)) | (v >> (2 * ab - 8));
            ep[e][3] = uint8_t(v);
        }
    }
    uint8_t idx1[16]{}, idx2[16]{};
    for (int i = 0; i < 16; ++i) {
        bool anc = (i == 0) || (ns == 2 && i == kAnc2[part]) || (ns == 3 && (i == kAnc3a[part] || i == kAnc3b[part]));
        idx1[i] = uint8_t(rd(kIB[mode] - (anc ? 1 : 0)));
    }
    if (kIB2[mode] > 0) {
        for (int i = 0; i < 16; ++i) idx2[i] = uint8_t(rd(kIB2[mode] - (i == 0 ? 1 : 0)));
    }
    auto wt = [](int bits, uint8_t ix) -> uint32_t {
        return (bits == 2) ? kW2[ix & 3] : (bits == 3) ? kW3[ix & 7] : kW4[ix & 15];
    };
    for (int i = 0; i < 16; ++i) {
        int sub = 0;
        if (ns == 2) sub = (kPart2[part] >> i) & 1;
        else if (ns == 3) sub = (kPart3[part] >> (i * 2)) & 3;
        const uint8_t* e0 = ep[sub * 2];
        const uint8_t* e1 = ep[sub * 2 + 1];
        const uint32_t wc = imod ? wt(kIB2[mode], idx2[i]) : wt(kIB[mode], idx1[i]);
        const uint32_t wa = (kIB2[mode] > 0) ? (imod ? wt(kIB[mode], idx1[i]) : wt(kIB2[mode], idx2[i])) : wc;
        for (int ch = 0; ch < 3; ++ch) out_px[i][ch] = uint8_t(((64u - wc) * e0[ch] + wc * e1[ch] + 32u) >> 6);
        out_px[i][3] = (kAB[mode] > 0) ? uint8_t(((64u - wa) * e0[3] + wa * e1[3] + 32u) >> 6) : 255u;
        if (rot == 1) std::swap(out_px[i][3], out_px[i][0]);
        else if (rot == 2) std::swap(out_px[i][3], out_px[i][1]);
        else if (rot == 3) std::swap(out_px[i][3], out_px[i][2]);
        out_px[i][3] = 255u;
    }
}

bool decode_linear_wp_to_256x512_rgba(const std::vector<uint8_t>& lin, uint8_t fmt_kind, std::vector<uint8_t>& out_256x512)
{
    const size_t blk_bytes = (fmt_kind == 0) ? 8u : 16u;
    if (lin.size() < size_t(kWpBx) * size_t(kWpBy) * blk_bytes) return false;
    out_256x512.resize(256u * 512u * 4u);
    for (int by = 0; by < kWpBy; ++by) {
        for (int bx = 0; bx < kWpBx; ++bx) {
            const uint8_t* blk = &lin[(size_t(by) * size_t(kWpBx) + size_t(bx)) * blk_bytes];
            uint8_t px[16][4];
            if (fmt_kind == 0) decode_bc1_color_block(blk, px, false);
            else if (fmt_kind == 2) decode_bc1_color_block(blk + 8, px, true);
            else decode_bc7_block_rgba(blk, px);
            for (int oy = 0; oy < 2; ++oy) {
                for (int ox = 0; ox < 2; ++ox) {
                    const int i00 = (oy * 2 + 0) * 4 + (ox * 2 + 0);
                    const int i10 = (oy * 2 + 0) * 4 + (ox * 2 + 1);
                    const int i01 = (oy * 2 + 1) * 4 + (ox * 2 + 0);
                    const int i11 = (oy * 2 + 1) * 4 + (ox * 2 + 1);
                    uint8_t* dst = &out_256x512[((size_t(by * 2 + oy) * 256u) + size_t(bx * 2 + ox)) * 4u];
                    for (int c = 0; c < 3; ++c) {
                        dst[c] = uint8_t((uint32_t(px[i00][c]) + px[i10][c] + px[i01][c] + px[i11][c] + 2u) >> 2);
                    }
                    dst[3] = 255u;
                }
            }
        }
    }
    return true;
}

bool write_raw_stock_rgba(const std::wstring& cache_dir, size_t idx, const std::vector<uint8_t>& rgba_256x512)
{
    if (cache_dir.empty() || rgba_256x512.size() != 256u * 512u * 4u) return false;
    wchar_t fn[32];
    swprintf(fn, 32, L"\\wp_stock_%02zu.rgba", idx);
    HANDLE f = CreateFileW((cache_dir + fn).c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    const BOOL ok = WriteFile(f, rgba_256x512.data(), DWORD(rgba_256x512.size()), &wr, nullptr);
    CloseHandle(f);
    return ok && wr == DWORD(rgba_256x512.size());
}

void publish_wp_list_shm_locked()
{
    ensure_wp_list_shm();
    if (!g_wp_list_shm) return;
    const std::wstring cdir = get_wp_cache_dir(get_mod_dir());
    uint32_t idx_out = 0;
    uint32_t cached_mask = 0;
    for (size_t i = 0; i < g_wp_catalog.size() && idx_out < kWpListMaxItems; ++i) {
        if (i >= g_wp_thumbs_96.size() || g_wp_thumbs_96[i].size() != kWpThumbBytes) {
            continue;
        }
        const auto& item = g_wp_catalog[i];
        auto& dst = g_wp_list_shm->items[idx_out];
        dst.kind = item.is_gallery ? 1u : (is_default_wallpaper(std::wstring(item.basename.begin(), item.basename.end())) ? 2u : 0u);
        // Check source_path filename directly for bundled stock vs custom upload
        if (!item.is_gallery) {
            const size_t sl = item.path.find_last_of(L"\\/");
            std::wstring fn = (sl == std::wstring::npos) ? item.path : item.path.substr(sl + 1);
            dst.kind = is_default_wallpaper(fn) ? 2u : 0u;
            copy_wp_str(dst.key, sizeof(dst.key), std::string("WP:") + item.label);
        } else {
            copy_wp_str(dst.key, sizeof(dst.key), item.basename);
        }
        copy_wp_str(dst.label, sizeof(dst.label), item.label);
        std::memcpy(dst.thumb_rgba, g_wp_thumbs_96[i].data(), kWpThumbBytes);
        dst.has_thumb = 1u;
        ++idx_out;
    }
    for (size_t si = 0; si < kMaxWpSlots && idx_out < kWpListMaxItems; ++si) {
        std::vector<uint8_t> raw, t96;
        if (read_raw_stock_rgba(cdir, si, raw)) {
            // stock game phone wallpapers are 256x512 designed for a 9:16 (288:512) phone display;
            // center-crop rows [26..485] (459 rows -> 288:459 == 128:204 exact!) so circles render 100% round!
            if (raw.size() >= 256u * 512u * 4u) {
                scale_rgba_bilinear(raw.data() + (26u * 256u * 4u), 256, 459, kWpThumbW, kWpThumbH, t96);
            } else {
                scale_rgba_bilinear(raw.data(), 256, 512, kWpThumbW, kWpThumbH, t96);
            }
            cached_mask |= (1u << si);
        } else {
            build_procedural_stock_swatch(si, kWpThumbW, kWpThumbH, t96);
        }
        if (t96.size() != kWpThumbBytes) continue;
        auto& dst = g_wp_list_shm->items[idx_out];
        dst.kind = 3u;
        copy_wp_str(dst.key, sizeof(dst.key), std::string("STOCK:") + std::to_string(si));
        copy_wp_str(dst.label, sizeof(dst.label), kNativeStockNames[si]);
        std::memcpy(dst.thumb_rgba, t96.data(), kWpThumbBytes);
        dst.has_thumb = 1u;
        ++idx_out;
    }
    if (g_wp_shm) g_wp_shm->stock_cached_mask = cached_mask;
    g_wp_list_shm->count = idx_out;
    copy_wp_str(g_wp_list_shm->active_key, sizeof(g_wp_list_shm->active_key), current_active_wp_key_locked());
    MemoryBarrier();
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_list_shm->seq));
}

void load_custom_wallpapers()
{
    const std::wstring mod_dir = get_mod_dir();
    if (mod_dir.empty()) return;
    std::wstring wp_dir = mod_dir + L"\\iMedia\\wallpapers";
    std::wstring cache_dir = get_wp_cache_dir(mod_dir);

    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileW((wp_dir + L"\\*").c_str(), &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const wchar_t* ext = std::wcsrchr(fd.cFileName, L'.');
            if (!ext) continue;
            if (_wcsicmp(ext, L".png") == 0 || _wcsicmp(ext, L".jpg") == 0 ||
                _wcsicmp(ext, L".jpeg") == 0 || _wcsicmp(ext, L".bmp") == 0 ||
                _wcsicmp(ext, L".webp") == 0) {
                files.push_back(fd.cFileName);
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }
    std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) {
        const bool da = is_default_wallpaper(a);
        const bool db = is_default_wallpaper(b);
        if (da != db) return !da; // user-added custom wallpapers first above defaults
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });

    std::vector<GalleryPhoto> gallery = scan_gallery_photos(mod_dir);

    struct DecodedWp {
        std::string filename;
        std::wstring source_path;
        std::string ga_basename;
        bool is_gallery = false;
        bool is_default = false;
        std::vector<uint8_t> rgba;
    };
    std::vector<WpCatalogItem> catalog;
    std::vector<DecodedWp> file_wp;
    std::vector<std::wstring> all_app_paths;

    for (size_t i = 0; i < files.size() && !g_stop.load(); ++i) {
        std::wstring full = wp_dir + L"\\" + files[i];
        all_app_paths.push_back(full);
        std::string err;
        std::vector<uint8_t> rgba;
        if (!load_rgba_scaled(full, kWpW, kWpH, true, rgba, err))
            continue;
        DecodedWp dw;
        dw.filename = wide_to_utf8(files[i]);
        dw.source_path = full;
        dw.is_gallery = false;
        dw.is_default = is_default_wallpaper(files[i]);
        dw.rgba = std::move(rgba);
        file_wp.push_back(std::move(dw));
    }

    // 1. Custom uploaded wallpapers (user files in wallpapers/) first
    size_t n_custom = 0;
    std::vector<std::vector<uint8_t>> decoded_rgba;
    std::vector<std::vector<uint8_t>> thumbs_96;
    for (size_t i = 0; i < file_wp.size(); ++i) {
        if (!file_wp[i].is_default) {
            catalog.push_back(WpCatalogItem{false, file_wp[i].source_path, {}, file_wp[i].filename});
            std::vector<uint8_t> t96;
            std::string terr;
            if (!load_rgba_scaled(file_wp[i].source_path, kWpThumbW, kWpThumbH, true, t96, terr) ||
                t96.size() != kWpThumbBytes) {
                scale_rgba_bilinear(file_wp[i].rgba.data(), kWpW, kWpH, kWpThumbW, kWpThumbH, t96);
            }
            thumbs_96.push_back(std::move(t96));
            decoded_rgba.push_back(std::move(file_wp[i].rgba));
            ++n_custom;
        }
    }
    // 2. In-game Gallery photos next
    for (const auto& gp : gallery) {
        std::vector<uint8_t> jpeg, t96;
        uint64_t creat = 0;
        std::string lbl, err;
        if (!extract_ga_jpeg(gp.path, jpeg, creat, lbl) ||
            !load_rgba_scaled_mem(jpeg.data(), jpeg.size(), kWpThumbW, kWpThumbH, true, t96, err) ||
            t96.size() != kWpThumbBytes) {
            continue;
        }
        catalog.push_back(WpCatalogItem{true, gp.path, gp.basename, gp.label});
        thumbs_96.push_back(std::move(t96));
        decoded_rgba.emplace_back();
    }
    // 3. Stock / bundled default wallpapers
    for (size_t i = 0; i < file_wp.size(); ++i) {
        if (file_wp[i].is_default) {
            catalog.push_back(WpCatalogItem{false, file_wp[i].source_path, {}, file_wp[i].filename});
            std::vector<uint8_t> t96;
            std::string terr;
            if (!load_rgba_scaled(file_wp[i].source_path, kWpThumbW, kWpThumbH, true, t96, terr) ||
                t96.size() != kWpThumbBytes) {
                scale_rgba_bilinear(file_wp[i].rgba.data(), kWpW, kWpH, kWpThumbW, kWpThumbH, t96);
            }
            thumbs_96.push_back(std::move(t96));
            decoded_rgba.push_back(std::move(file_wp[i].rgba));
        }
    }

    g_cached_stock_mask.store(read_cached_stock_mask(cache_dir), std::memory_order_release);
    if ((g_cached_stock_mask.load(std::memory_order_relaxed) & ((1u << kMaxWpSlots) - 1u)) == ((1u << kMaxWpSlots) - 1u)) {
        g_stock_ds_all_done.store(true, std::memory_order_release);
    }
    const uint64_t my_enc_gen = g_ga_preencode_gen.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        g_app_wp_paths = std::move(all_app_paths);
        g_all_gallery = gallery;
        g_wp_catalog = catalog;
        g_wp_thumbs_96 = std::move(thumbs_96);
        g_wp_pages.clear();
        g_wp_encoded.assign(g_wp_catalog.size(), EncodedWpPair{});
        g_wp_page = 0;
        ensure_wp_shm();
        for (size_t s = 0; s < kMaxWpSlots; ++s) {
            g_wp_entries[s].spec = kWpSlotSpecs[s];
            g_wp_entries[s].data.clear();
        }
        g_wp_count.store(kMaxWpSlots, std::memory_order_relaxed);
        if (g_wp_shm) {
            g_wp_shm->slot_count = uint32_t(kMaxWpSlots);
            g_wp_shm->keep_page_textures = 0u;
            g_wp_shm->page_active = 0u;
            g_wp_shm->page_slot_mask = 0u;
        }

        const std::string saved_ga = read_saved_gallery_name(mod_dir);
        if (!saved_ga.empty()) {
            bool restored = false;
            if (saved_ga.rfind("WP:", 0) == 0) {
                const std::string target_lbl = saved_ga.substr(3);
                for (size_t i = 0; i < g_wp_catalog.size(); ++i) {
                    if (!g_wp_catalog[i].is_gallery && _stricmp(g_wp_catalog[i].label.c_str(), target_lbl.c_str()) == 0) {
                        std::vector<uint8_t> rgba;
                        std::string err;
                        if (load_rgba_scaled(g_wp_catalog[i].path, kWpW, kWpH, true, rgba, err)) {
                            g_active_gallery_path.clear();
                            g_active_gallery_name.clear();
                            g_active_stock_key.clear();
                            g_active_custom_wp_label = target_lbl;
                            if (g_wp_shm) g_wp_shm->home_slot_override = -1;
                            publish_wp_override(rgba);
                            restored = true;
                            if (g_log) g_log("logo: restored active file wallpaper %s", target_lbl.c_str());
                        }
                        break;
                    }
                }
            } else if (saved_ga.rfind("STOCK:", 0) == 0) {
                const size_t sidx = size_t(std::strtoul(saved_ga.c_str() + 6, nullptr, 10));
                if (sidx < kMaxWpSlots) {
                    g_active_gallery_path.clear();
                    g_active_gallery_name.clear();
                    g_active_custom_wp_label.clear();
                    g_active_stock_key = std::string("STOCK:") + std::to_string(sidx);
                    std::vector<uint8_t> raw, rgba512;
                    if (read_raw_stock_rgba(cache_dir, sidx, raw)) {
                        scale_rgba_bilinear(raw.data(), 256, 512, kWpW, kWpH, rgba512);
                        if (g_wp_shm) g_wp_shm->home_slot_override = -1;
                        publish_wp_override(rgba512);
                        restored = true;
                        if (g_log) g_log("logo: restored active stock wallpaper #%zu (%s)", sidx, kNativeStockNames[sidx]);
                    } else if (sidx == 0) {
                        if (g_wp_shm) {
                            g_wp_shm->home_slot_override = -1;
                            g_wp_shm->override_on = 0;
                            MemoryBarrier();
                            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_shm->seq));
                        }
                        g_wp_override_on.store(false, std::memory_order_release);
                        restored = true;
                    } else {
                        build_procedural_stock_swatch(sidx, kWpW, kWpH, rgba512);
                        if (g_wp_shm) g_wp_shm->home_slot_override = -1;
                        publish_wp_override(rgba512);
                        restored = true;
                    }
                }
            } else {
                for (const auto& gp : gallery) {
                    if (_stricmp(gp.basename.c_str(), saved_ga.c_str()) == 0) {
                        std::vector<uint8_t> jpeg, rgba;
                        uint64_t creat = 0;
                        std::string lbl, err;
                        if (extract_ga_jpeg(gp.path, jpeg, creat, lbl) &&
                            load_rgba_scaled_mem(jpeg.data(), jpeg.size(), kWpW, kWpH, true, rgba, err)) {
                            g_active_gallery_path = gp.path;
                            g_active_gallery_name = gp.basename;
                            g_active_custom_wp_label.clear();
                            g_active_stock_key.clear();
                            if (g_wp_shm) g_wp_shm->home_slot_override = -1;
                            publish_wp_override(rgba);
                            restored = true;
                            if (g_log) g_log("logo: restored active gallery wallpaper %s", gp.basename.c_str());
                        }
                        break;
                    }
                }
            }
            if (!restored && saved_ga.rfind("WP:", 0) != 0 && saved_ga.rfind("STOCK:", 0) != 0) {
                std::string picked;
                write_saved_gallery_name(mod_dir, "");
                if (pick_random_app_wallpaper_locked(picked)) {
                    g_active_custom_wp_label = picked;
                    queue_wp_notify("Gallery wallpaper deleted -> Random wallpaper: " + picked);
                    if (g_log) g_log("logo: saved gallery wallpaper missing -> random wallpaper %s", picked.c_str());
                }
            }
        }
        publish_wp_list_shm_locked();
    }
    (void)my_enc_gen;
    g_wp_ready.store(true, std::memory_order_release);
    text_hook_refresh_wallpapers(true);
    if (g_log) g_log("logo: prepared unified wallpaper catalog (%zu custom, %zu gallery, %zu total + 25 native stock)",
                     n_custom, gallery.size(), catalog.size());
}

bool seh_ds_run_single_read(void* queue,
                            EnqueueFn enqueue_fn,
                            EnqueueStatusFn enqueue_status_fn,
                            SubmitQueueFn submit_fn,
                            void* status_arr,
                            const DsRequest* req,
                            HRESULT* out_hr)
{
    if (out_hr) *out_hr = E_FAIL;
    __try {
        void** svt = *static_cast<void***>(status_arr);
        if (!svt || !svt[kStatusIsCompleteSlot] || !svt[kStatusGetHResultSlot]) return false;
        auto is_complete = reinterpret_cast<StatusIsCompleteFn>(svt[kStatusIsCompleteSlot]);
        auto get_hr = reinterpret_cast<StatusGetHResultFn>(svt[kStatusGetHResultSlot]);
        enqueue_fn(queue, req);
        enqueue_status_fn(queue, status_arr, 0u);
        submit_fn(queue);
        const ULONGLONG t0 = GetTickCount64();
        while (!is_complete(status_arr, 0u)) {
            if ((GetTickCount64() - t0) > 8000ULL) return false;
            Sleep(2);
        }
        const HRESULT hr = get_hr(status_arr, 0u);
        if (out_hr) *out_hr = hr;
        return SUCCEEDED(hr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void seh_ds_release_obj(void* obj)
{
    if (!obj) return;
    __try {
        void** vt = *static_cast<void***>(obj);
        if (vt && vt[kObjReleaseSlot]) reinterpret_cast<ObjReleaseFn>(vt[kObjReleaseSlot])(obj);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void extract_native_stock_wallpapers_once(const std::wstring& mod_dir)
{
    if (g_stock_extract_attempted.load(std::memory_order_acquire)) return;
    if (!g_seen_read.load(std::memory_order_acquire)) return;
    const std::wstring cdir = get_wp_cache_dir(mod_dir);
    uint32_t disk_m = read_cached_stock_mask(cdir);
    const uint32_t all_mask = (1u << kMaxWpSlots) - 1u;
    if ((disk_m & all_mask) == all_mask) {
        g_cached_stock_mask.store(disk_m, std::memory_order_release);
        g_stock_extract_attempted.store(true, std::memory_order_release);
        return;
    }
    void* factory = g_own_ds_factory.load(std::memory_order_acquire);
    void* own_q = g_own_ds_queue.load(std::memory_order_acquire);
    auto create_sa = g_create_status_array.load(std::memory_order_acquire);
    auto enq_fn = g_enqueue.load(std::memory_order_acquire);
    auto enq_st = g_enqueue_status.load(std::memory_order_acquire);
    auto sub_fn = g_submit_queue.load(std::memory_order_acquire);
    auto open_fn = g_open_file.load(std::memory_order_acquire);
    if (!factory || !own_q || !create_sa || !enq_fn || !enq_st || !sub_fn) return;

    void* file_obj = g_main_ui_ds_file.load(std::memory_order_acquire);
    void* opened_file = nullptr;
    if (!file_obj && open_fn) {
        std::vector<std::wstring> paths;
        {
            std::lock_guard<std::mutex> slk(g_stock_ds_mu);
            paths = g_ttdb_ui_paths;
        }
        if (paths.empty()) return; // wait until ttdb_ui.ttpf is seen
        // Prefer the base data\ttdb\ui\ttdb_ui.ttpf over smaller pack\ overlays
        std::sort(paths.begin(), paths.end(), [](const std::wstring& a, const std::wstring& b) {
            const bool pa = (wcsstr(a.c_str(), L"\\pack\\") != nullptr || wcsstr(a.c_str(), L"\\PACK\\") != nullptr);
            const bool pb = (wcsstr(b.c_str(), L"\\pack\\") != nullptr || wcsstr(b.c_str(), L"\\PACK\\") != nullptr);
            return (!pa && pb);
        });
        for (const auto& p : paths) {
            void* candidate = nullptr;
            if (SUCCEEDED(open_fn(factory, p.c_str(), nullptr, &candidate)) && candidate) {
                opened_file = candidate;
                file_obj = candidate;
                break;
            }
        }
    }
    if (!file_obj) return;

    const bool using_verified_main = (file_obj == g_main_ui_ds_file.load(std::memory_order_acquire));
    void* status_arr = nullptr;
    if (FAILED(create_sa(factory, 1u, "imedia_wp_stock", nullptr, &status_arr)) || !status_arr) {
        seh_ds_release_obj(opened_file);
        return;
    }

    // Permanent static DMA buffer so an in-flight read can never hit a use-after-free even on timeout.
    static alignas(64) uint8_t s_stock_dma_buf[kWpBc7Bytes];
    uint32_t extracted = 0;
    uint32_t total_ok = 0;
    for (size_t si = 0; si < kMaxWpSlots && !g_stop.load(); ++si) {
        if ((disk_m & (1u << si)) != 0) {
            ++total_ok;
            continue;
        }
        const auto& spec = kWpSlotSpecs[si];
        const uint64_t bc_num = (spec.fmt_kind == 0) ? 1ULL : (spec.fmt_kind == 2) ? 3ULL : 7ULL;
        const uint64_t try_opts[2] = { kZlib, (bc_num << 1) };
        bool got = false;
        for (int pass = 0; pass < 2 && !got; ++pass) {
            DsRequest req{};
            req.options = try_opts[pass];
            req.destination = s_stock_dma_buf;
            req.destination_size = spec.decoded;
            req.source = file_obj;
            req.offset = spec.offset;
            req.source_size = spec.packed;
            req.name = "imedia_stock_wp";
            HRESULT hr = E_FAIL;
            if (seh_ds_run_single_read(own_q, enq_fn, enq_st, sub_fn, status_arr, &req, &hr)) {
                got = true;
            }
        }
        if (got) {
            std::vector<uint8_t> lin, rgba256;
            if (untile_wp_to_linear(s_stock_dma_buf, spec.fmt_kind, lin) &&
                decode_linear_wp_to_256x512_rgba(lin, spec.fmt_kind, rgba256) &&
                write_raw_stock_rgba(cdir, si, rgba256)) {
                disk_m |= (1u << si);
                ++extracted;
                ++total_ok;
            }
        }
    }

    seh_ds_release_obj(status_arr);
    seh_ds_release_obj(opened_file);
    g_cached_stock_mask.store(disk_m, std::memory_order_release);
    if ((disk_m & all_mask) == all_mask || using_verified_main) {
        g_stock_extract_attempted.store(true, std::memory_order_release);
    }
    if (extracted > 0) {
        {
            std::lock_guard<std::mutex> lk(g_wp_state_mu);
            publish_wp_list_shm_locked();
        }
        if (g_log) g_log("logo: extracted %u native stock wallpapers (%u/%zu cached in wp_cache)",
                         extracted, total_ok, kMaxWpSlots);
    } else if (g_log && (disk_m & all_mask) != all_mask) {
        g_log("logo: native stock wallpaper extract completed (%u/%zu cached)", total_ok, kMaxWpSlots);
    }
}

void tick_wallpaper_watcher()
{
    const std::wstring mod_dir = get_mod_dir();
    if (mod_dir.empty()) return;
    extract_native_stock_wallpapers_once(mod_dir);

    std::wstring check_path;
    std::string check_name;
    {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        check_path = g_active_gallery_path;
        check_name = g_active_gallery_name;
    }
    bool reload_now = false;
    if (!check_path.empty() && GetFileAttributesW(check_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        if (g_active_gallery_path == check_path) {
            g_active_gallery_path.clear();
            g_active_gallery_name.clear();
            write_saved_gallery_name(mod_dir, "");
            std::string picked;
            if (pick_random_app_wallpaper_locked(picked)) {
                queue_wp_notify("Gallery photo deleted -> Random wallpaper: " + picked);
                if (g_log) g_log("logo: active gallery wallpaper %s deleted -> random %s", check_name.c_str(), picked.c_str());
            } else {
                g_wp_override_on.store(false, std::memory_order_release);
                if (g_wp_shm) g_wp_shm->override_on = 0;
            }
            reload_now = true;
        }
    }
    if (reload_now) {
        load_custom_wallpapers();
        return;
    }

    static std::string s_last_ga_sig;
    static uint32_t s_last_stock_mask = 0xFFFFFFFFu;
    static ULONGLONG s_last_scan_ms = 0;
    const ULONGLONG now_ms = GetTickCount64();

    // Decode up to 4 DirectStorage-staged stock wallpaper linear blocks per tick to cache/wp_stock_XX.rgba!
    {
        const std::wstring cdir = get_wp_cache_dir(mod_dir);
        uint32_t disk_m = read_cached_stock_mask(cdir);
        for (int batch = 0; batch < 4; ++batch) {
            size_t decode_slot = SIZE_MAX;
            std::vector<uint8_t> decode_lin;
            {
                std::lock_guard<std::mutex> slk(g_stock_ds_mu);
                reap_ds_stock_jobs_locked();
                for (size_t si = 0; si < kMaxWpSlots; ++si) {
                    if ((disk_m & (1u << si)) != 0) {
                        if (!g_stock_staged_lin[si].empty()) {
                            g_stock_staged_lin[si].clear();
                            g_stock_staged_lin[si].shrink_to_fit();
                        }
                        continue;
                    }
                    if ((g_stock_ds_staged_mask & (1u << si)) != 0 && !g_stock_staged_lin[si].empty()) {
                        decode_slot = si;
                        decode_lin = std::move(g_stock_staged_lin[si]);
                        g_stock_staged_lin[si].clear();
                        g_stock_staged_lin[si].shrink_to_fit();
                        break;
                    }
                }
            }
            if (decode_slot >= kMaxWpSlots || decode_lin.empty()) break;
            std::vector<uint8_t> rgba256;
            if (decode_linear_wp_to_256x512_rgba(decode_lin, kWpSlotSpecs[decode_slot].fmt_kind, rgba256) &&
                write_raw_stock_rgba(cdir, decode_slot, rgba256)) {
                disk_m |= (1u << decode_slot);
            }
        }
        g_cached_stock_mask.store(disk_m, std::memory_order_release);
        if ((disk_m & ((1u << kMaxWpSlots) - 1u)) == ((1u << kMaxWpSlots) - 1u)) {
            g_stock_ds_all_done.store(true, std::memory_order_release);
        }
    }

    if (now_ms - s_last_scan_ms >= 1000) {
        s_last_scan_ms = now_ms;
        auto cur_ga = scan_gallery_photos(mod_dir);
        std::string sig = std::to_string(cur_ga.size()) + ":" + (cur_ga.empty() ? std::string() : cur_ga[0].basename);
        if (!s_last_ga_sig.empty() && sig != s_last_ga_sig) {
            load_custom_wallpapers();
        }
        s_last_ga_sig = std::move(sig);
        // Pick up any newly cached original stock RGBA thumbnails from GPU
        const std::wstring cdir = get_wp_cache_dir(mod_dir);
        uint32_t mask_now = read_cached_stock_mask(cdir);
        g_cached_stock_mask.store(mask_now, std::memory_order_release);
        if ((mask_now & ((1u << kMaxWpSlots) - 1u)) == ((1u << kMaxWpSlots) - 1u)) {
            g_stock_ds_all_done.store(true, std::memory_order_release);
        }
        if (s_last_stock_mask != 0xFFFFFFFFu && mask_now != s_last_stock_mask) {
            std::lock_guard<std::mutex> lk(g_wp_state_mu);
            publish_wp_list_shm_locked();
        }
        s_last_stock_mask = mask_now;
    }
}

void worker(std::wstring path)
{
    ensure_logo_shm();
    std::string error;
    std::vector<uint8_t> rgba;
    if (path.empty() || !load_rgba(path, rgba, error)) {
        build_default_rgba(rgba);
    }
    encode_rgba_both(rgba, &g_picture, &g_default_linear);
    g_has_track_art.store(false, std::memory_order_release);
    g_ambient_rgb_packed.store(164u | (34u << 8) | (84u << 16), std::memory_order_release);
    g_ambient_mid_packed.store(140u | (40u << 8) | (58u << 16), std::memory_order_release);
    g_ambient_bot_packed.store(78u  | (24u << 8) | (30u << 16), std::memory_order_release);
    if (g_picture.size() == kTexBytes) {
        std::memcpy(g_logo_ds_buf[0], g_picture.data(), kTexBytes);
        std::memcpy(g_logo_ds_buf[1], g_picture.data(), kTexBytes);
        g_logo_ds_slot.store(0, std::memory_order_release);
    }
    build_apple_music_icons_128();
    {
        std::vector<uint8_t> ihack_rgba;
        build_ihack_icon_rgba(ihack_rgba);
        encode_rgba_both(ihack_rgba, &g_ihack_icon_tiled, nullptr);
    }
    if (g_logo_shm && g_picture.size() >= 32 && g_default_linear.size() == kTexBytes) {
        memcpy(g_logo_shm->boot_sig, g_picture.data(), 32);
        memcpy(g_logo_shm->linear_bc7, g_default_linear.data(), kTexBytes);
        MemoryBarrier();
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_logo_shm->seq));
    }
    load_custom_wallpapers();
    bool hooked = false;
    // DirectStorage is set up early; give it a minute in case the plugin starts first.
    for (int tries = 0; !g_stop.load(); ++tries) {
        error = install_hooks();
        if (error.empty()) {
            g_log("logo: your picture is ready (%zu bytes); the game will get it when it loads the logo", g_picture.size());
            hooked = true;
            break;
        }
        if (tries >= 90) break;
        sleep_for(0.5);
    }
    if (!hooked && !g_stop.load()) g_log("logo: %s; Custom shows default icon", error.c_str());
    while (!g_stop.load()) {
        sleep_for(0.6);
        if (!g_stop.load()) {
            try_install_d3d12x_srv_hook();
            {
                std::lock_guard<std::mutex> lk(g_live_mip_mu);
                const int lslot = g_logo_ds_slot.load(std::memory_order_acquire) & 1;
                push_live_mip_texture_locked(g_live_logo_mip, g_logo_ds_buf[lslot], kTexBytes, true);
                const bool in_set_ui = g_in_settings_ui.load(std::memory_order_acquire);
                if (!in_set_ui) {
                    const int bslot = g_bg_ds_slot.load(std::memory_order_acquire) & 1;
                    push_live_mip_texture_locked(g_live_bg_mip, g_bg_ds_buf[bslot], kTex128Bytes, true);
                    const int bbslot = g_bg_bot_ds_slot.load(std::memory_order_acquire) & 1;
                    push_live_mip_texture_locked(g_live_bg_bot_mip, g_bg_bot_ds_buf[bbslot], kTex128Bytes, true);
                }
                for (int r = 0; r < 6; ++r) {
                    if (!in_set_ui && g_list_row_hash[r] != 0 && g_list_row_tiled[r].size() == kTex128Bytes) {
                        if (push_live_mip_texture_locked(g_live_list_mip[r], g_list_row_tiled[r].data(), kTex128Bytes, g_list_row_live[r])) {
                            g_list_row_live[r] = true;
                            g_list_row_ready_live[r].store(true, std::memory_order_release);
                        }
                    }
                }
                if (in_set_ui) {
                    for (int c = 0; c < 6; ++c) {
                        if (!g_wp_card_key[c].empty() && g_wp_card_tiled[c].size() == kTex128Bytes) {
                            if (push_live_mip_texture_locked(wp_card_top_mip(c), g_wp_card_tiled[c].data(), kTex128Bytes, g_wp_card_live[c])) {
                                g_wp_card_live[c] = true;
                            }
                        }
                        if (!g_wp_card_key[c].empty() && g_wp_card_bot_tiled[c].size() == kTex128Bytes) {
                            if (push_live_mip_texture_locked(wp_card_bot_mip(c), g_wp_card_bot_tiled[c].data(), kTex128Bytes, g_wp_card_bot_live[c])) {
                                g_wp_card_bot_live[c] = true;
                            }
                        }
                    }
                }
            }
            if (g_wp_override_on.load(std::memory_order_acquire)) {
                const int wslot = g_ds_wp_slot.load(std::memory_order_acquire);
                if (wslot == 0 || wslot == 1) {
                    refresh_live_wp_gpu(g_ds_wp_bc7_4kb[wslot], true);
                }
            }
            tick_wallpaper_watcher();
        }
    }
}

} // namespace

bool custom_logo_start_early(LogFn log)
{
    if (g_thread.joinable()) return false;
    g_log = log;
    g_stop = false;
    g_thread = std::thread(worker, std::wstring());
    return true;
}

void round_corners_rgba(std::vector<uint8_t>& rgba, float radius)
{
    apply_round_corners(rgba, radius);
}

std::mutex g_art_pub_mu;

void custom_logo_update_thumb_rgba64(const uint8_t* rgba64)
{
    if (!rgba64) return;
    std::vector<uint8_t> rgba(size_t(kSize) * kSize * 4);
    for (int y = 0; y < kSize; ++y) {
        const int sy = (y * 64) / kSize;
        for (int x = 0; x < kSize; ++x) {
            const int sx = (x * 64) / kSize;
            const size_t src = (size_t(sy) * 64 + size_t(sx)) * 4;
            const size_t dst = (size_t(y) * kSize + size_t(x)) * 4;
            rgba[dst + 0] = rgba64[src + 0];
            rgba[dst + 1] = rgba64[src + 1];
            rgba[dst + 2] = rgba64[src + 2];
            rgba[dst + 3] = 255;
        }
    }
    round_corners_rgba(rgba, 32.0f);
    std::vector<uint8_t> tiled, lin;
    encode_rgba_both(rgba, &tiled, &lin);
    std::lock_guard<std::mutex> lk(g_art_pub_mu);
    g_has_track_art.store(true, std::memory_order_release);
    publish_shm_art(lin, &rgba, &tiled);
}

void list_thumb_worker()
{
    while (!g_list_thumb_quit.load(std::memory_order_acquire) && !g_stop.load(std::memory_order_acquire)) {
        int work_row = -1;
        uint64_t work_hash = 0;
        int work_side = 0;
        std::vector<uint8_t> work_rgba;
        {
            std::unique_lock<std::mutex> qlk(g_list_thumb_q_mu);
            g_list_thumb_cv.wait_for(qlk, std::chrono::milliseconds(120), [&]() {
                if (g_list_thumb_quit.load(std::memory_order_relaxed) || g_stop.load(std::memory_order_relaxed)) return true;
                for (int r = 0; r < 6; ++r) {
                    if (g_list_row_pending[r].dirty) return true;
                }
                return false;
            });
            if (g_list_thumb_quit.load(std::memory_order_relaxed) || g_stop.load(std::memory_order_relaxed)) break;
            for (int r = 0; r < 6; ++r) {
                if (g_list_row_pending[r].dirty) {
                    work_row = r;
                    work_hash = g_list_row_pending[r].want_hash;
                    work_side = g_list_row_pending[r].side_px;
                    work_rgba = g_list_row_pending[r].rgba;
                    g_list_row_pending[r].dirty = false;
                    break;
                }
            }
        }
        if (work_row < 0 || work_hash == 0 || work_rgba.empty()) {
            // Periodically retry pushing any already-encoded row whose grcTexture slot became resident after View 4 opened
            std::lock_guard<std::mutex> lk(g_live_mip_mu);
            for (int r = 0; r < 6; ++r) {
                if (g_list_row_hash[r] != 0 && !g_list_row_live[r] && g_list_row_tiled[r].size() == kTex128Bytes) {
                    if (push_live_mip_texture_locked(g_live_list_mip[r], g_list_row_tiled[r].data(), kTex128Bytes, false)) {
                        g_list_row_live[r] = true;
                        g_list_row_ready_hash[r].store(g_list_row_hash[r], std::memory_order_release);
                        g_list_row_ready_live[r].store(true, std::memory_order_release);
                    }
                }
            }
            continue;
        }

        std::vector<uint8_t> rgba128;
        if (work_side == 128) {
            rgba128 = std::move(work_rgba);
        } else {
            scale_rgba_bilinear(work_rgba.data(), work_side, work_side, kIcon128, kIcon128, rgba128);
        }
        const float r = 22.0f;
        const float center = float(kIcon128 - 1) * 0.5f;
        const float lim = center - r;
        for (int y = 0; y < kIcon128; ++y) {
            const float dy = std::max(0.0f, std::fabs(float(y) - center) - lim);
            for (int x = 0; x < kIcon128; ++x) {
                const float dx = std::max(0.0f, std::fabs(float(x) - center) - lim);
                const float dist = std::sqrt(dx * dx + dy * dy);
                const float cov = std::clamp((r - dist) / 1.25f + 0.5f, 0.0f, 1.0f);
                uint8_t& a = rgba128[(size_t(y) * kIcon128 + x) * 4 + 3];
                a = static_cast<uint8_t>(std::nearbyint(255.0f * cov));
            }
        }
        std::vector<uint8_t> tiled128;
        encode_rgba_128_tiled(rgba128, tiled128);

        std::lock_guard<std::mutex> lk(g_live_mip_mu);
        g_list_row_tiled[work_row] = std::move(tiled128);
        g_list_row_hash[work_row] = work_hash;
        const bool ok = push_live_mip_texture_locked(
            g_live_list_mip[work_row], g_list_row_tiled[work_row].data(), kTex128Bytes, false);
        g_list_row_live[work_row] = ok;
        g_list_row_ready_hash[work_row].store(work_hash, std::memory_order_release);
        g_list_row_ready_live[work_row].store(ok, std::memory_order_release);
    }
}

void ensure_list_thumb_worker()
{
    bool expected = false;
    if (g_list_thumb_started.compare_exchange_strong(expected, true)) {
        g_list_thumb_quit.store(false, std::memory_order_release);
        g_list_thumb_thread = std::thread(list_thumb_worker);
    }
}

bool custom_logo_update_list_row_thumb(int row_idx, const uint8_t* rgba_src, int side_px)
{
    if (row_idx < 0 || row_idx >= 6 || !rgba_src || (side_px != 64 && side_px != 128)) return false;
    const size_t src_bytes = size_t(side_px) * size_t(side_px) * 4u;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < src_bytes; i += 4) {
        uint32_t w = 0;
        std::memcpy(&w, rgba_src + i, 4);
        h ^= w;
        h *= 1099511628211ULL;
    }
    if (h == 0) h = 1ULL;

    if (g_list_row_ready_hash[row_idx].load(std::memory_order_acquire) == h &&
        g_list_row_ready_live[row_idx].load(std::memory_order_acquire)) {
        return true;
    }

    ensure_list_thumb_worker();
    bool need_wake = false;
    {
        std::lock_guard<std::mutex> qlk(g_list_thumb_q_mu);
        auto& pend = g_list_row_pending[row_idx];
        if (pend.want_hash != h) {
            pend.want_hash = h;
            pend.side_px = side_px;
            pend.rgba.assign(rgba_src, rgba_src + src_bytes);
            pend.dirty = true;
            need_wake = true;
        }
    }
    if (need_wake) g_list_thumb_cv.notify_one();
    return g_list_row_ready_hash[row_idx].load(std::memory_order_acquire) == h &&
           g_list_row_ready_live[row_idx].load(std::memory_order_acquire);
}

void custom_logo_clear_list_row_thumbs()
{
    {
        std::lock_guard<std::mutex> qlk(g_list_thumb_q_mu);
        for (int i = 0; i < 6; ++i) {
            g_list_row_pending[i].want_hash = 0;
            g_list_row_pending[i].dirty = false;
        }
    }
    std::lock_guard<std::mutex> lk(g_live_mip_mu);
    for (int i = 0; i < 6; ++i) {
        g_list_row_hash[i] = 0;
        g_list_row_ready_hash[i].store(0, std::memory_order_release);
        g_list_row_ready_live[i].store(false, std::memory_order_release);
    }
}

bool custom_logo_update_image_bytes(const uint8_t* data, size_t len, bool reject_monochrome_placeholder)
{
    std::vector<uint8_t> rgba;
    if (!decode_memory_rgba(data, len, rgba)) return false;
    if (reject_monochrome_placeholder && len < 7500 && rgba.size() == size_t(kSize) * kSize * 4) {
        // Reject tiny low-chroma dark-grey GSMTC placeholder icons (e.g. AppleMusicWin's 3390-byte music-note PNG)
        // so update_wheel_artwork falls through to iTunes/Deezer/YouTube real 300x300 cover art!
        int samples = 0, chromatic = 0;
        uint64_t sum_luma = 0;
        for (int y = 40; y < kSize - 40; y += 4) {
            for (int x = 40; x < kSize - 40; x += 4) {
                const uint8_t* c = &rgba[(size_t(y) * kSize + size_t(x)) * 4];
                const int mx = std::max({int(c[0]), int(c[1]), int(c[2])});
                const int mn = std::min({int(c[0]), int(c[1]), int(c[2])});
                if (mx - mn >= 18) ++chromatic;
                sum_luma += uint64_t(c[0] * 3 + c[1] * 6 + c[2]) / 10u;
                ++samples;
            }
        }
        const uint64_t avg_luma = samples > 0 ? (sum_luma / uint64_t(samples)) : 128u;
        if (samples > 0 && chromatic * 25 < samples && avg_luma >= 14u && avg_luma <= 125u) {
            return false;
        }
    }
    round_corners_rgba(rgba, 32.0f); // matches 14px radius on 112x112 widget art
    std::vector<uint8_t> tiled, lin;
    encode_rgba_both(rgba, &tiled, &lin);
    std::lock_guard<std::mutex> lk(g_art_pub_mu);
    g_has_track_art.store(true, std::memory_order_release);
    publish_shm_art(lin, &rgba, &tiled);
    return true;
}

bool custom_logo_decode_rgba_mem(const uint8_t* data, size_t len, int w, int h, std::vector<uint8_t>& out_rgba)
{
    std::string err;
    return data && len > 0 && load_rgba_scaled_mem(data, len, w, h, true, out_rgba, err);
}

void custom_logo_reset_default_for_source(int src_kind)
{
    std::lock_guard<std::mutex> lk(g_art_pub_mu);
    g_cur_idle_src_kind.store(src_kind, std::memory_order_release);
    g_has_track_art.store(false, std::memory_order_release);
    if (src_kind == 1) {
        g_ambient_rgb_packed.store(28u  | (128u << 8) | (66u << 16), std::memory_order_release);
        g_ambient_mid_packed.store(22u  | ( 98u << 8) | (54u << 16), std::memory_order_release);
        g_ambient_bot_packed.store(14u  | ( 40u << 8) | (28u << 16), std::memory_order_release);
        if (g_spotify_linear.size() != kTexBytes) {
            build_spotify_rgba(g_spotify_rgba);
            encode_rgba_both(g_spotify_rgba, nullptr, &g_spotify_linear);
        }
        publish_shm_art(g_spotify_linear, &g_spotify_rgba);
        return;
    }
    if (src_kind == 2) {
        g_ambient_rgb_packed.store(176u | (38u << 8) | (74u << 16), std::memory_order_release);
        g_ambient_mid_packed.store(142u | (34u << 8) | (70u << 16), std::memory_order_release);
        g_ambient_bot_packed.store( 56u | (18u << 8) | (34u << 16), std::memory_order_release);
        if (g_apple_linear.size() != kTexBytes) {
            build_apple_music_rgba(g_apple_rgba);
            encode_rgba_both(g_apple_rgba, nullptr, &g_apple_linear);
        }
        publish_shm_art(g_apple_linear, &g_apple_rgba);
        return;
    }
    if (src_kind == 3) {
        g_ambient_rgb_packed.store(188u | (76u << 8) | (18u << 16), std::memory_order_release);
        g_ambient_mid_packed.store(148u | (52u << 8) | (18u << 16), std::memory_order_release);
        g_ambient_bot_packed.store( 56u | (22u << 8) | (16u << 16), std::memory_order_release);
        if (g_soundcloud_linear.size() != kTexBytes) {
            build_soundcloud_rgba(g_soundcloud_rgba);
            encode_rgba_both(g_soundcloud_rgba, nullptr, &g_soundcloud_linear);
        }
        publish_shm_art(g_soundcloud_linear, &g_soundcloud_rgba);
        return;
    }
    g_ambient_rgb_packed.store(178u | (82u << 8) | (42u << 16), std::memory_order_release);
    g_ambient_mid_packed.store(148u | (52u << 8) | (52u << 16), std::memory_order_release);
    g_ambient_bot_packed.store( 52u | (22u << 8) | (26u << 16), std::memory_order_release);
    if (g_default_linear.size() != kTexBytes) {
        std::vector<uint8_t> def_rgba;
        build_default_rgba(def_rgba);
        encode_rgba_both(def_rgba, nullptr, &g_default_linear);
    }
    static std::vector<uint8_t> g_default_rgba;
    if (g_default_rgba.size() != size_t(kSize) * kSize * 4) {
        build_default_rgba(g_default_rgba);
    }
    publish_shm_art(g_default_linear, &g_default_rgba);
    // Keep exact multi-toned Local Music icon palette (rose-magenta -> coral -> sunset red) when idle on Local Music
    g_ambient_rgb_packed.store(164u | (34u << 8) | (84u << 16), std::memory_order_release);
    g_ambient_mid_packed.store(140u | (40u << 8) | (58u << 16), std::memory_order_release);
    g_ambient_bot_packed.store(78u  | (24u << 8) | (30u << 16), std::memory_order_release);
}

void custom_logo_reset_default()
{
    custom_logo_reset_default_for_source(0);
}

void custom_logo_stop_early()
{
    custom_logo_stop();
    if (g_logo_shm) { UnmapViewOfFile(g_logo_shm); g_logo_shm = nullptr; }
    if (g_logo_map) { CloseHandle(g_logo_map); g_logo_map = nullptr; }
    if (g_art_shm) { UnmapViewOfFile(g_art_shm); g_art_shm = nullptr; }
    if (g_art_map) { CloseHandle(g_art_map); g_art_map = nullptr; }
    if (g_wp_list_shm) { UnmapViewOfFile(g_wp_list_shm); g_wp_list_shm = nullptr; }
    if (g_wp_list_map) { CloseHandle(g_wp_list_map); g_wp_list_map = nullptr; }
    if (g_wp_shm) { UnmapViewOfFile(g_wp_shm); g_wp_shm = nullptr; }
    if (g_wp_map) { CloseHandle(g_wp_map); g_wp_map = nullptr; }
}

std::vector<uint8_t> custom_logo_encode(const std::wstring& image_path, std::string& error)
{
    std::vector<uint8_t> rgba;
    if (!load_rgba(image_path, rgba, error)) return {};
    std::vector<uint8_t> tiled(kTexBytes);
    int px[16][4];
    for (int by = 0; by < kBlocks; ++by)
        for (int bx = 0; bx < kBlocks; ++bx) {
            for (int i = 0; i < 16; ++i) {
                const uint8_t* s = &rgba[(size_t(by * 4 + i / 4) * kSize + bx * 4 + i % 4) * 4];
                for (int c = 0; c < 4; ++c) px[i][c] = s[c];
            }
            encode_block(px, &tiled[tiled_offset(bx, by)]);
        }
    return tiled;
}

bool custom_logo_start(LogFn log, const std::wstring& image_path)
{
    if (g_thread.joinable()) return false;
    g_log = log;
    g_stop = false;
    g_thread = std::thread(worker, image_path);
    return true;
}

void custom_logo_stop()
{
    g_stop = true;
    g_list_thumb_quit.store(true, std::memory_order_release);
    g_list_thumb_cv.notify_all();
    if (g_list_thumb_thread.joinable()) g_list_thumb_thread.join();
    g_list_thumb_started.store(false, std::memory_order_release);
    if (g_thread.joinable()) g_thread.join();
    remove_hooks();
}

size_t custom_logo_wp_count()
{
    if (!g_wp_ready.load(std::memory_order_acquire)) return 0;
    return g_wp_count.load(std::memory_order_acquire);
}

bool custom_logo_wp_name_copy(size_t slot, char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    if (!g_wp_ready.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(g_wp_state_mu);
    if (slot >= g_wp_count.load(std::memory_order_acquire)) return false;
    if (!rbf_phone_in_wp_screen()) {
        std::string active_disp;
        if (!g_active_custom_wp_label.empty()) {
            active_disp = g_active_custom_wp_label;
        } else if (!g_active_gallery_name.empty()) {
            active_disp = g_active_gallery_name;
            for (const auto& gp : g_all_gallery) {
                if (_stricmp(gp.basename.c_str(), g_active_gallery_name.c_str()) == 0 && !gp.label.empty()) {
                    active_disp = gp.label;
                    break;
                }
            }
        } else if (g_active_stock_key.rfind("STOCK:", 0) == 0) {
            const size_t sidx = size_t(std::strtoul(g_active_stock_key.c_str() + 6, nullptr, 10));
            if (sidx < kMaxWpSlots) active_disp = kNativeStockNames[sidx];
        }
        if (!active_disp.empty()) {
            const size_t n = std::min(cap - 1, active_disp.size());
            std::memcpy(out, active_disp.data(), n);
            out[n] = '\0';
            return true;
        }
    }
    const std::string& nm = g_wp_entries[slot].filename;
    if (nm.empty()) return false;
    const size_t n = std::min(cap - 1, nm.size());
    std::memcpy(out, nm.data(), n);
    out[n] = '\0';
    return true;
}

const char* custom_logo_wp_name(size_t slot)
{
    if (!g_wp_ready.load(std::memory_order_acquire)) return nullptr;
    if (slot >= g_wp_count.load(std::memory_order_acquire)) return nullptr;
    return g_wp_entries[slot].filename.empty() ? nullptr : g_wp_entries[slot].filename.c_str();
}

void custom_logo_diag_wp_window(unsigned ms)
{
    g_ds_diag_until.store(ms ? (GetTickCount64() + ms) : 0ULL, std::memory_order_release);
}

void custom_logo_set_wp_screen_mode(int mode)
{
    const bool open = (mode != 0);
    g_wp_screen_until.store(open ? (GetTickCount64() + 15000ULL) : 0ULL, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_wp_state_mu);
    ensure_wp_shm();
    if (g_wp_shm) {
        g_wp_shm->wp_screen_open = open ? uint32_t(mode) : 0u;
        g_wp_shm->keep_page_textures = 0u;
        g_wp_shm->page_active = 0u;
        g_wp_shm->page_slot_mask = 0u;
    }
    if (g_wp_list_shm) {
        if (open) publish_wp_list_shm_locked();
        g_wp_list_shm->wp_open = open ? uint32_t(mode) : 0u;
        MemoryBarrier();
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_list_shm->seq));
    }
}

void custom_logo_set_wp_screen(bool open)
{
    custom_logo_set_wp_screen_mode(open ? 1 : 0);
}

void custom_logo_set_settings_open(bool open)
{
    const bool was_open = g_in_settings_ui.exchange(open, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        ensure_wp_shm();
        if (g_wp_shm) {
            // Never restore or overwrite homescreen textures while Settings main is open
            g_wp_shm->keep_page_textures = 0u;
            MemoryBarrier();
        }
    }
    if (was_open && !open) {
        // Restore iMedia smooth background pair & invalidate View 4 list mips when leaving Settings
        std::lock_guard<std::mutex> mlk(g_live_mip_mu);
        for (int c = 0; c < 6; ++c) {
            g_wp_card_live[c] = false;
            g_wp_card_bot_live[c] = false;
            g_list_row_hash[c] = 0;
            g_list_row_live[c] = false;
            g_list_row_ready_live[c].store(false, std::memory_order_release);
        }
        const int bslot = g_bg_ds_slot.load(std::memory_order_acquire) & 1;
        push_live_mip_texture_locked(g_live_bg_mip, g_bg_ds_buf[bslot], kTex128Bytes, false);
        const int bbslot = g_bg_bot_ds_slot.load(std::memory_order_acquire) & 1;
        push_live_mip_texture_locked(g_live_bg_bot_mip, g_bg_bot_ds_buf[bbslot], kTex128Bytes, false);
    }
}

void custom_logo_wp_page_step(int /*delta*/) {}

bool custom_logo_select_wp_slot(int wp_idx)
{
    const std::wstring mod_dir = get_mod_dir();
    std::wstring sel_path;
    std::string sel_base, sel_lbl;
    bool is_gal = false;
    bool has_src = false;
    {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        const size_t nwp = g_wp_count.load(std::memory_order_acquire);
        if (wp_idx >= 0 && size_t(wp_idx) < nwp) {
            const auto& e = g_wp_entries[wp_idx];
            if (!e.source_path.empty()) {
                has_src = true;
                is_gal = e.is_gallery && !e.ga_basename.empty();
                sel_path = e.source_path;
                sel_base = e.ga_basename;
                sel_lbl = e.filename;
            }
        }
    }
    if (!has_src || mod_dir.empty()) return false;

    std::vector<uint8_t> rgba;
    std::string lbl, err;
    if (is_gal) {
        std::vector<uint8_t> jpeg;
        uint64_t creat = 0;
        if (!extract_ga_jpeg(sel_path, jpeg, creat, lbl) ||
            !load_rgba_scaled_mem(jpeg.data(), jpeg.size(), kWpW, kWpH, true, rgba, err)) {
            return false;
        }
    } else {
        if (!load_rgba_scaled(sel_path, kWpW, kWpH, true, rgba, err)) {
            return false;
        }
        const size_t sl = sel_path.find_last_of(L"\\/");
        lbl = wide_to_utf8(sl == std::wstring::npos ? sel_path : sel_path.substr(sl + 1));
    }
    {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        ensure_wp_shm();
        if (g_wp_shm) g_wp_shm->home_slot_override = int32_t(wp_idx);
        if (is_gal) {
            g_active_gallery_path = sel_path;
            g_active_gallery_name = sel_base;
            g_active_custom_wp_label.clear();
            write_saved_gallery_name(mod_dir, sel_base);
        } else {
            g_active_gallery_path.clear();
            g_active_gallery_name.clear();
            g_active_custom_wp_label = lbl;
            write_saved_gallery_name(mod_dir, std::string("WP:") + lbl);
        }
        publish_wp_override(rgba);
    }
    queue_wp_notify("Wallpaper set: " + (lbl.empty() ? sel_lbl : lbl));
    if (g_log) g_log("logo: selected wallpaper slot #%d -> %s", wp_idx, (is_gal ? sel_base : lbl).c_str());
    return true;
}

void custom_logo_set_native_wp_slot(int wp_idx)
{
    std::lock_guard<std::mutex> lk(g_wp_state_mu);
    if (wp_idx >= 0) g_native_selected_wp_slot = wp_idx;
}

int custom_logo_active_slot_on_current_page(int native_sel)
{
    std::lock_guard<std::mutex> lk(g_wp_state_mu);
    if (g_wp_pages.empty()) return native_sel;
    const size_t pg_idx = (g_wp_page < g_wp_pages.size()) ? g_wp_page : 0;
    const auto& pg = g_wp_pages[pg_idx];
    const bool has_override = !g_active_gallery_name.empty() || !g_active_custom_wp_label.empty();
    if (!has_override) {
        if (!pg.is_native_stock) return -1;
        return (g_native_selected_wp_slot >= 0) ? g_native_selected_wp_slot : native_sel;
    }
    if (pg.is_native_stock) return -1;
    for (size_t slot = 0; slot < pg.items.size(); ++slot) {
        const size_t idx = pg.items[slot];
        if (idx >= g_wp_catalog.size()) continue;
        const auto& item = g_wp_catalog[idx];
        if (!g_active_gallery_name.empty() && item.is_gallery &&
            _stricmp(item.basename.c_str(), g_active_gallery_name.c_str()) == 0) {
            return int(slot);
        }
        if (!g_active_custom_wp_label.empty() && !item.is_gallery &&
            _stricmp(item.label.c_str(), g_active_custom_wp_label.c_str()) == 0) {
            return int(slot);
        }
    }
    return -1;
}

uint32_t custom_logo_current_wp_page()
{
    std::lock_guard<std::mutex> lk(g_wp_state_mu);
    return uint32_t(g_wp_page);
}

void custom_logo_clear_gallery_override_on_native_select()
{
    const std::wstring mod_dir = get_mod_dir();
    if (mod_dir.empty()) return;
    std::lock_guard<std::mutex> lk(g_wp_state_mu);
    if (g_wp_shm) g_wp_shm->home_slot_override = -1;
    g_active_custom_wp_label.clear();
    if (g_wp_override_on.load(std::memory_order_acquire) || !g_active_gallery_path.empty() || !g_active_gallery_name.empty()) {
        g_active_gallery_path.clear();
        g_active_gallery_name.clear();
        g_wp_override_on.store(false, std::memory_order_release);
        if (g_wp_shm) g_wp_shm->override_on = 0;
        write_saved_gallery_name(mod_dir, "");
        if (g_log) g_log("logo: cleared gallery override after native Settings wallpaper pick");
    }
}

bool custom_logo_set_gallery_wallpaper(const char* ga_basename)
{
    const std::wstring mod_dir = get_mod_dir();
    if (mod_dir.empty()) return false;
    if (!ga_basename || !ga_basename[0] || _stricmp(ga_basename, "CLEAR") == 0) {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        g_active_gallery_path.clear();
        g_active_gallery_name.clear();
        g_active_custom_wp_label.clear();
        g_active_stock_key = "STOCK:0";
        g_wp_override_on.store(false, std::memory_order_release);
        if (g_wp_shm) {
            g_wp_shm->home_slot_override = -1;
            g_wp_shm->override_on = 0;
            MemoryBarrier();
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_shm->seq));
        }
        write_saved_gallery_name(mod_dir, "");
        publish_wp_list_shm_locked();
        queue_wp_notify("Cleared gallery wallpaper override");
        return true;
    }
    if (_strnicmp(ga_basename, "WP:", 3) == 0) {
        const std::string target_lbl = ga_basename + 3;
        std::wstring match_path;
        {
            std::lock_guard<std::mutex> lk(g_wp_state_mu);
            for (const auto& item : g_wp_catalog) {
                if (!item.is_gallery && _stricmp(item.label.c_str(), target_lbl.c_str()) == 0) {
                    match_path = item.path;
                    break;
                }
            }
        }
        std::vector<uint8_t> rgba;
        std::string err;
        if (match_path.empty() || !load_rgba_scaled(match_path, kWpW, kWpH, true, rgba, err)) return false;
        {
            std::lock_guard<std::mutex> lk(g_wp_state_mu);
            ensure_wp_shm();
            if (g_wp_shm) g_wp_shm->home_slot_override = -1;
            g_active_gallery_path.clear();
            g_active_gallery_name.clear();
            g_active_stock_key.clear();
            g_active_custom_wp_label = target_lbl;
            publish_wp_override(rgba);
            write_saved_gallery_name(mod_dir, std::string("WP:") + target_lbl);
            publish_wp_list_shm_locked();
        }
        if (g_log) g_log("logo: set file wallpaper %s", target_lbl.c_str());
        text_hook_refresh_wallpapers(true);
        return true;
    }
    if (_strnicmp(ga_basename, "STOCK:", 6) == 0) {
        const size_t sidx = size_t(std::strtoul(ga_basename + 6, nullptr, 10));
        if (sidx >= kMaxWpSlots) return false;
        std::vector<uint8_t> raw, rgba512;
        if (read_raw_stock_rgba(get_wp_cache_dir(mod_dir), sidx, raw)) {
            scale_rgba_bilinear(raw.data(), 256, 512, kWpW, kWpH, rgba512);
        } else {
            build_procedural_stock_swatch(sidx, kWpW, kWpH, rgba512);
        }
        {
            std::lock_guard<std::mutex> lk(g_wp_state_mu);
            ensure_wp_shm();
            if (g_wp_shm) g_wp_shm->home_slot_override = -1;
            g_active_gallery_path.clear();
            g_active_gallery_name.clear();
            g_active_custom_wp_label.clear();
            g_active_stock_key = std::string("STOCK:") + std::to_string(sidx);
            publish_wp_override(rgba512);
            write_saved_gallery_name(mod_dir, g_active_stock_key);
            publish_wp_list_shm_locked();
        }
        if (g_log) g_log("logo: set native stock wallpaper #%zu (%s)", sidx, kNativeStockNames[sidx]);
        text_hook_refresh_wallpapers(true);
        return true;
    }
    if (_stricmp(ga_basename, "RANDOM_APP") == 0) {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        g_active_gallery_path.clear();
        g_active_gallery_name.clear();
        g_active_stock_key.clear();
        write_saved_gallery_name(mod_dir, "");
        std::string picked;
        if (pick_random_app_wallpaper_locked(picked)) {
            g_active_custom_wp_label = picked;
            publish_wp_list_shm_locked();
            queue_wp_notify("Random wallpaper: " + picked);
            return true;
        }
        return false;
    }
    auto photos = scan_gallery_photos(mod_dir);
    const GalleryPhoto* hit = nullptr;
    if (_stricmp(ga_basename, "LATEST") == 0) {
        if (!photos.empty()) hit = &photos[0];
    } else {
        for (const auto& gp : photos) {
            if (_stricmp(gp.basename.c_str(), ga_basename) == 0) { hit = &gp; break; }
        }
    }
    if (!hit) return false;
    std::vector<uint8_t> jpeg, rgba;
    uint64_t creat = 0;
    std::string lbl, err;
    if (!extract_ga_jpeg(hit->path, jpeg, creat, lbl) ||
        !load_rgba_scaled_mem(jpeg.data(), jpeg.size(), kWpW, kWpH, true, rgba, err)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        ensure_wp_shm();
        if (g_wp_shm) g_wp_shm->home_slot_override = -1;
        g_active_gallery_path = hit->path;
        g_active_gallery_name = hit->basename;
        g_active_custom_wp_label.clear();
        g_active_stock_key.clear();
        publish_wp_override(rgba);
        write_saved_gallery_name(mod_dir, hit->basename);
        publish_wp_list_shm_locked();
    }
    queue_wp_notify("Wallpaper set: " + hit->label);
    if (g_log) g_log("logo: set gallery wallpaper %s (%s)", hit->basename.c_str(), hit->label.c_str());
    text_hook_refresh_wallpapers(true);
    return true;
}

bool custom_logo_delete_wallpaper(const char* key)
{
    const std::wstring mod_dir = get_mod_dir();
    if (mod_dir.empty() || !key || !key[0]) return false;
    if (_strnicmp(key, "STOCK:", 6) == 0) return false;

    bool deleted = false;
    bool was_active = false;
    std::string del_label = key;

    if (_strnicmp(key, "WP:", 3) == 0) {
        const std::string target_lbl = key + 3;
        std::wstring del_path;
        bool is_def = false;
        {
            std::lock_guard<std::mutex> lk(g_wp_state_mu);
            for (const auto& item : g_wp_catalog) {
                if (!item.is_gallery && _stricmp(item.label.c_str(), target_lbl.c_str()) == 0) {
                    del_path = item.path;
                    const size_t sl = del_path.find_last_of(L"\\/");
                    std::wstring fn = (sl == std::wstring::npos) ? del_path : del_path.substr(sl + 1);
                    is_def = is_default_wallpaper(fn);
                    break;
                }
            }
            was_active = (!_stricmp(g_active_custom_wp_label.c_str(), target_lbl.c_str()));
        }
        if (del_path.empty() || is_def) return false;
        if (DeleteFileW(del_path.c_str())) {
            deleted = true;
            del_label = target_lbl;
        }
    } else {
        std::vector<std::wstring> paths_to_del;
        std::string uid_suffix;
        {
            std::lock_guard<std::mutex> lk(g_wp_state_mu);
            for (const auto& gp : g_all_gallery) {
                if (_stricmp(gp.basename.c_str(), key) == 0) {
                    paths_to_del.push_back(gp.path);
                    del_label = gp.label;
                    const size_t us = gp.basename.find('_');
                    if (us != std::string::npos) uid_suffix = gp.basename.substr(us + 1);
                    break;
                }
            }
            was_active = (!_stricmp(g_active_gallery_name.c_str(), key));
        }
        if (paths_to_del.empty()) {
            for (const auto& gp : scan_gallery_photos(mod_dir)) {
                if (_stricmp(gp.basename.c_str(), key) == 0) {
                    paths_to_del.push_back(gp.path);
                    del_label = gp.label;
                    const size_t us = gp.basename.find('_');
                    if (us != std::string::npos) uid_suffix = gp.basename.substr(us + 1);
                    break;
                }
            }
        }
        const std::wstring w_key(key, key + std::strlen(key));
        const std::wstring w_suf(uid_suffix.begin(), uid_suffix.end());
        for (const auto& dir : find_gallery_storage_dirs(mod_dir)) {
            paths_to_del.push_back(dir + L"\\" + w_key);
            if (!w_suf.empty()) {
                paths_to_del.push_back(dir + L"\\GA8_" + w_suf);
                WIN32_FIND_DATAW fd{};
                HANDLE h = FindFirstFileW((dir + L"\\GA4*_" + w_suf).c_str(), &fd);
                if (h != INVALID_HANDLE_VALUE) {
                    do {
                        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                            paths_to_del.push_back(dir + L"\\" + fd.cFileName);
                        }
                    } while (FindNextFileW(h, &fd));
                    FindClose(h);
                }
            }
        }
        for (const auto& p : paths_to_del) {
            if (DeleteFileW(p.c_str())) deleted = true;
        }
    }
    if (!deleted) return false;

    if (was_active) {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        g_active_gallery_path.clear();
        g_active_gallery_name.clear();
        g_active_custom_wp_label.clear();
        g_active_stock_key = "STOCK:0";
        g_wp_override_on.store(false, std::memory_order_release);
        if (g_wp_shm) {
            g_wp_shm->home_slot_override = -1;
            g_wp_shm->override_on = 0;
            MemoryBarrier();
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_wp_shm->seq));
        }
        write_saved_gallery_name(mod_dir, "");
    }
    load_custom_wallpapers();
    if (was_active) {
        std::lock_guard<std::mutex> lk(g_wp_state_mu);
        std::string picked;
        if (pick_random_app_wallpaper_locked(picked)) {
            g_active_stock_key.clear();
            g_active_custom_wp_label = picked;
            write_saved_gallery_name(mod_dir, std::string("WP:") + picked);
            publish_wp_list_shm_locked();
        }
    }
    queue_wp_notify("Deleted: " + del_label);
    if (g_log) g_log("logo: deleted wallpaper %s", key);
    text_hook_refresh_wallpapers(true);
    return true;
}

bool custom_logo_poll_wp_notify(char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    std::lock_guard<std::mutex> lk(g_wp_notify_mu);
    if (g_wp_notify_msg.empty()) return false;
    size_t n = std::min(cap - 1, g_wp_notify_msg.size());
    std::memcpy(out, g_wp_notify_msg.data(), n);
    out[n] = '\0';
    g_wp_notify_msg.clear();
    return true;
}

void custom_logo_get_ambient_rgb(uint8_t& r, uint8_t& g, uint8_t& b)
{
    const uint32_t v = g_ambient_rgb_packed.load(std::memory_order_acquire);
    r = static_cast<uint8_t>(v & 0xFFu);
    g = static_cast<uint8_t>((v >> 8) & 0xFFu);
    b = static_cast<uint8_t>((v >> 16) & 0xFFu);
}

void custom_logo_get_ambient_multitone(uint8_t top[3], uint8_t mid[3], uint8_t bot[3], bool& has_track_art)
{
    has_track_art = g_has_track_art.load(std::memory_order_acquire);
    const uint32_t vt = g_ambient_rgb_packed.load(std::memory_order_acquire);
    const uint32_t vm = g_ambient_mid_packed.load(std::memory_order_acquire);
    const uint32_t vb = g_ambient_bot_packed.load(std::memory_order_acquire);
    top[0] = static_cast<uint8_t>(vt & 0xFFu);
    top[1] = static_cast<uint8_t>((vt >> 8) & 0xFFu);
    top[2] = static_cast<uint8_t>((vt >> 16) & 0xFFu);
    mid[0] = static_cast<uint8_t>(vm & 0xFFu);
    mid[1] = static_cast<uint8_t>((vm >> 8) & 0xFFu);
    mid[2] = static_cast<uint8_t>((vm >> 16) & 0xFFu);
    bot[0] = static_cast<uint8_t>(vb & 0xFFu);
    bot[1] = static_cast<uint8_t>((vb >> 8) & 0xFFu);
    bot[2] = static_cast<uint8_t>((vb >> 16) & 0xFFu);
}

struct WpNativeCatalogItem {
    uint8_t kind;      // 0 = Custom upload, 1 = Shared Gallery (GA4_*), 2 = Bundled Custom (wallpapers/), 3 = the game Stock
    bool    deletable; // true for user-added Custom uploads (kind==0) and Shared Gallery photos (kind==1)
    char    key[96];
    char    label[64];
};

uint32_t custom_logo_query_wp_catalog(WpNativeCatalogItem* out_items, size_t max_items,
                                      char* out_active_key, size_t active_cap, uint32_t* out_seq)
{
    std::lock_guard<std::mutex> lk(g_wp_state_mu);
    ensure_wp_list_shm();
    if (!g_wp_list_shm) {
        if (out_active_key && active_cap > 0) out_active_key[0] = '\0';
        if (out_seq) *out_seq = 0;
        return 0;
    }
    if (out_seq) *out_seq = g_wp_list_shm->seq;
    if (out_active_key && active_cap > 0) {
        std::snprintf(out_active_key, active_cap, "%s", g_wp_list_shm->active_key);
    }
    const uint32_t cnt = std::min<uint32_t>(g_wp_list_shm->count, uint32_t(kWpListMaxItems));
    if (!out_items || max_items == 0) return cnt;
    const uint32_t n = std::min<uint32_t>(cnt, uint32_t(max_items));
    for (uint32_t i = 0; i < n; ++i) {
        const auto& src = g_wp_list_shm->items[i];
        out_items[i].kind = src.kind;
        out_items[i].deletable = (src.kind == 0u || src.kind == 1u);
        std::snprintf(out_items[i].key, sizeof(out_items[i].key), "%s", src.key);
        std::snprintf(out_items[i].label, sizeof(out_items[i].label), "%s", src.label);
    }
    return n;
}

static void encode_wp_portrait_bc7_pair(const uint8_t* thumb_full, std::vector<uint8_t>& tiled_top, std::vector<uint8_t>& tiled_bot)
{
    // Crisp 12-texel (~36 px on screen at 3.000 px/texel) rounded outer corners across 128x204 portrait buffer
    const float r = 12.0f;
    const float cx = float(kWpThumbW - 1) * 0.5f;
    const float cy = float(kWpThumbH - 1) * 0.5f;
    const float lim_x = cx - r;
    const float lim_y = cy - r;
    auto corner_alpha = [&](int x, int y) -> float {
        const float dx = std::max(0.0f, std::fabs(float(x) - cx) - lim_x);
        const float dy = std::max(0.0f, std::fabs(float(y) - cy) - lim_y);
        const float dist = std::sqrt(dx * dx + dy * dy);
        return std::clamp((r - dist) / 1.20f + 0.5f, 0.0f, 1.0f);
    };

    // Top 128x128 tile = rows [0..127], fading out over rows [108..127] underneath opaque Bottom tile
    std::vector<uint8_t> top128(size_t(kIcon128) * kIcon128 * 4, 0);
    for (int y = 0; y < kIcon128; ++y) {
        float seam_a = 1.0f;
        if (y >= 108) {
            const float u = std::clamp(float(y - 108) / 19.0f, 0.0f, 1.0f);
            seam_a = 1.0f - (u * u * (3.0f - 2.0f * u));
        }
        for (int x = 0; x < kIcon128; ++x) {
            const size_t si = (size_t(y) * kWpThumbW + x) * 4;
            const size_t di = (size_t(y) * kIcon128 + x) * 4;
            top128[di + 0] = thumb_full[si + 0];
            top128[di + 1] = thumb_full[si + 1];
            top128[di + 2] = thumb_full[si + 2];
            top128[di + 3] = static_cast<uint8_t>(std::nearbyint(255.0f * corner_alpha(x, y) * seam_a));
        }
    }

    // Bottom 128x128 tile = rows [76..203] (exact 76 * 3.000 = 228 px offset!), feathering in over rows [76..95]
    std::vector<uint8_t> bot128(size_t(kIcon128) * kIcon128 * 4, 0);
    for (int by = 0; by < kIcon128; ++by) {
        const int sy = by + 76;
        float seam_a = 1.0f;
        if (by <= 19) {
            const float u = std::clamp(float(by) / 19.0f, 0.0f, 1.0f);
            seam_a = u * u * (3.0f - 2.0f * u);
        }
        for (int x = 0; x < kIcon128; ++x) {
            const size_t si = (size_t(sy) * kWpThumbW + x) * 4;
            const size_t di = (size_t(by) * kIcon128 + x) * 4;
            bot128[di + 0] = thumb_full[si + 0];
            bot128[di + 1] = thumb_full[si + 1];
            bot128[di + 2] = thumb_full[si + 2];
            bot128[di + 3] = static_cast<uint8_t>(std::nearbyint(255.0f * corner_alpha(x, sy) * seam_a));
        }
    }

    encode_rgba_128_tiled(top128, tiled_top);
    encode_rgba_128_tiled(bot128, tiled_bot);
}

void custom_logo_push_wp_page_thumbs(const char* const keys[6], uint32_t catalog_seq)
{
    if (!keys) return;
    g_in_settings_ui.store(true, std::memory_order_release);

    // Kick off a one-time background BC7 pre-warmer whenever catalog_seq changes so fast continuous scrolling is 0.02 ms memcpy!
    static std::atomic<uint32_t> s_prewarm_seq{0};
    if (catalog_seq != 0 && s_prewarm_seq.load(std::memory_order_relaxed) != catalog_seq) {
        uint32_t prev_s = s_prewarm_seq.exchange(catalog_seq, std::memory_order_acq_rel);
        if (prev_s != catalog_seq) {
            std::thread([catalog_seq]() {
                struct RawJob { std::string key; std::vector<uint8_t> rgba; };
                std::vector<RawJob> jobs;
                {
                    std::lock_guard<std::mutex> lk(g_wp_state_mu);
                    if (g_wp_list_shm) {
                        const uint32_t cnt = std::min<uint32_t>(g_wp_list_shm->count, uint32_t(kWpListMaxItems));
                        jobs.reserve(cnt);
                        for (uint32_t i = 0; i < cnt; ++i) {
                            const auto& it = g_wp_list_shm->items[i];
                            if (it.has_thumb && it.key[0]) {
                                jobs.push_back({it.key, std::vector<uint8_t>(it.thumb_rgba, it.thumb_rgba + kWpThumbBytes)});
                            }
                        }
                    }
                }
                for (const auto& jb : jobs) {
                    if (g_stop.load(std::memory_order_relaxed) ||
                        s_prewarm_seq.load(std::memory_order_acquire) != catalog_seq) {
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> clk(g_wp_bc7_cache_mu);
                        auto it = g_wp_bc7_cache.find(jb.key);
                        if (it != g_wp_bc7_cache.end() && it->second.seq == catalog_seq &&
                            it->second.top128.size() == kTex128Bytes && it->second.bot128.size() == kTex128Bytes) {
                            continue;
                        }
                    }
                    std::vector<uint8_t> tt, tb;
                    encode_wp_portrait_bc7_pair(jb.rgba.data(), tt, tb);
                    std::lock_guard<std::mutex> clk(g_wp_bc7_cache_mu);
                    g_wp_bc7_cache[jb.key] = CachedWpBc7Tiles{catalog_seq, std::move(tt), std::move(tb)};
                }
            }).detach();
        }
    }

    static uint32_t s_seen_seq[6]{};
    for (int slot = 0; slot < 6; ++slot) {
        const char* want_k = keys[slot];
        if (!want_k || !want_k[0]) {
            std::lock_guard<std::mutex> mlk(g_live_mip_mu);
            g_wp_card_key[slot].clear();
            g_wp_card_live[slot] = false;
            g_wp_card_bot_live[slot] = false;
            continue;
        }
        bool already_encoded = false;
        bool already_live = false;
        {
            std::lock_guard<std::mutex> mlk(g_live_mip_mu);
            already_encoded = (g_wp_card_key[slot] == want_k && s_seen_seq[slot] == catalog_seq &&
                               g_wp_card_tiled[slot].size() == kTex128Bytes &&
                               g_wp_card_bot_tiled[slot].size() == kTex128Bytes);
            already_live = already_encoded && g_wp_card_live[slot] && g_wp_card_bot_live[slot];
        }
        if (already_live) continue;

        if (already_encoded) {
            std::lock_guard<std::mutex> mlk(g_live_mip_mu);
            if (slot < 6) {
                g_list_row_hash[slot] = 0;
                g_list_row_live[slot] = false;
                g_list_row_ready_live[slot].store(false, std::memory_order_release);
            }
            if (push_live_mip_texture_locked(wp_card_top_mip(slot), g_wp_card_tiled[slot].data(), kTex128Bytes, false)) {
                g_wp_card_live[slot] = true;
            }
            if (push_live_mip_texture_locked(wp_card_bot_mip(slot), g_wp_card_bot_tiled[slot].data(), kTex128Bytes, false)) {
                g_wp_card_bot_live[slot] = true;
            }
            continue;
        }

        std::vector<uint8_t> tiled_top, tiled_bot;
        {
            std::lock_guard<std::mutex> clk(g_wp_bc7_cache_mu);
            auto cit = g_wp_bc7_cache.find(want_k);
            if (cit != g_wp_bc7_cache.end() && cit->second.seq == catalog_seq &&
                cit->second.top128.size() == kTex128Bytes && cit->second.bot128.size() == kTex128Bytes) {
                tiled_top = cit->second.top128;
                tiled_bot = cit->second.bot128;
            }
        }
        if (tiled_top.size() != kTex128Bytes || tiled_bot.size() != kTex128Bytes) {
            std::vector<uint8_t> thumb_full;
            {
                std::lock_guard<std::mutex> lk(g_wp_state_mu);
                if (g_wp_list_shm) {
                    const uint32_t cnt = std::min<uint32_t>(g_wp_list_shm->count, uint32_t(kWpListMaxItems));
                    for (uint32_t i = 0; i < cnt; ++i) {
                        const auto& it = g_wp_list_shm->items[i];
                        if (it.has_thumb && _stricmp(it.key, want_k) == 0) {
                            thumb_full.assign(it.thumb_rgba, it.thumb_rgba + kWpThumbBytes);
                            break;
                        }
                    }
                }
            }
            if (thumb_full.size() != kWpThumbBytes) continue;
            encode_wp_portrait_bc7_pair(thumb_full.data(), tiled_top, tiled_bot);
            std::lock_guard<std::mutex> clk(g_wp_bc7_cache_mu);
            g_wp_bc7_cache[want_k] = CachedWpBc7Tiles{catalog_seq, tiled_top, tiled_bot};
        }

        std::lock_guard<std::mutex> mlk(g_live_mip_mu);
        if (slot < 6) {
            g_list_row_hash[slot] = 0;
            g_list_row_live[slot] = false;
            g_list_row_ready_live[slot].store(false, std::memory_order_release);
        }
        g_wp_card_key[slot] = want_k;
        s_seen_seq[slot] = catalog_seq;
        g_wp_card_tiled[slot] = std::move(tiled_top);
        g_wp_card_bot_tiled[slot] = std::move(tiled_bot);
        g_wp_card_live[slot] = push_live_mip_texture_locked(
            wp_card_top_mip(slot), g_wp_card_tiled[slot].data(), kTex128Bytes, false);
        g_wp_card_bot_live[slot] = push_live_mip_texture_locked(
            wp_card_bot_mip(slot), g_wp_card_bot_tiled[slot].data(), kTex128Bytes, false);
    }
}

bool custom_logo_get_imedia_icon_rgba(std::vector<uint8_t>& out, uint32_t& out_w, uint32_t& out_h) {
    // Decode kIMediaIconLinearBc7 (256x256, 64x64 BC7 Mode 6 blocks) into tight RGBA8
    static constexpr uint32_t kW = 256u;
    static constexpr uint32_t kH = 256u;
    static constexpr uint32_t kBlocks = kW / 4u;
    static constexpr int kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

    out.assign(size_t(kW) * kH * 4u, 0u);
    auto read_bits = [](uint64_t lo, uint64_t hi, int bit_pos, int count) -> uint32_t {
        uint32_t val = 0u;
        for (int i = 0; i < count; ++i) {
            const int p = bit_pos + i;
            const uint64_t b = (p < 64) ? ((lo >> p) & 1ULL) : ((hi >> (p - 64)) & 1ULL);
            val |= static_cast<uint32_t>(b) << i;
        }
        return val;
    };

    for (uint32_t by = 0; by < kBlocks; ++by) {
        for (uint32_t bx = 0; bx < kBlocks; ++bx) {
            const uint8_t* blk = kIMediaIconLinearBc7 + (size_t(by) * kBlocks + bx) * 16u;
            uint64_t lo = 0, hi = 0;
            std::memcpy(&lo, blk, 8);
            std::memcpy(&hi, blk + 8, 8);
            if ((lo & 0x7FULL) != 0x40ULL) continue; // Mode 6 check

            const uint32_t r0_7 = read_bits(lo, hi,  7, 7);
            const uint32_t r1_7 = read_bits(lo, hi, 14, 7);
            const uint32_t g0_7 = read_bits(lo, hi, 21, 7);
            const uint32_t g1_7 = read_bits(lo, hi, 28, 7);
            const uint32_t b0_7 = read_bits(lo, hi, 35, 7);
            const uint32_t b1_7 = read_bits(lo, hi, 42, 7);
            const uint32_t a0_7 = read_bits(lo, hi, 49, 7);
            const uint32_t a1_7 = read_bits(lo, hi, 56, 7);
            const uint32_t p0   = read_bits(lo, hi, 63, 1);
            const uint32_t p1   = read_bits(lo, hi, 64, 1);

            const int ep0[4] = {
                int((r0_7 << 1) | p0), int((g0_7 << 1) | p0),
                int((b0_7 << 1) | p0), int((a0_7 << 1) | p0)
            };
            const int ep1[4] = {
                int((r1_7 << 1) | p1), int((g1_7 << 1) | p1),
                int((b1_7 << 1) | p1), int((a1_7 << 1) | p1)
            };

            int bit_cursor = 65;
            for (int py = 0; py < 4; ++py) {
                for (int px = 0; px < 4; ++px) {
                    const int idx_bits = (py == 0 && px == 0) ? 3 : 4;
                    const uint32_t idx = read_bits(lo, hi, bit_cursor, idx_bits);
                    bit_cursor += idx_bits;
                    const int w = kW4[idx & 15u];
                    const size_t dst = (size_t(by * 4u + uint32_t(py)) * kW + (bx * 4u + uint32_t(px))) * 4u;
                    for (int c = 0; c < 4; ++c) {
                        out[dst + c] = static_cast<uint8_t>(((64 - w) * ep0[c] + w * ep1[c] + 32) >> 6);
                    }
                }
            }
        }
    }
    out_w = kW;
    out_h = kH;
    return true;
}

bool custom_logo_get_ihack_icon_rgba(std::vector<uint8_t>& out, uint32_t& out_w, uint32_t& out_h) {
    build_ihack_icon_rgba(out);
    if (out.size() != size_t(kSize) * kSize * 4u) return false;
    out_w = static_cast<uint32_t>(kSize);
    out_h = static_cast<uint32_t>(kSize);
    return true;
}

} // namespace fm
