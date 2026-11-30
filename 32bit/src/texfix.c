// Battle loading: while a battle loads, the game draws its far-away soldier pictures and compresses each to DXT1 on the
// CPU, pixel by pixel (one Mk1212 siege load: 46,000 calls, 377 million 4x4 blocks, 45 s of CPU over its threads).
// The same compression is done here 16 pixels at a time with SSE2; the output is the same byte for byte.
//
// In the game: the DXT1 compressor (thiscall: ecx = picture {+0 pixels, +8 width, +10h bytes a row, +18h bytes a pixel},
// stack: rows {first, end} and the address of the output pointer; ret 8; nothing returned) is called from three places
// and nothing else calls, jumps to or points at it, in either build: twice from the function that compresses on the
// calling thread, once from the job that worker threads run. All three return right after the call and read no
// register it could have changed. Those three calls are pointed at compress() below; the game's own compressor and the
// index pass it calls are not touched, but must be the known code, because compress() is their copy:
//   per block of 4x4 pixels (16 bytes from each of 4 rows, whatever the width and the bytes a pixel): the lowest and
//   highest blue, green, red of the pixels whose alpha is not 0, each moved 1/16 of the range inwards, written as two
//   565 colours, lowest first (DXT1's 3-colour mode); then 2 bits a pixel: 3 where alpha is 0, else the nearest of the
//   lowest (0), the highest (1) and their middle (2) by the sum of the three channels' differences, an equal distance
//   going to the lower number. The index pass measures against the two colours cut to 5 / 6 / 5 bits and widened back
//   (top bits repeated), the middle being half of one plus half of the other. No pixel with alpha: 0, 0 and all 3s.
//@ dxt1       0x18E8390 0x342  the compressor: rows in steps of 4, blocks across the width, calls the index pass at +0x301
//@ dxt1_index 0x192EEE0 0x22A  the index pass (stdcall: output pointer's address, 16 pixels, lowest, highest colour)
//@ dxt1_here  0x18B7B6D 0x1B   on the calling thread, no workers: push the two addresses; call at +0xA; mov eax,1; pop edi; add esp,20h; ret 8
//@ dxt1_one   0x18B7C4E 0x1B   on the calling thread, one piece: the same; call at +0xA; mov eax,esi; pop esi, ebp, ebx, edi; add esp,20h; ret 8
//@ dxt1_job   0x18EF5E0 0x40   the worker job (the first entry of its vtable): call at +0x37; xor eax,eax; pop ecx; ret
#include "base.h"
#include "texfix.sites.h"
#include <emmintrin.h>

static uint32_t rgb565(uint32_t c) { return (c >> 8 & 0xF800) | (c >> 5 & 0x07E0) | (c >> 3 & 0x1F); }
static uint32_t widened(uint32_t c) { return (c & 0xF8FCF8) | (c >> 5 & 0x070007) | (c >> 6 & 0x000300); }   // 5 / 6 / 5 bits, top bits repeated

// 8 pixels' distances to one colour as 16-bit numbers. c: the pixels, one in each 64-bit half, alpha 0; the colour too.
static inline __m128i far8(const __m128i c[4], __m128i colour) {
    return _mm_packs_epi32(_mm_packs_epi32(_mm_sad_epu8(c[0], colour), _mm_sad_epu8(c[1], colour)),
                           _mm_packs_epi32(_mm_sad_epu8(c[2], colour), _mm_sad_epu8(c[3], colour)));
}

static inline void block(uint32_t at, uint32_t pitch, uint8_t *out) {
    const __m128i zero = _mm_setzero_si128(), rgb = _mm_set1_epi32(0x00FFFFFF);
    __m128i px[4], clear[4], low = _mm_set1_epi8(-1), high = zero;
    for (int k = 0; k < 4; k++, at += pitch) {   // all 64 bytes are read before the first is written, as in the game
        px[k] = _mm_loadu_si128((const __m128i *)(uintptr_t)at);
        clear[k] = _mm_cmpeq_epi32(_mm_andnot_si128(rgb, px[k]), zero);   // alpha 0: the pixel takes no part
        low = _mm_min_epu8(low, _mm_or_si128(px[k], clear[k]));
        high = _mm_max_epu8(high, _mm_andnot_si128(clear[k], px[k]));
    }
    __m128i clear8 = _mm_packs_epi16(_mm_packs_epi32(clear[0], clear[1]), _mm_packs_epi32(clear[2], clear[3]));   // a byte a pixel
    if (_mm_movemask_epi8(clear8) == 0xFFFF) {
        memcpy(out, "\0\0\0\0\xFF\xFF\xFF\xFF", 8);
        return;
    }
    low = _mm_min_epu8(low, _mm_srli_si128(low, 8)), low = _mm_min_epu8(low, _mm_srli_si128(low, 4));
    high = _mm_max_epu8(high, _mm_srli_si128(high, 8)), high = _mm_max_epu8(high, _mm_srli_si128(high, 4));
    __m128i inset = _mm_and_si128(_mm_srli_epi16(_mm_subs_epu8(high, low), 4), _mm_set1_epi8(15));
    uint32_t a = (uint32_t)_mm_cvtsi128_si32(_mm_adds_epu8(low, inset)) & 0xFFFFFF, wa = widened(a);
    uint32_t b = (uint32_t)_mm_cvtsi128_si32(_mm_subs_epu8(high, inset)) & 0xFFFFFF, wb = widened(b);
    __m128i c0 = _mm_unpacklo_epi32(_mm_set1_epi32((int)wa), zero), c1 = _mm_unpacklo_epi32(_mm_set1_epi32((int)wb), zero);
    __m128i c2 = _mm_unpacklo_epi32(_mm_set1_epi32((int)((wa >> 1 & 0x7F7F7F) + (wb >> 1 & 0x7F7F7F))), zero), bit0[2], bit1[2];
    for (int h = 0; h < 2; h++) {   // the upper two rows, then the lower two
        __m128i p0 = _mm_and_si128(px[2 * h], rgb), p1 = _mm_and_si128(px[2 * h + 1], rgb);
        __m128i c[4] = {_mm_unpacklo_epi32(p0, zero), _mm_unpackhi_epi32(p0, zero), _mm_unpacklo_epi32(p1, zero), _mm_unpackhi_epi32(p1, zero)};
        __m128i d0 = far8(c, c0), d1 = far8(c, c1), d2 = far8(c, c2);
        __m128i not0 = _mm_cmpgt_epi16(d0, _mm_min_epi16(d1, d2)), two = _mm_cmpgt_epi16(d1, d2);   // equal distances: 0 before 1 before 2
        bit0[h] = _mm_andnot_si128(two, not0), bit1[h] = _mm_and_si128(two, not0);
    }
    __m128i b0 = _mm_or_si128(_mm_packs_epi16(bit0[0], bit0[1]), clear8), b1 = _mm_or_si128(_mm_packs_epi16(bit1[0], bit1[1]), clear8);
    uint32_t w[2] = {rgb565(a) | rgb565(b) << 16,
                     (uint32_t)_mm_movemask_epi8(_mm_unpacklo_epi8(b0, b1)) | (uint32_t)_mm_movemask_epi8(_mm_unpackhi_epi8(b0, b1)) << 16};
    memcpy(out, w, 8);
}

// The game's compressor, same arguments, any thread. The game calls with the stack on a multiple of 4 only, which is
// what this compiler takes for granted on 32-bit Windows (the test calls with all four stack positions).
__attribute__((thiscall)) static void compress(const uint32_t *pic, const uint32_t *rows, uint8_t **out) {
    for (uint32_t y = rows[0]; y < rows[1]; y += 4)
        for (uint32_t x = 0; x < pic[2]; x += 4, *out += 8) block(pic[0] + pic[4] * y + pic[6] * x, pic[4], *out);
}

int texfix_install(void) {
    uint8_t *here = site(&S_dxt1_here), *one = site(&S_dxt1_one), *job = site(&S_dxt1_job);
    if (!site(&S_dxt1) || !site(&S_dxt1_index) || !here || !one || !job) return 0;
    call_to(here + 0xA, compress);
    call_to(one + 0xA, compress);
    call_to(job + 0x37, compress);
    say("texture compression replaced (SSE2 DXT1 blocks, same output)");
    return 1;
}
