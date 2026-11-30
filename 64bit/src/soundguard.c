// Sound crash guard: a sound whose buffer is missing is left out of the mix for that moment instead of closing the game.
//
// In the game (its sound engine, Wwise): CAkMixer::MixChannelSIMD(float *src, float *dst, float gain, float gain2,
// unsigned frames), Linux convention, adds a source buffer into a destination buffer with a gain ramp, 8 floats a turn
// and at least one turn; with both gains 0 it returns without touching either buffer; it writes nothing else but four
// floats of static scratch that it and the three volume functions each store before they load. It returns nothing. Its
// five ways in are four calls and one tail jump (CAkBusFX::MixChannel); no other reference. The destination is a buffer
// pointer plus channel * frames * 4, so a missing buffer (pointer 0) gives a small number: below 64 KB, where Windows
// never has memory, a pointer is never a buffer, and the game's function would fault on it (or do nothing). The five
// go to mix() below, which leaves such a call out and passes every other on as it came.
//@ sound_mix   0x36FF800 0x114   the mix function, whole
//@ sound_jmp   0x36F9260 0x26    CAkBusFX::MixChannel: (this, src, dst, gain, gain2, u16 frames) -> jmp at +0x21
//@ sound_call1 0x36FBB08 0x39    CAkVPLMixBusNode::ConsumeBuffer, per channel: dst = out + frames * channel * 4; call at +0x34
//@ sound_call2 0x3726170 0x3F    CAkMixer::MixNinNChannels, per channel: call at +0x3A
//@ sound_call3 0x3726222 0x5C    CAkMixer::MixNinNChannels, the low-frequency channel: call at +0x57
//@ sound_call4 0x37262F0 0x41    CAkMixer::MixOneInNChannels, per channel: call at +0x3C
#include "parts.h"
#include "soundguard.sites.h"

enum { LOW = 0x10000 };   // the first 64 KB of the address space: never memory under Windows
typedef GAME_CALL void (*mix_fn)(uintptr_t src, uintptr_t dst, float gain, float gain2, unsigned frames);
static mix_fn game_mix;

GAME_CALL static void mix(uintptr_t src, uintptr_t dst, float gain, float gain2, unsigned frames) {
    static LONG said;
    if (src >= LOW && dst >= LOW) game_mix(src, dst, gain, gain2, frames);
    else if (!InterlockedExchange(&said, 1))
        say("sound: a sound had no buffer - that sound went silent for a moment instead of crashing the game");
}

int soundguard_install(void) {
    struct site *calls[4] = {&S_sound_call1, &S_sound_call2, &S_sound_call3, &S_sound_call4};
    static const uint8_t call_at[4] = {0x34, 0x3A, 0x57, 0x3C};
    uint8_t *fn = site(&S_sound_mix), *jmp = site(&S_sound_jmp), *at[4];
    for (int i = 0; i < 4; i++)
        if (!(at[i] = site(calls[i])) || !fn || !jmp) return 0;
    game_mix = (mix_fn)(void *)fn;
    for (int i = 0; i < 4; i++) call_to(at[i] + call_at[i], (void *)mix);   // each on its own: any order
    jump(jmp + 0x21, (void *)mix, 5);
    say("sound crash guard: a sound without a buffer goes silent for a moment instead of crashing the game");
    return 1;
}
