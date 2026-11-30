// Two fixes in the loops that draw a battle's lists of soldiers and other models, and in three loops that feed them.
//
// Draw batching: soldiers in a melee are drawn in batches again instead of one by one (slowest 10 s of a battle 46.6 ->
// 69.6 fps). Each item of a list carries a value that picks the shader of its mesh (0, or in a melee mostly another);
// the loop keeps the last item's value in state+14h and hands it to the mesh (mesh+44h), whose technique lookup
// (vtable +60h) and shader set-up (+68h) read it. Four of the loops call an item "the same as the last" only while
// state+14h is 0, and clear it before every item, so each item with another value ends the batch and sets its mesh up
// twice. Here "the same" also holds when the item's value is the one in state+14h, and state+14h is cleared only when
// the mesh is set up again. The game's three loops for the other views (view_a/b/c below, same lists, same field)
// have always kept equal values in one batch.
//
// Prefetch: the loops walk an array of item pointers and wait for memory at the first read of each item. While item i
// is handled, the lines the loop will read of item i+4 (i+8 in the last three) are asked for. Nothing is read through
// an item pointer and no array slot is read that is not below the loop's own end.
//
// In the game (the same code in both builds; no jump or pointer from elsewhere leads into the bytes changed here):
//@ loop_w     0x17B0400 0x5E2   soldiers; thiscall (state, list, view, i, end); edi list, ebx i, [ebp+18h] end; value at item+0ECh
//@ loop_a     0x17B0F80 0x2CD   thiscall on the mesh (state, list, i, end); eax list, ebp i, [esp+30h] end; value at item+3Ch
//@ loop_b     0x17B1250 0x2CD   as loop_a; value at item+40h
//@ loop_c     0x17B1520 0x2C8   as loop_a, item in ebp; value at item+3Ch
//@ view_a     0x17AF720 0x4EC   loop_a's lists in the other views; [ebp+0Ch] list, ecx i, [ebp+18h] end; reads item+3Ch, +0C0h
//@ view_b     0x17AFC10 0x37E   loop_b's; reads item+40h
//@ view_c     0x17AFF90 0x46A   loop_c's; reads item+3Ch
//@ anim       0x182E080 0x310   animation rows; eax list, ecx i, [esp+58h] end; reads item+60h, writes item+5Ch and +0A4h
//@ copy_a     0x17DAB80 0x2F    copies item+74h.. into the instance buffer; edi this ([+4] list), esi i, [ebx+4] end
//@ copy_a_end 0x17DABB4 0x0F    its loop end (the memcpy call between the two is another part's: it is not named here)
//@ copy_b     0x182C990 0x3D    copies item+0..; [ebp+84h] array, esi i, ebx end
#include "base.h"
#include "passes.sites.h"

// ---- draw batching
// At `cmp` in each loop: cmp dword [esi+14h],0; jne +0Dh, with esi the state, the item in eax (ebp in loop_c), "same" at
// cmp+6 and "different" at cmp+13h; eax is written on both ways before it is read. At `reset`: mov dword [esi+14h],0;
// test al,al; je rel32, with al 0 on the "same" way. `field` is where the loop's own later compare reads the value.
static const struct { struct site *s; uint16_t cmp, reset; uint8_t item; uint32_t field; } LOOP[4] = {
    {&S_loop_w, 0x66, 0xBF, 0x80, 0xEC}, {&S_loop_a, 0x59, 0xB2, 0x80, 0x3C}, {&S_loop_b, 0x59, 0xB2, 0x80, 0x40}, {&S_loop_c, 0x59, 0xB2, 0x85, 0x3C}};

int batch_install(void) {
    uint8_t *f[4], *code;
    for (int i = 0; i < 4; i++) f[i] = site(LOOP[i].s);   // all four are asked: each that differs gets its log line
    if (!f[0] || !f[1] || !f[2] || !f[3] || !(code = stub(NULL, 4 * 32))) return 0;   // all four loops or none
    for (int i = 0; i < 4; i++) {
        uint8_t *c = f[i] + LOOP[i].cmp, *r = f[i] + LOOP[i].reset, *s = code + 32 * i;
        uint8_t same[32] = {0x83, 0x7E, 0x14, 0x00,                // cmp dword [esi+14h],0
                            0x75, 0x05,                            // jne compare
                            0xE9, 0, 0, 0, 0,                      // jmp "same" (the game's own test, the common way)
                            0x8B, LOOP[i].item, 0, 0, 0, 0,        // compare: mov eax,[item+field]
                            0x3B, 0x46, 0x14,                      // cmp eax,[esi+14h]
                            0x75, 0x05};                           // jne +5; jmp "same"; jmp "different"
        memcpy(same + 13, &LOOP[i].field, 4);
        memcpy(s, same, sizeof same);
        jump(s + 6, c + 6, 5);
        jump(s + 22, c + 6, 5);
        jump(s + 27, c + 0x13, 5);
        // test al,al; je (the game's target); mov dword [esi+14h],0: the game's three instructions with the store last.
        // Alone this changes nothing (on the "same" way state+14h is 0 already), so it goes in before the jump.
        uint8_t keep[15] = {0x84, 0xC0, 0x0F, 0x84, 0, 0, 0, 0, 0xC7, 0x46, 0x14, 0, 0, 0, 0};
        int32_t rel;
        memcpy(&rel, r + 11, 4);
        rel += 7;
        memcpy(keep + 4, &rel, 4);
        poke(r, keep, sizeof keep);
        jump(c, s, 6);
    }
    say("batch fix installed: draw items with equal variant values now share batches (4 pass loops)");
    return 1;
}

// ---- prefetch
// One per loop: the bytes at `at` (whole instructions that only load registers, nothing relative) move to a stub, after
// `code`, which uses one register the moved instructions overwrite without reading it, and the flags, which the loop
// sets anew before it reads them. Each `at` is entered from the instruction before it and by the loop's one jump back
// (anim's goes to the compare before `at`); no jump lands inside the moved bytes.
#define T0(...) 0x0F, 0x18, __VA_ARGS__   /* prefetcht0 */
static const struct fetch { struct site *s, *also; uint16_t at; uint8_t len, n, code[30]; } FETCH[9] = {
    // loop_w: eax free
    {&S_loop_w, NULL, 0x50, 6, 18, {0x8D, 0x43, 0x04, 0x3B, 0x45, 0x18,   // lea eax,[ebx+4]; cmp eax,[ebp+18h]
                                    0x73, 10,                             // jae past
                                    0x8B, 0x47, 0x08,                     // mov eax,[edi+8]
                                    0x8B, 0x44, 0x98, 0x10,               // mov eax,[eax+ebx*4+10h]
                                    T0(0x08)}},                           // [eax]: the item's first field is what the loop reads
    // loop_a, loop_c: edi free
#define LIST_IN_EAX {0x8D, 0x7D, 0x04, 0x3B, 0x7C, 0x24, 0x30,   /* lea edi,[ebp+4]; cmp edi,[esp+30h] */ \
                     0x73, 11,                                   /* jae past */ \
                     0x8B, 0x78, 0x08,                           /* mov edi,[eax+8] */ \
                     0x8B, 0x7C, 0xAF, 0x10,                     /* mov edi,[edi+ebp*4+10h] */ \
                     T0(0x4F, 0x3C)}                             /* [edi+3Ch] */
    {&S_loop_a, NULL, 0x40, 6, 20, LIST_IN_EAX},
    {&S_loop_c, NULL, 0x40, 6, 20, LIST_IN_EAX},
    // view_a, view_b, view_c: eax free
#define LIST_IN_FRAME(n, ...) {0x8D, 0x41, 0x04, 0x3B, 0x45, 0x18,   /* lea eax,[ecx+4]; cmp eax,[ebp+18h] */ \
                               0x73, n,                              /* jae past */ \
                               0x8B, 0x45, 0x0C, 0x8B, 0x40, 0x08,   /* mov eax,[ebp+0Ch]; mov eax,[eax+8] */ \
                               0x8B, 0x44, 0x88, 0x10, __VA_ARGS__}  /* mov eax,[eax+ecx*4+10h] */
    {&S_view_a, NULL, 0xD5, 6, 29, LIST_IN_FRAME(21, T0(0x48, 0x3C), T0(0x88, 0xC0, 0, 0, 0))},   // [eax+3Ch], [eax+0C0h]
    {&S_view_b, NULL, 0xD2, 6, 22, LIST_IN_FRAME(14, T0(0x48, 0x40))},                             // [eax+40h]
    {&S_view_c, NULL, 0xD5, 6, 22, LIST_IN_FRAME(14, T0(0x48, 0x3C))},                             // [eax+3Ch]
    // anim: esi free. The loop can stop before its end, so the slot read ahead may be one it never reaches.
    {&S_anim, NULL, 0x5A, 9, 27, {0x8D, 0x71, 0x08, 0x3B, 0x74, 0x24, 0x58,   // lea esi,[ecx+8]; cmp esi,[esp+58h]
                                  0x73, 18,                                   // jae past
                                  0x8B, 0x70, 0x08,                           // mov esi,[eax+8]
                                  0x8B, 0x74, 0x8E, 0x20,                     // mov esi,[esi+ecx*4+20h]
                                  T0(0x4E, 0x60), T0(0x8E, 0xA4, 0, 0, 0)}},  // [esi+60h], [esi+0A4h]
    // copy_a: eax free
    {&S_copy_a, &S_copy_a_end, 0x10, 5, 29, {0x8D, 0x46, 0x08, 0x3B, 0x43, 0x04,   // lea eax,[esi+8]; cmp eax,[ebx+4]
                                             0x73, 21,                             // jae past
                                             0x8B, 0x47, 0x04, 0x8B, 0x40, 0x08,   // mov eax,[edi+4]; mov eax,[eax+8]
                                             0x8B, 0x44, 0xB0, 0x20,               // mov eax,[eax+esi*4+20h]
                                             T0(0x48, 0x74), T0(0x88, 0xB4, 0, 0, 0)}},   // [eax+74h], [eax+0B4h]
    // copy_b: eax free
    {&S_copy_b, NULL, 0x13, 8, 24, {0x8D, 0x46, 0x08, 0x3B, 0xC3,         // lea eax,[esi+8]; cmp eax,ebx
                                    0x73, 17,                             // jae past
                                    0x8B, 0x85, 0x84, 0, 0, 0,            // mov eax,[ebp+84h]
                                    0x8B, 0x44, 0xB0, 0x20,               // mov eax,[eax+esi*4+20h]
                                    T0(0x08), T0(0x48, 0x40)}},           // [eax], [eax+40h]
};

int prefetch_install(void) {
    int in = 0;
    for (int i = 0; i < 9; i++) {
        const struct fetch *t = &FETCH[i];
        uint8_t *f = site(t->s), *s;
        if (!f || (t->also && !site(t->also)) || !(s = stub(NULL, t->n + t->len + 5u))) continue;
        memcpy(s, t->code, t->n);
        memcpy(s + t->n, f + t->at, t->len);
        jump(s + t->n + t->len, f + t->at + t->len, 5);
        jump(f + t->at, s, t->len);
        in++;
    }
    say("loop prefetch: %d of %d render loops prefetch ahead", in, 9);
    return in == 9 ? 1 : in ? 2 : 0;
}
