// The terrain height cache. On the campaign map the game asks its terrain for the height at the same points again and
// again (575 queries a frame, 3 of 4 of them exact repeats, measured in game); every query walks the terrain's quadtree
// and samples the tiles under the point. The main loop's thread now remembers its last answers (65,536 slots) and
// gives a repeat its remembered bits.
//
// In the game (class and method names from the Linux build's symbols):
// - WARSCAPE::TERRAIN_SCENE_NODE::height(const VECTOR_2 &, bool lock) is slot 25 of the node's function table and has
//   no other reference in either build, so every call passes through that slot. thiscall, 2 arguments, float in ST0.
//   `lock` only makes it hold a critical section around its walk; the result does not depend on it.
// - What an answer depends on besides (x, y), from the function's code: the values it reads itself, which are all
//   compared before a remembered answer is used (struct state, and the conditions under which nothing is remembered),
//   and the terrain's data (the node's quadtree, the map's tiles, the TERRAIN_SETUP's heights). The node's part of
//   that data is written only inside register_needed(TERRAIN_SETUP *, bool, bool) (slot 21, the one function that
//   stores this+794h, this+79Ch and this+1E8h), which also is how the node is given a new TERRAIN_SETUP: every
//   answer is forgotten when it has run, and none is remembered or used while it runs. See notes/height.md for what
//   could not be shown from the code (in-place edits of a TERRAIN_SETUP after its constructor).
// - Battles are left alone: there (is_campaign() false) the function answers from the setup's height field first.
// - The list of quadtree nodes the function leaves at this+7A0h is scratch: its three other users in the class empty
//   and refill it before they read it.
//@ height       0x18F9150 0x2CF  the whole of TERRAIN_SCENE_NODE::height
//@ height_setup 0x190CD40 0xF9   TERRAIN_SCENE_NODE::register_needed from its start to its first return (ret 0Ch): stores this+794h and this+1E8h
//@ height_node  0x18D14B0 0x1E   the node's destructor: mov dword ptr [esi], <the function table> at +0Bh
#include "base.h"
#include "height.sites.h"
#include <xmmintrin.h>

#define AT(p, off, type) (*(type *)((uint8_t *)(p) + (off)))

// the game's own functions and objects, as height() calls and names them (addresses from its verified code)
static float(__thiscall *game_height)(uint8_t *node, const float *pos, uintptr_t lock);
static void(__thiscall *game_setup)(uint8_t *node, void *setup, uintptr_t a, uintptr_t b);
static uintptr_t(__thiscall *game_off)(void *);        // +13h: a global switch; set: height() returns 0 at once
static uint8_t *(__thiscall *game_map)(uint8_t *);     // +46h: TERRAIN_SETUP::battle_map()
static uintptr_t(__thiscall *game_campaign)(void *);   // +4Dh: BATTLE_TILE_MAP::is_campaign()
static float(__thiscall *game_ydiv)(void *);           // +5Fh: a global float; on the campaign map y is divided by it
static void *g_off, *g_ydiv, ****g_context;            // their objects (+0Fh, +5Bh) and the pointer to the graphics context (+F1h)

// Everything height() reads itself on the campaign path, besides x and y; and the floating-point modes it computes
// under (x87 control word, MXCSR without its flag bits). A remembered answer is only good for the same values.
struct state { void *node, *td, *map, *root, *tiles; uint32_t ydiv, modes; };
struct entry { uint32_t x, y, h, gen; };   // valid while gen == g_gen
enum { SLOTS = 1 << 16 };
static struct entry *g_table;
static struct state g_state;
static uint32_t g_gen = 1;
static LONG g_seen;
static volatile LONG g_setups, g_in_setup;   // register_needed calls finished / running, on any thread
static volatile DWORD g_main;                // the thread that runs the game's main loop

static void on_frame(void) { g_main = GetCurrentThreadId(); }

static void __thiscall setup(uint8_t *node, void *terrain_setup, uintptr_t a, uintptr_t b) {
    InterlockedIncrement(&g_in_setup);
    game_setup(node, terrain_setup, a, b);
    InterlockedIncrement(&g_setups);
    InterlockedDecrement(&g_in_setup);
}

static float __thiscall height(uint8_t *node, const float *pos, uintptr_t lock) {
    uint8_t *td, *map;
    void ***context;
    // not remembered: other threads (the table has no lock), the cases in which the game's function returns at once or
    // would fault, battles, and the water branch (context switch +2C4h on and this+128h set: it reads more)
    if (GetCurrentThreadId() != g_main || g_in_setup || (game_off(g_off) & 0xFF) || !(td = AT(node, 0x794, uint8_t *)) || !(map = game_map(td)) ||
        !(game_campaign(map) & 0xFF) || AT(node, 0x1E8, uint8_t *) != map || !(context = *g_context) ||
        ((((uintptr_t(__thiscall *)(void *))(*context)[0x2C4 / 4])(context) & 0xFF) && AT(node, 0x128, void *)))
        return game_height(node, pos, lock);
    uint16_t cw;
    __asm__("fnstcw %0" : "=m"(cw));
    float ydiv = game_ydiv(g_ydiv), h;
    struct state now = {node, td, map, AT(AT(AT(node, 0x79C, uint8_t *), 0x18, uint8_t *), 0x14, void *), AT(map, 8, void *), 0,
                        (uint32_t)cw << 16 | (_mm_getcsr() & 0xFFC0)};
    memcpy(&now.ydiv, &ydiv, 4);
    LONG setups = g_setups;
    if (setups != g_seen || memcmp(&now, &g_state, sizeof now)) {   // every remembered answer is forgotten
        g_seen = setups, g_state = now;
        if (!++g_gen) memset(g_table, 0, SLOTS * sizeof *g_table), g_gen = 1;
    }
    uint32_t x, y, gen = g_gen;
    memcpy(&x, &pos[0], 4), memcpy(&y, &pos[1], 4);
    struct entry *e = &g_table[(x * 0x9E3779B1u ^ y * 0x85EBCA77u) >> 16];
    if (e->gen == gen && e->x == x && e->y == y) return memcpy(&h, &e->h, 4), h;
    h = game_height(node, pos, lock);
    e->x = x, e->y = y, e->gen = gen;   // gen from before the call: an answer from before a change is never valid after it
    memcpy(&e->h, &h, 4);
    return h;
}

int height_install(void) {
    uint8_t *h = site(&S_height), *s = site(&S_height_setup), *d = site(&S_height_node);
    if (!h || !s || !d) return 0;
    void **table = AT(d, 0xD, void **), *to;
    if (table[25] != h || table[21] != s) return say("height cache: the terrain's function table is not the known one - not installed"), 0;
    if (!(g_table = VirtualAlloc(NULL, SLOTS * sizeof *g_table, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
        return say("height cache: no memory for its table - not installed"), 0;
    game_height = (void *)h, game_setup = (void *)s;
    game_off = call_target(h + 0x13), game_map = call_target(h + 0x46), game_campaign = call_target(h + 0x4D), game_ydiv = call_target(h + 0x5F);
    g_off = AT(h, 0xF, void *), g_ydiv = AT(h, 0x5B, void *), g_context = AT(h, 0xF1, void ****);
    each_frame(on_frame);
    to = setup, poke(&table[21], &to, sizeof to);   // first: changes are seen before anything is remembered
    to = height, poke(&table[25], &to, sizeof to);
    say("height cache installed (cache)");
    return 1;
}
