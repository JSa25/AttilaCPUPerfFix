// Culling: small parts of far-away soldiers (belts, quivers, gauntlets, bridles) are not drawn once they would be only
// a few pixels tall; helmets, heads and hair have a smaller threshold of their own, parts 1 m or more across are always
// drawn. The game culls per model, never per part, so with a unit mod of many small parts the draw items of far ranks
// are the largest cost of a battle frame.
//
// In the game: WARSCAPE::RIGID_SCENE_NODE_V2::add_instance (reached only through its vtable) picks a model's detail
// level and calls every part's own add_instance in two loops: the level's parts, then the next level's while it fades
// in. A part's add_instance may return without drawing (a soldier mesh's does when the parameters hold no pose), so a
// part left out here is a case the function already has. Each loop's instruction that loads the part now jumps to a
// stub, which either goes on or jumps to the loop's own "next part" block, where the game reloads every register it
// uses (build/cull/live.py: after either way out nothing of eax, ecx, edx, the flags, xmm0-7 or the x87 stack is read
// before it is written, in both builds). What the rule reads, all from the function's stack frame and the part:
//   frame +0x3C  the RIGID_PARAMS in effect: +0x1C the pose (0: not an animated model), +0xA4 a distance given by the
//                caller, or the "none" value the function itself compares it with (FLT_MAX)
//   frame +0x40  the node: +0xC30 its detail scale (camera field of view / the node's default one, 1.0 without)
//   frame +0x1AC the squared distance from the camera to the model, as the function measured it for its detail pick
//   part  +0x18  1: its box is set; +0x1C the box, min xyz then max xyz in metres (the game's own getter reads the same)
// A given distance is the caller's choice of detail level, not where the model is: IMPOSTER_SCENE_NODE::render_rt draws
// soldiers for the imposter texture with 500 (and with 0); the old fix culled on such numbers up to 250 and riders lost
// parts. So parts are only left out on a distance the function measured itself.
//@ add_instance 0x17F61A0 0x1024   the whole function: frame, registers and loops as described above
//@ part_box     0x174E9A0 0x16     the mesh's box getter: cmp byte [this+18h],0 ... lea eax,[this+1Ch]
#include "base.h"
#include "cull.sites.h"

volatile LONG g_partcull_on = 1;   // the loader's culling_choose: [tuning] culling=, the F8 panel
float g_partcull_px = 22.0f;       // the threshold of the choice (16 light, 22 normal, 28 strong)
#define HEAD_PX 9.0f               // the most without pop-in in game: above it a bare head shows where a vanilla helmet was
// The thresholds' unit as they were tuned in game: a part 1 m across, 1 m away, at the default field of view = 2607
// (2160 / (2 tan 22.5 deg)). The same at every screen resolution, so the look does not change with the screen.
#define PX_AT_1M 2607.0f

// counters for the F8 panel, one cache line a thread (the part loops run on the game's worker threads at once)
enum { SLOTS = 64 };
struct counts { unsigned parts, skipped, forced, pad[13]; };
static struct counts *g_counts;
static volatile LONG g_threads;
static __thread struct counts *t_counts;
static uint32_t g_none;            // the function's "no distance given" value, as bits

__attribute__((noinline)) static struct counts *my_counts(void) {   // a thread's first part
    // slots go round: with more than 64 threads alive two share one, and its counts may miss steps
    return t_counts = &g_counts[(unsigned)(InterlockedIncrement(&g_threads) - 1) % SLOTS];
}

void partcull_counts(unsigned *parts, unsigned *skipped) {
    *parts = *skipped = 0;
    for (int i = 0; g_counts && i < SLOTS; i++) *parts += g_counts[i].parts, *skipped += g_counts[i].skipped;
}
// parts of animated models that came with a distance of the caller's choosing, which are left alone
unsigned partcull_forced(void) {
    unsigned n = 0;
    for (int i = 0; g_counts && i < SLOTS; i++) n += g_counts[i].forced;
    return n;
}

// 1: this part is not drawn. frame: the game function's stack pointer as it is between its calls.
__attribute__((regparm(2), used)) static int cull_skip(const uint8_t *part, const uint8_t *frame) {
    struct counts *c = t_counts ? t_counts : my_counts();
    c->parts++;
    if (!g_partcull_on) return 0;
    const uint8_t *params = *(const uint8_t *const *)(frame + 0x3C);
    if (!*(const uint32_t *)(params + 0x1C)) return 0;   // no pose: a prop, a building
    if (*(const uint32_t *)(params + 0xA4) != g_none) return c->forced++, 0;
    if (!part[0x18]) return 0;
    const float *b = (const float *)(part + 0x1C);
    float dx = b[3] - b[0], dy = b[4] - b[1], dz = b[5] - b[2], across2 = dx * dx + dy * dy + dz * dz;
    if (!(across2 < 1.0f)) return 0;   // spears, bodies, horses shape the silhouette (and wind-moved trees are "animated" too)
    // helmets, faces, hair, beards: a box centred over the body at head height (the rule as it was tuned in game)
    float cx = (b[0] + b[3]) * 0.5f, cy = (b[1] + b[4]) * 0.5f, cz = (b[2] + b[5]) * 0.5f;
    int head = __builtin_fabsf(cx) < 0.25f && __builtin_fabsf(cz) < 0.3f && cy > 1.4f && cy < 2.1f;
    // on screen: across * PX_AT_1M / (scale * distance), the distance the game's own detail pick uses
    float t = (head ? HEAD_PX : g_partcull_px) * *(const float *)(*(const uint8_t *const *)(frame + 0x40) + 0xC30) * (1.0f / PX_AT_1M);
    if (!(across2 < t * t * *(const float *)(frame + 0x1AC))) return 0;
    c->skipped++;
    return 1;
}

// Entered with eax = the level's part array, ecx = the part's index, as the replaced instructions found them.
void *g_cull_back1, *g_cull_next1, *g_cull_back2, *g_cull_next2;
__attribute__((naked)) static void cull_stub1(void) {   // one argument of the loop's first call is on the stack already
    __asm__("movl (%eax,%ecx,4), %ebx\n movl %ebx, %eax\n leal 4(%esp), %edx\n call _cull_skip\n testl %eax, %eax\n jnz 1f\n"
            "movl 0x44(%esp), %ecx\n jmp *_g_cull_back1\n"
            "1: addl $4, %esp\n jmp *_g_cull_next1\n");
}
__attribute__((naked)) static void cull_stub2(void) {
    __asm__("movl (%eax,%ecx,4), %ebx\n movl %ebx, %eax\n movl %esp, %edx\n call _cull_skip\n testl %eax, %eax\n jnz 1f\n"
            "movl 0x74(%esp), %eax\n jmp *_g_cull_back2\n"
            "1: jmp *_g_cull_next2\n");
}

int cull_install(void) {
    uint8_t *f = site(&S_add_instance);
    if (!f || !site(&S_part_box)) return 0;   // site() has said why
    g_counts = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, SLOTS * sizeof *g_counts);
    if (!g_counts) return say("unit detail cull: no memory - not installed"), 0;
    g_none = **(uint32_t **)(f + 0xE6);   // ucomiss xmm0, [none] at +0xE3
    g_cull_back1 = f + 0x3E1, g_cull_next1 = f + 0x960;
    g_cull_back2 = f + 0x9AA, g_cull_next2 = f + 0xE7E;
    // each replaces  mov ebx,[eax+ecx*4]  and one  mov reg,[esp+N]  (7 bytes, no relative operand, no jump into them)
    jump(f + 0x3DA, cull_stub1, 7);
    jump(f + 0x9A3, cull_stub2, 7);
    say("unit detail cull on: small parts of far-away soldiers are not drawn (helmets and heads are kept longer)");
    return 1;
}
