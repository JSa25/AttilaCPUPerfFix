// Campaign AI turns: an object freed into the campaign AI's memory pool is looked up by walking the chunk list of each of
// 30 sizes in turn until a chunk holds it; the lists grow over a campaign, so every free gets slower. Here the size a
// memory page was last found under is tried first, and the chunk found moves to the front of its list. What a free
// returns and leaves behind is the game's own: a remembered size only counts when a chunk of that size holds the pointer
// by the game's own test, and no two chunks overlap (each is its own CA::custom_malloc block), so a pointer has one owner.
//
// In the game: EMPIRECAMPAIGNAI::MEMORY::MEMORY_IMPL::TREE_NODE<30, POOL_LIST<8, 512, ...>>::dealloc(void *, unsigned
// long &), Linux convention (pool, pointer, size out), AL = found; it and the eight nodes it calls test the 30 sizes in
// the order below, a size's record 0x18 bytes on from the last's: {free list, chunk list, u32 objects a chunk}; a chunk
// {base, next}; "holds": base <= p && p < base + (u32)(objects * size); found: *p = free list, free list = p, *out =
// size. 1,604 calls go to its start, no jump or pointer to it, and the eight nodes are reached from it only, so only its
// start changes. The order of a list is nobody's concern: the pool's alloc pushes a new chunk in front and uses only
// that one, destroy frees them all (notes/pool.md). The game's own free-list writes are plain stores: one thread at a
// time a pool.
//@ pool_root 0x109ED30 0x9A    TREE_NODE<30>::dealloc: calls n1, n3, n4, n5, n7, n8 with pool + 0, 0xA8, 0x108, 0x168, 0x210, 0x270
//@ pool_n1   0x109F1E0 0xCE    sizes 8 10 20, then n2 with + 0x48
//@ pool_n2   0x109F4D0 0x108   24 30 32 40
//@ pool_n3   0x109F2B0 0x108   48 56 70 96
//@ pool_n4   0x109F3C0 0x10B   160 200 216 224
//@ pool_n5   0x109EDD0 0xD1    232 240 248, then n6 with + 0x48
//@ pool_n6   0x109F0D0 0x10B   256 264 272 280
//@ pool_n7   0x109EEB0 0x10B   304 312 336 344
//@ pool_n8   0x109EFC0 0x10B   456 520 936 3816
#include "parts.h"
#include "pool.sites.h"

struct chunk { uintptr_t base; struct chunk *next; };
struct size { void *free; struct chunk *chunks; uint32_t count, pad; };
static const uint16_t BYTES[30] = {8, 10, 20, 24, 30, 32, 40, 48, 56, 70, 96, 160, 200, 216, 224, 232, 240, 248, 256, 264, 272, 280,
                                   304, 312, 336, 344, 456, 520, 936, 3816};

// By memory page (64 MB before two pages share an entry): the page's bits above the index << 5 | the size it was last
// found under. A word read and written whole, and only ever a hint: a wrong one costs the full search.
enum { HINTS = 16384 };
static uint32_t g_hint[HINTS];

static int give_back(struct size *s, uintptr_t size, uintptr_t p, uint64_t *out) {
    uintptr_t bytes = (uint32_t)(s->count * size);   // the game's 32-bit product
    for (struct chunk **link = &s->chunks, *c; (c = *link) != NULL; link = &c->next)
        if (c->base <= p && p < c->base + bytes) {
            if (link != &s->chunks) *link = c->next, c->next = s->chunks, s->chunks = c;
            *(void **)p = s->free;
            s->free = (void *)p;
            *out = size;
            return 1;
        }
    return 0;
}

GAME_CALL static uint8_t dealloc(struct size *pool, uintptr_t p, uint64_t *out) {
    uintptr_t page = p >> 12;
    uint32_t *hint = &g_hint[page % HINTS], mine = (uint32_t)(page / HINTS) << 5, k = *hint ^ mine;   // k < 32: this page's
    if (k < 30 && give_back(pool + k, BYTES[k], p, out)) return 1;
    for (k = 0; k < 30; k++)
        if (give_back(pool + k, BYTES[k], p, out)) return *hint = mine | k, 1;
    return 0;
}

int pool_install(void) {
    struct site *all[9] = {&S_pool_root, &S_pool_n1, &S_pool_n2, &S_pool_n3, &S_pool_n4, &S_pool_n5, &S_pool_n6, &S_pool_n7, &S_pool_n8};
    for (int i = 0; i < 9; i++)
        if (!site(all[i])) return 0;
    jump(site(&S_pool_root), (void *)dealloc, 5);   // push rbp; push r15; push r14 (5 bytes); nothing runs the rest any more
    say("pool free lookup replaced (the page's last size first + move-to-front)");
    return 1;
}
