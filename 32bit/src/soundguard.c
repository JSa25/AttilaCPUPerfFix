// Sound crash guard: a sound whose buffer is missing is left out of the mix for that moment instead of closing the game
// (players' crash at empire+0x19D8EBB, a read of address 0, in huge battles and once when leaving one).
//
// In the game (its sound engine's mixers): one function adds a source buffer into a destination buffer with a gain
// ramp, cdecl (src, dst, gain, gain step, frames), 8 floats a turn and at least one turn; it returns nothing. Its five
// calls are the only way into it (no jump, no pointer, either build), and none of their four functions uses a register
// the call may change, or the x87 stack, afterwards. The destination is a mixer's buffer pointer (AkAudioBuffer +0)
// plus channel * frames-per-buffer (+0xC, u16) * 4; that pointer is 0 after the mixer's set-up found no memory (frames
// 0 too) and after its destructor ran (frames kept), so a mix into such a mixer writes to 0 + channel * frames * 4. The
// game takes 256 to 2048 frames a buffer only, so with up to 8 channels that is below 64 KB, where Windows never has
// memory: a pointer below 64 KB is never a buffer, and the game's function would fault on it (or, with both gains 0,
// do nothing). The five calls go to mix() below, which leaves such a call out and passes every other on unchanged.
//@ sound_mix   0x19D8DB0 0x124   the mix function, whole: arguments at [ebp+8..18h], writes dst and its own static scratch only
//@ sound_call1 0x19CB6B4 0x16    same-format mix, per channel: push dst; src = in.data + in.frames * channel * 4; push; call at +0x11
//@ sound_call2 0x19CB74B 0x12    plain (src, dst) mix: store both gains; push dst; push src; call at +0xD
//@ sound_call3 0x19D243B 0xD     matrix mix, per in / out channel: dst = out.data + out.frames * channel * 4; push; push src; call at +8
//@ sound_call4 0x19D250C 0x13    matrix mix, low-frequency channel: store both gains; push dst; push src; call at +0xE
//@ sound_call5 0x19D25AF 0xC     one source to every out channel: dst = out.data + out.frames * channel * 4; push; push src; call at +7
#include "base.h"
#include "soundguard.sites.h"

enum { LOW = 0x10000 };   // the first 64 KB of the address space: never memory under Windows

// the two gains are floats on the stack; taken as their 4 bytes they are passed on bit for bit
static void(__cdecl *game_mix)(uintptr_t src, uintptr_t dst, uint32_t gain, uint32_t step, unsigned frames);

static void __cdecl mix(uintptr_t src, uintptr_t dst, uint32_t gain, uint32_t step, unsigned frames) {
    static LONG said;
    if (src >= LOW && dst >= LOW) game_mix(src, dst, gain, step, frames);
    else if (!InterlockedExchange(&said, 1))
        say("sound: a sound had no buffer - that sound went silent for a moment instead of crashing the game");
}

int soundguard_install(void) {
    struct site *calls[5] = {&S_sound_call1, &S_sound_call2, &S_sound_call3, &S_sound_call4, &S_sound_call5};
    static const uint8_t call_at[5] = {0x11, 0xD, 8, 0xE, 7};
    uint8_t *fn = site(&S_sound_mix), *at[5];
    for (int i = 0; i < 5; i++)
        if (!(at[i] = site(calls[i])) || !fn) return 0;
    game_mix = (void *)fn;
    for (int i = 0; i < 5; i++) call_to(at[i] + call_at[i], mix);   // each call is guarded on its own: any order
    say("sound crash guard: a sound without a buffer goes silent for a moment instead of crashing the game");
    return 1;
}
