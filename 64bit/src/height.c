// The terrain height cache. On the campaign map the game asks its terrain for the height at the same points again and
// again, and every query walks the terrain's quadtree and samples the tiles under the point. The game's own thread now
// remembers its last answers (65,536 slots) and gives a repeat its remembered bits.
//
// In the game (Feral's Linux build; class and method names from its symbols; notes/height.md says how each was checked):
// - WARSCAPE::TERRAIN_SCENE_NODE::height(const VECTOR_2 &, bool lock) is slot 26 of the node's function table, its only
//   reference: every call passes through that slot. SysV (node, pos, lock), the float in xmm0. `lock` only holds a mutex
//   around its walk; the result does not depend on it.
// - What an answer depends on besides (x, y), from the function's code: the values it reads itself, which are all
//   compared before a remembered answer is used (struct state, and the cases in which nothing is remembered), and the
//   terrain's data (the node's quadtree, the map's tiles, the TERRAIN_SETUP's heights). The node's part of that data is
//   written only inside register_needed(TERRAIN_SETUP *, bool, bool) (slot 22, the one function that stores this+B68h,
//   this+B78h and this+2F0h and changes the tiles' instance data), which also is how the node is given a new
//   TERRAIN_SETUP: every answer is forgotten when it has run, and none is remembered or used while it runs.
// - Battles are left alone: there (is_campaign() false) the function answers from the setup's height field first.
// - The list of quadtree nodes the function leaves at this+B80h is scratch: its other users empty it before they read it.
// - The plugin is installed on the thread that then enters the game (the loader's game_thread): that thread, the one the
//   campaign map asks on, alone uses the table.
//@ height       0x32ED0A0 0x382   the whole of TERRAIN_SCENE_NODE::height
//@ height_setup 0x32E2540 0x2D48  the whole of TERRAIN_SCENE_NODE::register_needed
//@ height_node  0x32DC340 0x16    the node's destructor up to mov qword ptr [r12], <the function table> (imm32 at +12h)
#include "base.h"
#include "height.sites.h"
#include <xmmintrin.h>

#define AT(p, off, type) (*(type *)((uint8_t *)(p) + (off)))
#define RIP(code, disp, end) ((code) + (end) + AT(code, disp, int32_t))   // what a rip-relative operand names

// the game's own functions and objects, as height() calls and reads them (addresses from its verified code)
static float GAME_CALL (*game_height)(uint8_t *node, const float *pos, uintptr_t lock);
static void GAME_CALL (*game_setup)(uint8_t *node, void *setup, uintptr_t a, uintptr_t b);
static uint8_t *GAME_CALL (*game_map)(uint8_t *setup);   // +4Dh: TERRAIN_SETUP::battle_map()
static uint8_t *g_off;     // +17h: byte; set, height() returns 0 at once (terrain_disable_height_tests)
static float *g_ydiv;      // +61h: on the campaign map y is divided by it for the tile sampler (CAMPAIGN_Z_SCALE)
static void ****g_engine;  // +71h: WS_CONTEXT::m_e_engine; its virtual +590h is is_in_editor_mode()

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
static DWORD g_main;                         // the thread that runs the game

static GAME_CALL void setup(uint8_t *node, void *terrain_setup, uintptr_t a, uintptr_t b) {
    InterlockedIncrement(&g_in_setup);
    game_setup(node, terrain_setup, a, b);
    InterlockedIncrement(&g_setups);
    InterlockedDecrement(&g_in_setup);
}

static GAME_CALL float height(uint8_t *node, const float *pos, uintptr_t lock) {
    uint8_t *td, *map;
    void ***engine;
    // not remembered: other threads (the table has no lock), the cases in which the game's function returns at once or
    // would fault, battles, and the editing branch (editor mode and this+1D0h set: it reads more)
    if (GetCurrentThreadId() != g_main || g_in_setup || *g_off || !(td = AT(node, 0xB68, uint8_t *)) || !(map = game_map(td)) ||
        !AT(map, 0x8C, uint8_t) || AT(node, 0x2F0, uint8_t *) != map || !(engine = *g_engine) ||
        (((uint8_t GAME_CALL (*)(void *))(*engine)[0x590 / 8])(engine) && AT(node, 0x1D0, void *)))
        return game_height(node, pos, lock);
    uint16_t cw;
    __asm__("fnstcw %0" : "=m"(cw));
    float h;
    struct state now = {node, td, map, AT(AT(AT(node, 0xB78, uint8_t *), 0x20, uint8_t *), 0x18, void *), AT(map, 8, void *), 0,
                        (uint32_t)cw << 16 | (_mm_getcsr() & 0xFFC0)};
    memcpy(&now.ydiv, g_ydiv, 4);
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
    void **table = (void **)(intptr_t)AT(d, 0x12, int32_t), *to;
    if (table[26] != h || table[22] != s) return say("height cache: the terrain's function table is not the known one - not installed"), 0;
    if (!(g_table = VirtualAlloc(NULL, SLOTS * sizeof *g_table, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
        return say("height cache: no memory for its table - not installed"), 0;
    game_height = (void *)h, game_setup = (void *)s, game_map = call_target(h + 0x4D);
    g_off = RIP(h, 0x19, 0x1E), g_ydiv = (float *)RIP(h, 0x65, 0x69), g_engine = (void ****)RIP(h, 0x74, 0x78);
    g_main = GetCurrentThreadId();
    to = (void *)setup, poke(&table[22], &to, sizeof to);   // first: changes are seen before anything is remembered
    to = (void *)height, poke(&table[26], &to, sizeof to);
    say("height cache installed (cache)");
    return 1;
}
