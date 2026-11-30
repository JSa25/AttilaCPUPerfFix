// Culling: small parts of far-away soldiers (belts, quivers, gauntlets, bridles) are not drawn once they would be only
// a few pixels tall; helmets, heads and hair have a smaller threshold of their own, parts 1 m or more across are always
// drawn. The game culls per model, never per part, so with a unit mod of many small parts the draw items of far ranks
// are the largest cost of a battle frame. The rule is the 32-bit rebuild's (rewrite/enginefix32/src/cull.c).
//
// In the game (notes/cull.md, build/cull/facts.py): WARSCAPE::RIGID_SCENE_NODE_V2::add_instance (reached only through
// slot +0xF8 of its vtable) picks a model's detail level and calls every part's own add_instance (vt+0x218) in two
// loops: the level's parts, then the next level's while it fades in. A part's add_instance may return without drawing
// (a soldier mesh's does when the parameters hold no pose), so a part left out here is a case the game already has.
// Each loop's instructions that load the part now jump to a stub, which asks the rule and either goes on or jumps to
// that loop's own "next part" block (loop 2: the very place the game's own filter sends a part it leaves out). What
// the game reads afterwards of the registers a call may change (build/cull/live.py): only the flags of the compare
// just before each site (the stub makes that compare again), and in loop 2 rax (the part count) and rsi (the level),
// which the stub keeps. What the rule reads, as the function holds it between its calls:
//   r15          the RIGID_PARAMS in effect: +0x28 the pose (0: not an animated model), +0xE8 a distance given by the
//                caller, or the "none" value the function compares it with (FLT_MAX)
//   [rsp+0xA8]   the node: +0xE94 its detail scale (camera field of view / the node's default one, 1.0 without)
//   [rsp+0x3A0]  the squared distance from the camera to the model, as the function measured it (sqrtf, squared)
//   part +0x28   1: its box is set; +0x2C the box, min xyz then max xyz in metres (the model loaders write both)
// A given distance is the caller's choice of detail level, not where the model is (the imposter texture's 500 and 0,
// ships): parts are only left out on a distance the function measured itself.
//@ add_instance 0x33F2690 0x16EB   the whole function: frame, registers and loops as described above
//@ part_box     0x342178F 0x97     RIGID_MODEL_LOADER_V2::load_string: a mesh's box from the file's two corners, then byte +0x28 = 1
#include "base.h"
#include "cull.sites.h"

static volatile LONG g_on;         // cull_level: 0 off
static float g_px = 16.0f;         // the level's threshold
static const float PX[4] = {0, 16, 22, 28};   // off, light, normal, strong (the 32-bit's, as tuned in game)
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

// 1: this part is not drawn. frame: the game function's stack pointer; params: its r15.
__attribute__((used)) GAME_CALL static int cull_skip(const uint8_t *part, const uint8_t *frame, const uint8_t *params) {
    struct counts *c = t_counts ? t_counts : my_counts();
    c->parts++;
    if (!g_on) return 0;
    if (!*(void *const *)(params + 0x28)) return 0;   // no pose: a prop, a building
    if (*(const uint32_t *)(params + 0xE8) != g_none) return c->forced++, 0;
    if (!part[0x28]) return 0;
    const float *b = (const float *)(part + 0x2C);
    float dx = b[3] - b[0], dy = b[4] - b[1], dz = b[5] - b[2], across2 = dx * dx + dy * dy + dz * dz;
    if (!(across2 < 1.0f)) return 0;   // spears, bodies, horses shape the silhouette (and wind-moved trees are "animated" too)
    // helmets, faces, hair, beards: a box centred over the body at head height (the rule as it was tuned in game)
    float cx = (b[0] + b[3]) * 0.5f, cy = (b[1] + b[4]) * 0.5f, cz = (b[2] + b[5]) * 0.5f;
    int head = __builtin_fabsf(cx) < 0.25f && __builtin_fabsf(cz) < 0.3f && cy > 1.4f && cy < 2.1f;
    // on screen: across * PX_AT_1M / (scale * distance), the distance the game's own detail pick uses
    float t = (head ? HEAD_PX : g_px) * *(const float *)(*(const uint8_t *const *)(frame + 0xA8) + 0xE94) * (1.0f / PX_AT_1M);
    if (!(across2 < t * t * *(const float *)(frame + 0x3A0))) return 0;
    c->skipped++;
    return 1;
}

// Loop 1, entered with rax = the level's part array, r13 = the part's index; loop 2 with rsi = the level, rcx = the
// index, rax = the level's part count. rsp is the function's, 16-aligned (6 pushes + 0x3D8).
void *g_cull_back1, *g_cull_next1, *g_cull_back2, *g_cull_next2;   // global: read by the stubs only
__attribute__((naked)) static void cull_stub1(void) {
    __asm__("movq (%rax,%r13,8), %r14\n movq %r14, %rdi\n movq %rsp, %rsi\n movq %r15, %rdx\n call cull_skip\n"
            "testl %eax, %eax\n jnz 1f\n"
            "cmpl $0, 0xB0(%rsp)\n movl $1, %eax\n jmp *g_cull_back1(%rip)\n"   // the game's compare at +0x810 again: cmove reads it
            "1: jmp *g_cull_next1(%rip)\n");
}
__attribute__((naked)) static void cull_stub2(void) {
    __asm__("movq 0x30(%rsi), %rdx\n movq (%rdx,%rcx,8), %rbp\n pushq %rax\n pushq %rsi\n"
            "movq %rbp, %rdi\n leaq 16(%rsp), %rsi\n movq %r15, %rdx\n call cull_skip\n"
            "testl %eax, %eax\n popq %rsi\n popq %rax\n jnz 1f\n"
            "cmpl $0, 0xA4(%rsp)\n jmp *g_cull_back2(%rip)\n"                     // the game's compare at +0xE70 again: je reads it
            "1: jmp *g_cull_next2(%rip)\n");
}

void cull_level(int level) {
    level = (unsigned)level < 4 ? level : 0;
    if (level) g_px = PX[level];
    InterlockedExchange(&g_on, level > 0);
}

int cull_install(void) {
    uint8_t *f = site(&S_add_instance);
    if (!f || !site(&S_part_box)) return 0;   // site() has said why
    g_counts = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, SLOTS * sizeof *g_counts);
    if (!g_counts) return say("unit detail cull: no memory - not installed"), 0;
    int32_t d;
    memcpy(&d, f + 0x46C, 4);   // ucomiss xmm1, [none] at +0x469 (7 bytes)
    g_none = *(const uint32_t *)(f + 0x470 + d);
    g_cull_back1 = f + 0x828, g_cull_next1 = f + 0xDD7;
    g_cull_back2 = f + 0xE83, g_cull_next2 = f + 0x155A;
    // mov r14,[rax+r13*8]; mov eax,1  and  mov rdx,[rsi+30h]; mov rbp,[rdx+rcx*8]: no relative operand, no jump into them
    jump(f + 0x81F, cull_stub1, 9);
    jump(f + 0xE7B, cull_stub2, 8);
    int in = (f[0x81F] == 0xE9) + (f[0xE7B] == 0xE9);   // jump() says why when it could not
    if (in) say("unit detail cull installed%s: small parts of far-away soldiers can be left out (helmets and heads are kept longer)",
                in == 2 ? "" : " in one of its two loops");
    return in == 2 ? 1 : in ? 2 : 0;
}
