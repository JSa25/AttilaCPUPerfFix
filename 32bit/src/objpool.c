// The game's small-object pools. A pooled object is freed by walking the chunk list of every size in turn until a chunk
// holds the pointer; the lists grow as a campaign goes on, so every free gets slower (5.2 % of a late end turn). Here
// the size a memory page was last found under is tried first, and the chunk found moves to the front of its list.
// What a free returns and leaves behind is the game's own: a remembered size only counts when a chunk of that size in
// the game's list holds the pointer by the game's own test, and no two live chunks overlap.
//
// In the game (the same bytes at the same addresses in the Steam and the GOG build; no absolute address in them):
// a set of pools is an array of sizes {free list, chunk list, objects a chunk} (12 bytes each), a chunk is {base, next}
// and holds base .. base + objects * size. Two functions look a pointer up, thiscall (set, pointer, size out), ret 8,
// AL = found; found: the object goes on the size's free list and the size is written. Each handles its first four
// sizes and calls on to the others below. 470 calls go to each, no jump, no pointer: only the two starts are changed.
// Nothing else walks a chunk list but the allocation sites (they push a new chunk in front and use only that one) and
// the code that frees a whole set, so the order of a list is nobody's concern.
//@ pool_a  0x7B6F60 0x10B   sizes 4 6 8 0xC; calls pool_a2 with set+0x30, pool_a3 with set+0x6C
//@ pool_a2 0x7B6800 0x134   sizes 0x10 0x12 0x14 0x18 0x20
//@ pool_a3 0x7B6E40 0x117   sizes 0x2A 0x30 0x38 0x40; calls pool_a4 with set+0x30
//@ pool_a4 0x7B6A80 0x136   sizes 0x6C 0x70 0x90 0x9C 0xA0
//@ pool_b  0x7B7070 0x137   sizes 0xA4 0xA8 0xAC 0xB0; calls pool_b2 with set+0x30, pool_b3 with +0x6C, pool_b4 with +0xA8
//@ pool_b2 0x7B6BC0 0x137   sizes 0xB4 0xB8 0xBC 0xC0 0xC8
//@ pool_b3 0x7B6D00 0x135   sizes 0xD0 0xE0 0xE4 0xF0 0xF4
//@ pool_b4 0x7B6940 0x135   sizes 0x108 0x14C 0x154 0x1D4 0x774
#include "base.h"
#include "objpool.sites.h"

struct chunk { uintptr_t base; struct chunk *next; };
struct size { void *free; struct chunk *chunks; unsigned count; };

static const uint16_t BYTES[2][19] = {{4, 6, 8, 0xC, 0x10, 0x12, 0x14, 0x18, 0x20, 0x2A, 0x30, 0x38, 0x40, 0x6C, 0x70, 0x90, 0x9C, 0xA0},
                                     {0xA4, 0xA8, 0xAC, 0xB0, 0xB4, 0xB8, 0xBC, 0xC0, 0xC8, 0xD0, 0xE0, 0xE4, 0xF0, 0xF4, 0x108, 0x14C, 0x154, 0x1D4, 0x774}};

// By memory page (64 MB before two pages share an entry): page << 12 | 0x800 | set << 5 | index of the size a pointer of
// that page was last found under. One word, read and written whole, and only ever a hint: the game uses its pools from
// one thread at a time (its own free-list writes are not atomic), and a wrong entry costs the full search, no more.
enum { HINTS = 16384 };
static uint32_t *g_hint;

// 1: a chunk of this size holds p (the game's test, in the game's 32-bit arithmetic); p goes on the free list as the
// game puts it there
static int give_back(struct size *s, unsigned size, uintptr_t p, unsigned *out) {
    uintptr_t bytes = s->count * size;
    for (struct chunk **link = &s->chunks, *c; (c = *link) != NULL; link = &c->next)
        if (p >= c->base && p < c->base + bytes) {
            if (link != &s->chunks) *link = c->next, c->next = s->chunks, s->chunks = c;
            *(void **)p = s->free;
            s->free = (void *)p;
            *out = size;
            return 1;
        }
    return 0;
}

static uint8_t lookup(struct size *set, unsigned which, uintptr_t p, unsigned *out) {
    uint32_t page = (uint32_t)(p >> 12), *hint = &g_hint[page % HINTS], mine = page << 12 | 0x800 | which << 5;
    unsigned sizes = 18 + which, k = *hint ^ mine;   // k < 32: the entry is this page's and this set's
    if (k < sizes && give_back(set + k, BYTES[which][k], p, out)) return 1;
    for (k = 0; k < sizes; k++)
        if (give_back(set + k, BYTES[which][k], p, out)) return *hint = mine | k, 1;
    return 0;
}

static uint8_t __thiscall free_a(struct size *set, uintptr_t p, unsigned *out) { return lookup(set, 0, p, out); }
static uint8_t __thiscall free_b(struct size *set, uintptr_t p, unsigned *out) { return lookup(set, 1, p, out); }

int objpool_install(void) {
    static struct site *const code[8] = {&S_pool_a, &S_pool_b, &S_pool_a2, &S_pool_a3, &S_pool_a4, &S_pool_b2, &S_pool_b3, &S_pool_b4};
    uint8_t *at[8];
    for (int i = 0; i < 8; i++)
        if (!(at[i] = site(code[i]))) return 0;
    if (!(g_hint = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, HINTS * sizeof *g_hint))) return say("pool free lookup: no memory - not replaced"), 0;
    // each start: push ebx; mov ebx,[esp+0Ch] (5 bytes, whole instructions, nothing relative); nothing runs the rest
    // any more. Either function alone is right, so the game is consistent after each of the two writes.
    jump(at[0], free_a, 5);
    jump(at[1], free_b, 5);
    say("pool free lookup replaced (the page's last size first + move-to-front)");
    return 1;
}
