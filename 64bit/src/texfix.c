// Battle loading: while a battle loads, the game compresses its far-away soldier pictures to DXT1 on the CPU, pixel by
// pixel. The same compression is done here 16 pixels at a time with SSE2; the output is the same byte for byte.
//
// In the game: TBB_DXT_COMPRESSOR<RGBA8_TO_DXT1_COMPRESSOR>::convert_dxt1 (Linux convention: the picture {+0 pixels,
// +0x10 width u32, +0x18 bytes a row i32, +0x20 bytes a pixel u32}, the rows {first, end} u32, the output pointer's
// address; nothing returned) is called from three places and nothing else calls, jumps to or points at it: twice in
// the task manager's start_task (on the calling thread), once in the worker job ParallelForTask::execute. Those three
// calls come here; the game's functions are not touched, but must be the known code, because compress() is their copy:
//   for each row y from the first while y < end, y += 4; for x from 0 while x < width, x += 4: one block of 4 x 4 pixels,
//   16 bytes from each of 4 rows at pixels + (i32)(row bytes * y) + (u32)(x * pixel bytes) + k * row bytes (the 32-bit
//   products as the game makes them); per block the lowest and highest blue, green, red of the pixels whose alpha is not
//   0, each moved 1/16 of the range inwards, written as two 565 colours, lowest first (the 3-colour mode); then 2 bits a
//   pixel: 3 where alpha is 0, else the nearest of the lowest (0), the highest (1) and their middle (2) by the sum of the
//   three channels' differences, ties to the lower number, measured against the colours cut to 5 / 6 / 5 bits and
//   widened back. No pixel with alpha: 0, 0 and all 3s. The output pointer moves 8 bytes a block.
//@ dxt1        0x339A790 0x13B   convert_dxt1, whole: the loops; calls the two below with the "alpha" flag 1
//@ dxt1_minmax 0x339AA40 0x163   get_min_max_colours: the pixels with alpha, the lowest and highest, the 1/16 inset
//@ dxt1_block  0x339AE00 0xC1    convert_block: flag 1: 565 of the lowest, then of the highest; jmp to the index pass
//@ dxt1_index  0x339AED0 0x21B   write_colour_indices_alpha: the 2-bit indices
//@ dxt1_task1  0x339A2D9 0x48    start_task, the range in pieces on this thread: rdi, rows, output; call at +0x43
//@ dxt1_task2  0x339A377 0x12    start_task, the whole range on this thread: call at +0xD
//@ dxt1_job    0x339A720 0x45    ParallelForTask::execute (a worker's job, through its vtable): call at +0x3C
#include "parts.h"
#include "texfix.sites.h"
#include <emmintrin.h>

static uint32_t rgb565(uint32_t c) { return (c >> 8 & 0xF800) | (c >> 5 & 0x07E0) | (c >> 3 & 0x1F); }
static uint32_t widened(uint32_t c) { return (c & 0xF8FCF8) | (c >> 5 & 0x070007) | (c >> 6 & 0x000300); }   // 5 / 6 / 5 bits, top bits repeated

// 8 pixels' distances to one colour as 16-bit numbers. c: the pixels, one in each 64-bit half, alpha 0; the colour too.
static inline __m128i far8(const __m128i c[4], __m128i colour) {
    return _mm_packs_epi32(_mm_packs_epi32(_mm_sad_epu8(c[0], colour), _mm_sad_epu8(c[1], colour)),
                           _mm_packs_epi32(_mm_sad_epu8(c[2], colour), _mm_sad_epu8(c[3], colour)));
}

static inline void block(const uint8_t *at, intptr_t pitch, uint8_t *out) {
    const __m128i zero = _mm_setzero_si128(), rgb = _mm_set1_epi32(0x00FFFFFF);
    __m128i px[4], clear[4], low = _mm_set1_epi8(-1), high = zero;
    for (int k = 0; k < 4; k++, at += pitch) {   // all 64 bytes are read before the first is written, as in the game
        px[k] = _mm_loadu_si128((const __m128i *)at);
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

// The game's compressor, same arguments, any thread (no state of its own)
GAME_CALL static void compress(const uint8_t *pic, const uint32_t *rows, uint8_t **out) {
    const uint8_t *pixels;
    int32_t pitch;
    uint32_t width, step;
    memcpy(&pixels, pic, 8), memcpy(&width, pic + 0x10, 4), memcpy(&pitch, pic + 0x18, 4), memcpy(&step, pic + 0x20, 4);
    for (uint32_t y = rows[0]; y < rows[1]; y += 4)
        for (uint32_t x = 0; x < width; x += 4, *out += 8) block(pixels + (int32_t)((uint32_t)pitch * y) + (uint32_t)(x * step), pitch, *out);
}

int texfix_install(void) {
    uint8_t *t1 = site(&S_dxt1_task1), *t2 = site(&S_dxt1_task2), *job = site(&S_dxt1_job);
    if (!site(&S_dxt1) || !site(&S_dxt1_minmax) || !site(&S_dxt1_block) || !site(&S_dxt1_index) || !t1 || !t2 || !job) return 0;
    call_to(t1 + 0x43, (void *)compress);   // each call on its own: any order
    call_to(t2 + 0xD, (void *)compress);
    call_to(job + 0x3C, (void *)compress);
    say("texture compression replaced (SSE2 DXT1 blocks, same output)");
    return 1;
}
