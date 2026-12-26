// audio_fx.cpp  --  see audio_fx.hpp.
#include "audio_fx.hpp"
#define EQ_UI_NO_BLOBS
#include "eq_ui_gen.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace fm {
namespace {

constexpr float kFs = 48000.0f;
constexpr float kPi = 3.14159265358979f;

std::atomic<int> g_preset{0};
std::atomic<int> g_reverb{0};
std::atomic<int> g_room{kRoomDry};

// ---------------------------------------------------------------- EQ ----
struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1[2] = {0, 0}, z2[2] = {0, 0};
    inline float run(float x, int c)
    {
        if (!std::isfinite(x)) x = 0.0f;
        float y = b0 * x + z1[c];
        if (!std::isfinite(y) || std::fabs(y) < 1e-20f) y = 0.0f;
        z1[c] = b1 * x - a1 * y + z2[c];
        z2[c] = b2 * x - a2 * y;
        if (std::fabs(z1[c]) < 1e-20f) z1[c] = 0.0f;
        if (std::fabs(z2[c]) < 1e-20f) z2[c] = 0.0f;
        return y;
    }
};

void design_peak(Biquad& q, float f0, float gain_db, float Q)
{
    const float A = std::pow(10.0f, gain_db / 40.0f);
    const float w0 = 2.0f * kPi * f0 / kFs;
    const float cw = std::cos(w0), sw = std::sin(w0);
    const float alpha = sw / (2.0f * Q);
    const float a0 = 1.0f + alpha / A;
    q.b0 = (1.0f + alpha * A) / a0;
    q.b1 = (-2.0f * cw) / a0;
    q.b2 = (1.0f - alpha * A) / a0;
    q.a1 = q.b1;
    q.a2 = (1.0f - alpha / A) / a0;
}

void design_hpf2(Biquad& q, float f0)
{
    const float w0 = 2.0f * kPi * f0 / kFs;
    const float cw = std::cos(w0), sw = std::sin(w0);
    const float alpha = sw / (2.0f * 0.70710678f);
    const float a0 = 1.0f + alpha;
    const float hb = (1.0f + cw) * 0.5f;
    q.b0 = hb / a0;
    q.b1 = -(1.0f + cw) / a0;
    q.b2 = hb / a0;
    q.a1 = (-2.0f * cw) / a0;
    q.a2 = (1.0f - alpha) / a0;
}

float biquad_mag_sq(const Biquad& q, float f)
{
    const float w = 2.0f * kPi * f / kFs;
    const float c1 = std::cos(w), s1 = std::sin(w);
    const float c2 = std::cos(2.0f * w), s2 = std::sin(2.0f * w);
    const float nr = q.b0 + q.b1 * c1 + q.b2 * c2;
    const float ni = -(q.b1 * s1 + q.b2 * s2);
    const float dr = 1.0f + q.a1 * c1 + q.a2 * c2;
    const float di = -(q.a1 * s1 + q.a2 * s2);
    const float den = dr * dr + di * di;
    return den > 1e-12f ? (nr * nr + ni * ni) / den : 1.0f;
}

struct Eq {
    Biquad band[EQ_UI_NUM_BANDS];
    Biquad subsonic;   // Speaker-size low-cut (24 Hz DC filter for club subs, 48 Hz store ceiling, 72 Hz small prop)
    float cur_db[EQ_UI_NUM_BANDS]{};
    float pre_cur = 1.0f;
    float cur_hpf_hz = 0.0f;
    int counter = 0;
    bool flat = true;

    void update(int preset, int room)
    {
        static constexpr float kRoomHpfHz[5] = {
            0.0f,  // kRoomDry: untouched full bandwidth
            72.0f, // kRoomSmall: small portable radio / boombox cone roll-off
            48.0f, // kRoomMedium: commercial store / diner ceiling speaker roll-off
            24.0f, // kRoomLarge: nightclub / bar PA subwoofers (24 Hz DC protection only, 100% 30-65 Hz 808 energy!)
            35.0f, // kRoomCarOut: car door woofers / trunk sub
        };
        // Physical speaker-size frequency voicing layered with user EQ preset (31, 62, 125, 250, 500, 1k, 2k, 4k, 8k, 16k Hz):
        static constexpr float kRoomVoicing[5][EQ_UI_NUM_BANDS] = {
            { 0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f}, // kRoomDry (your car / earbuds)
            {-4.2f, -2.0f, -0.4f, +1.0f, +1.2f, +0.9f, +0.4f,  0.0f, -0.5f, -1.2f}, // kRoomSmall (portable boombox / table radio)
            {-2.0f, -0.4f, +0.8f, +0.5f, +0.2f, +0.4f, +0.6f, +0.3f,  0.0f, -0.4f}, // kRoomMedium (store / diner ceiling speakers)
            {+3.4f, +3.0f, +1.5f, +0.2f, -0.3f,  0.0f, +0.5f, +0.9f, +0.7f, +0.4f}, // kRoomLarge (nightclub / bar PA + subwoofers!)
            {+1.2f, +2.0f, +1.2f, +0.2f, -0.2f, +0.3f, +0.5f, +0.4f,  0.0f, -0.3f}, // kRoomCarOut (hijacked / parked car stereo)
        };
        const int rm = std::clamp(room, 0, 4);
        const float want_hpf = kRoomHpfHz[rm];
        if (want_hpf > 0.0f && std::fabs(want_hpf - cur_hpf_hz) > 0.5f) {
            design_hpf2(subsonic, want_hpf);
            cur_hpf_hz = want_hpf;
        } else if (want_hpf <= 0.0f) {
            cur_hpf_hz = 0.0f;
        }
        const float* tgt = EQ_UI_PRESET_GAINS[std::clamp(preset, 0, EQ_UI_NUM_PRESETS - 1)];
        bool all_flat = true;
        for (int b = 0; b < EQ_UI_NUM_BANDS; ++b) {
            const float want_db = tgt[b] + kRoomVoicing[rm][b];
            cur_db[b] += (want_db - cur_db[b]) * 0.30f;
            if (std::fabs(want_db - cur_db[b]) < 0.01f) cur_db[b] = want_db;
            if (std::fabs(cur_db[b]) > 0.01f) all_flat = false;
            // True 1-octave ISO graphic EQ constant Q = sqrt(2) (~1.414) prevents adjacent bands piling up.
            design_peak(band[b], EQ_UI_BANDS_HZ[b], cur_db[b], 1.4142f);
        }
        flat = all_flat;
        float max_mag2 = 1.0f;
        if (!flat) {
            for (int probe = 0; probe < EQ_UI_NUM_BANDS; ++probe) {
                float m2 = 1.0f;
                for (int b = 0; b < EQ_UI_NUM_BANDS; ++b) m2 *= biquad_mag_sq(band[b], EQ_UI_BANDS_HZ[probe]);
                if (m2 > max_mag2) max_mag2 = m2;
            }
        }
        // Only gently pre-trim peaks exceeding +2.8 dB (32% above threshold) so bass boosts & club subwoofer voicing
        // deliver real physical low-end weight without dropping overall vocal/midrange volume, while game_audio's
        // linked stereo peak limiter catches momentary >0.96f kick transients transparently!
        const float peak_db = 10.0f * std::log10((std::max)(max_mag2, 1.0f));
        const float excess_db = (std::max)(0.0f, peak_db - 2.8f);
        const float want_pre = std::pow(10.0f, -0.32f * excess_db / 20.0f);
        pre_cur += (want_pre - pre_cur) * 0.35f;
    }

    inline void run(float& l, float& r, int preset, int room)
    {
        if ((counter++ & 63) == 0) update(preset, room);
        if (cur_hpf_hz > 0.0f) {
            l = subsonic.run(l, 0);
            r = subsonic.run(r, 1);
        }
        if (flat) return;
        l *= pre_cur; r *= pre_cur;
        for (int b = 0; b < EQ_UI_NUM_BANDS; ++b) {
            l = band[b].run(l, 0);
            r = band[b].run(r, 1);
        }
    }
};

// ------------------------------------------------------------ Reverb ----
// Freeverb (Jezar) scaled to 48 kHz with a 250 Hz high-pass send filter so kick drums & 808 sub-bass stay
// 100% tight and dry (zero low-end boominess or phase smear in large rooms/clubs!).
struct Comb {
    float* buf = nullptr; int size = 0, idx = 0; float store = 0;
    inline float run(float x, float fb, float damp1, float damp2)
    {
        const float y = buf[idx];
        store = y * damp2 + store * damp1;
        buf[idx] = x + store * fb;
        if (++idx >= size) idx = 0;
        return y;
    }
};
struct Allpass {
    float* buf = nullptr; int size = 0, idx = 0;
    inline float run(float x)
    {
        const float b = buf[idx];
        buf[idx] = x + b * 0.5f;
        if (++idx >= size) idx = 0;
        return b - x;
    }
};

constexpr int kCombTune[8] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
constexpr int kApTune[4] = {556, 441, 341, 225};
constexpr int kSpread = 23;
constexpr float kScale = 48000.0f / 44100.0f;
constexpr int kMaxPre = 48000 / 10;   // 100 ms

struct RoomParams { float room, damp, wet, pre_ms; };
// index = reverb setting (0 Auto resolved separately), 1 Off, 2 Small, 3 Medium, 4 Large Hall, 5 Nightclub, 6 Arena
constexpr RoomParams kRooms[EQ_UI_NUM_REVERBS] = {
    {0.0f, 0.5f, 0.0f, 0.0f},     // Auto (placeholder)
    {0.0f, 0.5f, 0.0f, 0.0f},     // Off
    {0.42f, 0.58f, 0.08f, 4.0f},  // Small Room
    {0.58f, 0.48f, 0.13f, 10.0f}, // Medium Room
    {0.80f, 0.38f, 0.19f, 22.0f}, // Large Hall
    {0.72f, 0.35f, 0.17f, 15.0f}, // Nightclub
    {0.89f, 0.30f, 0.24f, 36.0f}, // Arena
};
// Auto: subtle room air layered cleanly with the game's native 3D world emitter attenuation.
constexpr RoomParams kAuto[5] = {
    {0.0f, 0.5f, 0.000f, 0.0f},  // kRoomDry (your car / earbuds)
    {0.34f, 0.62f, 0.035f, 3.0f}, // kRoomSmall (small radio / boombox prop)
    {0.54f, 0.52f, 0.075f, 8.0f}, // kRoomMedium (store / diner ceiling speaker)
    {0.74f, 0.38f, 0.120f, 15.0f},// kRoomLarge (nightclub / bar PA sound system)
    {0.28f, 0.65f, 0.020f, 2.0f}, // kRoomCarOut (parked / hijacked vehicle stereo)
};

struct Reverb {
    float mem[(1617 + 1557 + 1491 + 1422 + 1356 + 1277 + 1188 + 1116 + 8 * kSpread) * 2 * 2 + (556 + 441 + 341 + 225 + 4 * kSpread) * 2 * 2 + 64]{};
    Comb comb[2][8];
    Allpass ap[2][4];
    Biquad send_hpf;   // 250 Hz 2nd-order HPF on reverb send -> keeps bass completely clean & punchy
    float pre[kMaxPre]{};
    int pre_idx = 0;
    bool init = false;
    float room = 0, damp = 0.5f, wet = 0, pre_len = 0;
    bool was_silent = true;

    void setup()
    {
        float* p = mem;
        for (int c = 0; c < 2; ++c) {
            for (int i = 0; i < 8; ++i) {
                comb[c][i].size = int((kCombTune[i] + (c ? kSpread : 0)) * kScale);
                comb[c][i].buf = p; p += comb[c][i].size;
            }
            for (int i = 0; i < 4; ++i) {
                ap[c][i].size = int((kApTune[i] + (c ? kSpread : 0)) * kScale);
                ap[c][i].buf = p; p += ap[c][i].size;
            }
        }
        design_hpf2(send_hpf, 250.0f);
        init = true;
    }

    inline void run(float& l, float& r, const RoomParams& t)
    {
        if (!init) setup();
        constexpr float k = 0.0005f;
        room += (t.room - room) * k;
        damp += (t.damp - damp) * k;
        wet += (t.wet - wet) * k;
        pre_len += (t.pre_ms * 48.0f - pre_len) * k;
        if (wet < 0.0005f && t.wet <= 0.0f) {
            if (!was_silent) {
                std::memset(mem, 0, sizeof(mem));
                std::memset(pre, 0, sizeof(pre));
                send_hpf.z1[0] = send_hpf.z2[0] = 0.0f;
                was_silent = true;
            }
            return;
        }
        was_silent = false;
        // High-pass the reverb send at 250 Hz before feeding the combs so sub-bass never booms or distorts!
        const float hp_mono = send_hpf.run((l + r) * 0.5f, 0) * 0.028f;
        pre[pre_idx] = hp_mono;
        int rd = pre_idx - int(std::clamp(pre_len, 0.0f, float(kMaxPre - 1)));
        if (rd < 0) rd += kMaxPre;
        const float in = pre[rd];
        if (++pre_idx >= kMaxPre) pre_idx = 0;
        const float fb = room * 0.28f + 0.68f;
        const float d1 = damp * 0.45f, d2 = 1.0f - d1;
        float ol = 0, orr = 0;
        for (int i = 0; i < 8; ++i) {
            ol += comb[0][i].run(in, fb, d1, d2);
            orr += comb[1][i].run(in, fb, d1, d2);
        }
        for (int i = 0; i < 4; ++i) {
            ol = ap[0][i].run(ol);
            orr = ap[1][i].run(orr);
        }
        const float w = wet * 2.6f;
        l = (l * (1.0f - 0.18f * wet)) + ol * w;
        r = (r * (1.0f - 0.18f * wet)) + orr * w;
    }
};

Eq g_eq;
Reverb g_rev;

} // namespace

void audio_fx_set_preset(int preset) { g_preset.store(std::clamp(preset, 0, EQ_UI_NUM_PRESETS - 1), std::memory_order_relaxed); }
void audio_fx_set_reverb(int reverb) { g_reverb.store(std::clamp(reverb, 0, EQ_UI_NUM_REVERBS - 1), std::memory_order_relaxed); }
int audio_fx_preset() { return g_preset.load(std::memory_order_relaxed); }
int audio_fx_reverb() { return g_reverb.load(std::memory_order_relaxed); }
void audio_fx_set_room(AudioRoom room) { g_room.store(std::clamp(int(room), 0, 4), std::memory_order_relaxed); }

void audio_fx_process(float& l, float& r)
{
    const int room = std::clamp(g_room.load(std::memory_order_relaxed), 0, 4);
    g_eq.run(l, r, g_preset.load(std::memory_order_relaxed), room);
    const int rv = g_reverb.load(std::memory_order_relaxed);
    const RoomParams& p = (rv == 0) ? kAuto[room] : kRooms[rv];
    g_rev.run(l, r, p);
}

} // namespace fm
