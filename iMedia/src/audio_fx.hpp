#pragma once
// audio_fx: what the in-game routed iMedia / Local Radio audio sounds like on car radios and hijacked speakers.
// A 10-band graphic EQ (presets from eq_ui_gen.h) and a room reverb whose "Auto" mode follows where the music is
// playing (dry in your car / earbuds, small for a radio prop, medium for a store speaker, big for a club interior).
#include <cstdint>

namespace fm {

enum AudioRoom : int {
    kRoomDry = 0,     // your own car interior or earbuds: no added room
    kRoomSmall = 1,   // a small radio / boombox prop
    kRoomMedium = 2,  // a store / diner / shop ceiling speaker (1..3 speakers)
    kRoomLarge = 3,   // a hijacked nightclub / bar multi-speaker PA sound system (4+ speakers)
    kRoomCarOut = 4,  // outside a parked car / hijacked vehicle stereo (door woofers + trunk sub)
};

void audio_fx_set_preset(int preset);        // 0..EQ_UI_NUM_PRESETS-1
void audio_fx_set_reverb(int reverb);        // 0 = Auto (Room), 1 = Off, 2.. = fixed rooms
int audio_fx_preset();
int audio_fx_reverb();
void audio_fx_set_room(AudioRoom room);      // context for Auto reverb
// Processes one stereo frame at 48 kHz in place (called from the game feed; not thread-safe, caller serializes).
void audio_fx_process(float& l, float& r);

} // namespace fm
