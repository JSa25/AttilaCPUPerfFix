// Two fixes in the loops that draw a battle's lists of models, and in the loop that gives soldiers their animation rows.
//
// Draw batching: decals, decal dirt, cloth and campaign vegetation in the shadow and depth passes are drawn in batches
// again instead of one by one. Each item of a list carries a value that picks the shader of its mesh; the loop keeps
// the running batch's value in the tracker (+20h) and hands it to the mesh (+60h), whose technique lookup (vtable
// +0B0h) reads it. The loop calls an item "the same as the last" only while that value is 0, and clears it before
// every item, so every item with another value ends the batch and sets its mesh up twice. Here "the same" also holds
// when the item's value is the one in the tracker, and that way no longer clears it. The other two loops with this
// fault (soldiers in the main view, rigid parts in the depth passes) are the loader's: its own patch batches them
// (soldier_order.inc, patch_batch_sets), and they are left to it.
//
// Prefetch: the loops walk an array of item pointers and wait for memory at the first read of each item. While item i
// is handled, the line the loop will read of item i+4 (i+8 in the animation loop) is asked for. Nothing is read
// through an item pointer, and no array slot is read that is not below the loop's own end.
//
// In the game (notes/passes.md; tools/passes_check.py reads every fact below from the game file):
//@ veg_d    0x351FBE0 0x4CF   RIGID_MESH::add_list_instances_depth<RIGID_CAMPAIGN_VEGETATION_INSTANCE>; tracker rbx, list r13, i r14, end [rsp+50h]; value item+44h
//@ dirt_d   0x3526270 0x4C5   ...<RIGID_DECAL_DIRT_INSTANCE>, the same code; value item+44h
//@ cloth_d  0x35283D0 0x4CF   ...<RIGID_VERTEX_CLOTH_INSTANCE_V2>, the same code; value item+44h
//@ decal_d  0x3537D00 0x4C5   ...<RIGID_DECAL_INSTANCE>, the same code; value item+40h
// The loader's two, named around its bytes (rigid_jne/rst, sold_jne/rst: the game's bytes, asked only when the
// loader's are not there): list r13, i r12, end [rsp+50h] / list [rsp+0C8h], i rbx, end [rsp+7Ch]
//@ rigid_d   0x3391DE0 0xE4    RIGID_MESH::add_list_instances_depth<RIGID_INSTANCE_V2>, to the loader's jne
//@ rigid_jne 0x3391EC4 0x2
//@ rigid_d2  0x3391EC6 0x11C
//@ rigid_rst 0x3391FE2 0x7
//@ rigid_d3  0x3391FE9 0x2AE
//@ sold_m    0x354BA30 0x173   RIGID_SCENE_NODE_V2::add_list_instances<WEIGHTED_INSTANCE>, to the loader's jne
//@ sold_jne  0x354BBA3 0x2
//@ sold_m2   0x354BBA5 0x17B
//@ sold_rst  0x354BD20 0x8
//@ sold_m3   0x354BD28 0x6B7
// The main view's loops of the same four types and of rigid parts, and the animation rows:
//@ rigid_m  0x33922A0 0x6C8   RIGID_MESH::add_list_instances<RIGID_INSTANCE_V2>; list r15, i rcx, end [rsp+70h]; reads item+44h
//@ veg_m    0x35200B0 0x6D4   ...<RIGID_CAMPAIGN_VEGETATION_INSTANCE>; list r15, i r13, end [rsp+6Ch]; item+44h
//@ dirt_m   0x3526740 0x7F9   ...<RIGID_DECAL_DIRT_INSTANCE>; list rbx, i r12, end [rsp+84h]; item+44h
//@ cloth_m  0x35288A0 0x6D4   ...<RIGID_VERTEX_CLOTH_INSTANCE_V2>; as veg_m
//@ decal_m  0x35381D0 0x557   ...<RIGID_DECAL_INSTANCE>; list r14, i rbp, end [rsp+48h]; item+40h
//@ anim     0x3416D50 0x7F9   WEIGHTED_MESH_ANIMATION_TEXTURE_CACHE::fill_animation_texture; list [rsp+58h], i eax, end [rsp+160h]; item+70h, +0B8h
#include "base.h"
#include "passes.sites.h"

// The loader's two loops: 1 its patch is there (jne and the "same" way's reset are NOPs), 0 the game's bytes (its
// ATTILA_BATCH_SETS=0), -1 something else (site() has said so).
static const struct { struct site *a, *jne, *b, *rst, *c; uint8_t n; const char *name; } HIS[2] = {
    {&S_rigid_d, &S_rigid_jne, &S_rigid_d2, &S_rigid_rst, &S_rigid_d3, 7, "rigid parts, depth"},
    {&S_sold_m, &S_sold_jne, &S_sold_m2, &S_sold_rst, &S_sold_m3, 8, "soldiers, main view"}};
static int his(int i) {
    static const uint8_t nop[8] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    if (!memcmp((void *)HIS[i].jne->at, nop, 2) && !memcmp((void *)HIS[i].rst->at, nop, HIS[i].n)) return 1;
    return site(HIS[i].jne) && site(HIS[i].rst) ? 0 : -1;
}

// ---- draw batching. In each of the four loops (one code, offsets from the function's start): at +0F0h `cmp dword
// [rbx+20h],0; jne +1Ah` with the tracker in rbx and item i in rax, "same" at +0F6h, "different" at +110h, rcx and the
// flags written on both ways before they are read; at +24Dh, on the "same" way with room in the batch, `mov dword
// [rbx+20h],0`. (Its other two clears stay: after a flush, the mesh's set-up or the value compare that follows looks
// the technique up again.)
static const struct { struct site *s; uint8_t field; } LOOP[4] = {{&S_veg_d, 0x44}, {&S_dirt_d, 0x44}, {&S_cloth_d, 0x44}, {&S_decal_d, 0x40}};

int batch_install(void) {
    int in = 0, loader = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t *f = site(LOOP[i].s), *s;
        if (!f || !(s = stub(NULL, 32))) continue;
        uint8_t same[29] = {0x83, 0x7B, 0x20, 0x00,              // cmp dword [rbx+20h],0
                            0x75, 0x05,                          // jne compare
                            0xE9, 0, 0, 0, 0,                    // jmp "same" (the game's own test, the common way)
                            0x8B, 0x48, LOOP[i].field,           // compare: mov ecx,[rax+field]
                            0x3B, 0x4B, 0x20,                    // cmp ecx,[rbx+20h]
                            0x75, 0x05};                         // jne +5; jmp "same"; jmp "different"
        memcpy(s, same, sizeof same);
        jump(s + 6, f + 0xF6, 5);
        jump(s + 19, f + 0xF6, 5);
        jump(s + 24, f + 0x110, 5);
        static const uint8_t nop7[7] = {0x0F, 0x1F, 0x80, 0, 0, 0, 0};
        poke(f + 0x24D, nop7, 7);   // first: alone it changes nothing (the game's "same" way runs with +20h at 0)
        jump(f + 0xF0, s, 6);
        in++;
    }
    for (int i = 0; i < 2; i++) {
        int h = his(i);
        loader += h == 1;
        say(h == 1 ? "batch fix: %s left to the loader's own batching patch"
            : h == 0 ? "batch fix: %s left as the game draws it (the loader's batching patch is off there: ATTILA_BATCH_SETS=0)"
                     : "batch fix: %s is neither the game's nor the loader's code there: left alone", HIS[i].name);
    }
    say("batch fix installed: draw items with equal variant values now share batches (%d of 4 loops; %d more by the loader)", in, loader);
    return in == 4 && loader == 2 ? 1 : in ? 2 : 0;
}

// ---- prefetch. One per loop: the bytes at `at` (whole instructions that only load registers, nothing relative) move
// to a stub, after `code`, which uses one register the moved instructions write before they read it (rax; rcx in the
// animation loop) and the flags, which the loop sets anew before it reads them. Each `at` is entered from the
// instruction before it and by the loop's one jump back; no jump lands inside the moved bytes. `his`: one of the
// loader's two functions (its other stretches and its bytes are checked too), else -1.
#define T0(...) 0x0F, 0x18, __VA_ARGS__   /* prefetcht0 */
#define DEPTH(idx, scale, field) {0x41, 0x8D, idx, 0x04, 0x3B, 0x44, 0x24, 0x50,   /* lea eax,[i+4]; cmp eax,[rsp+50h] */ \
                                  0x73, 13,                                          /* jae past */ \
                                  0x49, 0x8B, 0x45, 0x08,                            /* mov rax,[r13+8] */ \
                                  0x4A, 0x8B, 0x44, scale, 0x20,                     /* mov rax,[rax+i*8+20h] */ \
                                  T0(0x48, field)}                                   /* [rax+field] */
static const struct fetch { struct site *s; int8_t his; uint16_t at; uint8_t len, n, code[40]; } FETCH[12] = {
    {&S_sold_m, 1, 0x140, 8, 29, {0x8D, 0x43, 0x04, 0x3B, 0x44, 0x24, 0x7C,           // lea eax,[rbx+4]; cmp eax,[rsp+7Ch]
                                  0x73, 20,                                           // jae past
                                  0x48, 0x8B, 0x84, 0x24, 0xC8, 0, 0, 0,              // mov rax,[rsp+0C8h]
                                  0x48, 0x8B, 0x40, 0x08,                             // mov rax,[rax+8]
                                  0x48, 0x8B, 0x44, 0xD8, 0x20,                       // mov rax,[rax+rbx*8+20h]
                                  T0(0x08)}},                                         // [rax]: the item's mesh is what the loop reads first
    {&S_rigid_d, 0, 0xC0, 8, 24, {0x41, 0x8D, 0x44, 0x24, 0x04, 0x3B, 0x44, 0x24, 0x50,   // lea eax,[r12+4]; cmp eax,[rsp+50h]
                                  0x73, 13,
                                  0x49, 0x8B, 0x45, 0x08,                                 // mov rax,[r13+8]
                                  0x4A, 0x8B, 0x44, 0xE0, 0x20,                           // mov rax,[rax+r12*8+20h]
                                  T0(0x48, 0x44)}},
    {&S_veg_d, -1, 0xD0, 8, 23, DEPTH(0x46, 0xF0, 0x44)},   // i in r14
    {&S_dirt_d, -1, 0xD0, 8, 23, DEPTH(0x46, 0xF0, 0x44)},
    {&S_cloth_d, -1, 0xD0, 8, 23, DEPTH(0x46, 0xF0, 0x44)},
    {&S_decal_d, -1, 0xD0, 8, 23, DEPTH(0x46, 0xF0, 0x40)},
    {&S_rigid_m, -1, 0x1A0, 8, 22, {0x8D, 0x41, 0x04, 0x3B, 0x44, 0x24, 0x70,                // lea eax,[rcx+4]; cmp eax,[rsp+70h]
                                    0x73, 13,
                                    0x49, 0x8B, 0x47, 0x08,                                 // mov rax,[r15+8]
                                    0x48, 0x8B, 0x44, 0xC8, 0x20,                           // mov rax,[rax+rcx*8+20h]
                                    T0(0x48, 0x44)}},
#define VEG_M {0x41, 0x8D, 0x45, 0x04, 0x3B, 0x44, 0x24, 0x6C,   /* lea eax,[r13+4]; cmp eax,[rsp+6Ch] */ \
               0x73, 13,                                          \
               0x49, 0x8B, 0x47, 0x08,                            /* mov rax,[r15+8] */ \
               0x4A, 0x8B, 0x44, 0xE8, 0x20,                      /* mov rax,[rax+r13*8+20h] */ \
               T0(0x48, 0x44)}
    {&S_veg_m, -1, 0x190, 8, 23, VEG_M},
    {&S_dirt_m, -1, 0x1B0, 8, 27, {0x41, 0x8D, 0x44, 0x24, 0x04, 0x3B, 0x84, 0x24, 0x84, 0, 0, 0,                 // lea eax,[r12+4]; cmp eax,[rsp+84h]
                                   0x73, 13,
                                   0x48, 0x8B, 0x43, 0x08,                                                       // mov rax,[rbx+8]
                                   0x4A, 0x8B, 0x44, 0xE0, 0x20,                                                 // mov rax,[rax+r12*8+20h]
                                   T0(0x48, 0x44)}},
    {&S_cloth_m, -1, 0x190, 8, 23, VEG_M},
    {&S_decal_m, -1, 0x165, 8, 22, {0x8D, 0x45, 0x04, 0x3B, 0x44, 0x24, 0x48,                // lea eax,[rbp+4]; cmp eax,[rsp+48h]
                                    0x73, 13,
                                    0x49, 0x8B, 0x46, 0x08,                                 // mov rax,[r14+8]
                                    0x48, 0x8B, 0x44, 0xE8, 0x20,                           // mov rax,[rax+rbp*8+20h]
                                    T0(0x48, 0x40)}},
    // anim: after its `mov eax,eax` (the index, zero-extended), rcx free. The loop can stop before its end; a slot below
    // it is an array element all the same (both callers' end is the vector's count or a range of it they walk).
    {&S_anim, -1, 0x92, 5, 37, {0x8D, 0x48, 0x08, 0x3B, 0x8C, 0x24, 0x60, 0x01, 0, 0,     // lea ecx,[rax+8]; cmp ecx,[rsp+160h]
                                0x73, 25,
                                0x48, 0x8B, 0x4C, 0x24, 0x58, 0x48, 0x8B, 0x49, 0x08,     // mov rcx,[rsp+58h]; mov rcx,[rcx+8]
                                0x48, 0x8B, 0x4C, 0xC1, 0x40,                             // mov rcx,[rcx+rax*8+40h]
                                T0(0x49, 0x70), T0(0x89, 0xB8, 0, 0, 0)}},               // [rcx+70h], [rcx+0B8h]
};

int prefetch_install(void) {
    int in = 0;
    for (int i = 0; i < 12; i++) {
        const struct fetch *t = &FETCH[i];
        uint8_t *f = site(t->s), *s;
        if (!f || (t->his >= 0 && (!site(HIS[t->his].b) || !site(HIS[t->his].c) || his(t->his) < 0)) || !(s = stub(NULL, t->n + t->len + 5u))) continue;
        memcpy(s, t->code, t->n);
        memcpy(s + t->n, f + t->at, t->len);
        jump(s + t->n + t->len, f + t->at + t->len, 5);
        jump(f + t->at, s, t->len);
        in++;
    }
    say("loop prefetch: %d of %d render loops prefetch ahead", in, 12);
    return in == 12 ? 1 : in ? 2 : 0;
}
