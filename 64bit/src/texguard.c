// The texture guard: stops a crash when a battle, a campaign or the game closes (Sol's players, 2026-11-27: ~TEXTURE
// -> TEXTURE_MANAGER_ENTRY::unregister_texture on a freed entry). The game shares one entry (the loaded file) between
// all texture objects of that file and deletes it when its count of them reaches 0. If the count gets there while a
// texture object still names the entry, that object's destructor later runs into freed memory. Here every texture's
// registration is recorded, and with that:
//   - an entry the game deletes while recorded textures still name it stays (the delete is skipped, the count set back
//     to those textures); their own releases take it to 0 later and the game deletes it then;
//   - a texture whose entry is gone all the same (rebuilt at the same address) skips its release.
// While the game's order is right, every call reaches the game's functions as before. The 32-bit texguard.c's design.
//
// In the game (Feral's Linux build; notes/texguard.md has the listing behind each line):
//   entry: +0x1bc count = textures registered + 1 while the manager holds it (+0xd8 = 1); texture: +0x18 its entry.
//   The count changes in seven functions only (every write of [reg+0x1bc] in .text read, build/texguard/disp_writes.py).
//   Up: the entry's two constructors (6 calls: tg_new_*) and the two register_duplicate (2 calls: tg_dup_*), each for
//   the texture in rsi, whose +0x18 they set if it is 0; the manager's AddRef. Down: tg_unreg (reached only from
//   ~TEXTURE, directly or through tg_munreg) and tg_release (the manager lets go). At 0 both delete through the entry's
//   vtable +8: the deleting destructor tg_del or its two thunks (the only words that name them are the three vtable
//   slots), each of which calls ~TEXTURE_MANAGER_ENTRY and then CA::custom_free.
//   ~TEXTURE (tg_texdtor): for a texture that is not weak (+0x54 = 0), its first use of the entry is the virtual flags
//   call at +0x62 (mov rdi,rbx; call rax: TEXTURE::flags reads the entry); +0x95 is the first instruction after both
//   release calls. No branch of ~TEXTURE lands in those 5 bytes.
//@ tg_new_a1   0x310F6A6 0x17    register_texture: mov rdi,rbx (the new entry); mov rsi,[rsp+90h] (the texture); mov edx; call the first constructor at +0x12
//@ tg_new_a2   0x310FB6C 0x17    the same, second place
//@ tg_new_a3   0x34411EB 0x18    create_persistant_entry (outside the manager): ...; call the first constructor at +0x13
//@ tg_new_b1   0x3110474 0x17    register_texture (other overload): call the second constructor at +0x12
//@ tg_new_b2   0x3110772 0x17    the same, second place
//@ tg_new_b3   0x344162B 0x18    create_persistant_entry (other overload): call the second constructor at +0x13
//@ tg_dup_a1   0x310FD7D 0x17    register_texture: mov rdi,r12 (the entry found); mov rsi,[rsp+90h]; mov edx; call register_duplicate at +0x12
//@ tg_dup_b1   0x31109D5 0x17    register_texture (other overload): call the second register_duplicate at +0x12
//@ tg_ctor_a   0x343EAD0 0x4A8   TEXTURE_MANAGER_ENTRY(TEXTURE&, ...): count = 0 (+0x239), count + 1 (+0x2B1), texture +0x18 = entry if 0
//@ tg_ctor_b   0x343F020 0x48A   the same, other overload (+0x22F, +0x29C)
//@ tg_regdup_a 0x34410F0 0x1A    register_duplicate: count + 1, texture +0x18 = entry if 0
//@ tg_regdup_b 0x3441110 0x1A    the same, other overload
//@ tg_addref   0x3441E20 0x0E    texture_manager_AddRef: count + 1, +0xd8 = 1
//@ tg_release  0x3441E30 0xD5    texture_manager_Release: count - 1, at 0 delete (returns to +0xB4), then +0xd8 = 0
//@ tg_unreg    0x3441F10 0x64    TEXTURE_MANAGER_ENTRY::unregister_texture: the manager first if only it and one texture are left; count - 1, at 0 delete
//@ tg_munreg   0x3112F30 0x143   TEXTURE_MANAGER::unregister_texture: takes the entry out of its table, then tail-jumps to tg_unreg
//@ tg_texdtor  0x3112D30 0x1B2   ~TEXTURE
//@ tg_del      0x3441AB0 0x1B    the deleting destructor: push rbx; mov rbx,rdi; call ~TEXTURE_MANAGER_ENTRY at +4; custom_free
//@ tg_del16    0x3441AD0 0x22    its thunk for the base at +0x10: ...; call ~TEXTURE_MANAGER_ENTRY at +0xB
//@ tg_del24    0x3441B00 0x22    its thunk for the base at +0x18: the same
#include "base.h"
#include "texguard.sites.h"

enum { COUNT = 0x1BC, MANAGED = 0xD8, ENTRY = 0x18 };

// Two tables of the same kind: entry -> {a: its generation, b: recorded textures holding it} and
// texture -> {a: the entry it registered on, b: that entry's generation}. A generation is one construction: an entry
// rebuilt at the address of a freed one is another. Open addressing; 48 KB each when the fix goes in, doubled as the
// game's textures need it, never past 13.5 MB together (393,000 textures, 49,000 entries; more are left to the game).
struct rec { uintptr_t key, a; uint32_t b; };
struct tab { struct rec *r; unsigned bits, used, most; };   // 2^bits slots; most: the bits at full size
static struct tab g_ent = {NULL, 11, 0, 16}, g_tex = {NULL, 11, 0, 19};
static SRWLOCK g_lock = SRWLOCK_INIT;   // the game takes no lock in this code, and which of its threads run it is not known
static uint32_t g_gen;
static uintptr_t g_release_ret;

static void note(const char *fmt, uintptr_t a, uintptr_t b) {   // the guard acted: the first ten times go to the log
    static LONG lines = 10;
    if (InterlockedDecrement(&lines) < 0) return;
    DWORD err = GetLastError();
    say(fmt, a, b);
    SetLastError(err);
}

// Everything from here to the pop runs between a call in the game and the function it meant: integer registers only
// (none of the hooked functions takes a float, and the stubs keep every integer argument register and rax).
#pragma clang attribute push(__attribute__((target("general-regs-only"))), apply_to = function)

static unsigned slots(const struct tab *t) { return 1u << t->bits; }
// Heap addresses come at regular spacings; the high half folded in first, then a multiplication by 2^64 / phi.
static unsigned home(const struct tab *t, uintptr_t key) { return (unsigned)(((uint64_t)(key ^ key >> 15) * 0x9E3779B97F4A7C15ull) >> (64 - t->bits)); }

// The key's record, or the empty slot where it would go (a quarter of the slots or more is always empty: it ends).
static struct rec *slot(const struct tab *t, uintptr_t key) {
    unsigned m = slots(t) - 1, i = home(t, key);
    while (t->r[i].key && t->r[i].key != key) i = (i + 1) & m;
    return &t->r[i];
}
static struct rec *find(const struct tab *t, uintptr_t key) {
    struct rec *r = slot(t, key);
    return r->key ? r : NULL;
}

static int grow(struct tab *t) {
    if (t->bits == t->most) return 0;
    DWORD err = GetLastError();   // the game's last error stays the game's
    struct tab big = {VirtualAlloc(NULL, 2 * (SIZE_T)slots(t) * sizeof(struct rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), t->bits + 1, t->used,
                      t->most};
    if (big.r) {
        for (unsigned i = 0; i < slots(t); i++)
            if (t->r[i].key) *slot(&big, t->r[i].key) = t->r[i];
        VirtualFree(t->r, 0, MEM_RELEASE);
        *t = big;
    } else
        t->most = t->bits;   // no memory: this is its size from now on
    SetLastError(err);
    return big.r != NULL;
}

// The key's record, a new one zeroed. A quarter full, the table doubles (the 32-bit measurement: fuller, a look-up
// takes several probes the CPU cannot predict); at its limit it fills to 3/4. NULL: no room, and what has no record is
// left to the game as if there were no guard.
static struct rec *add(struct tab *t, uintptr_t key) {
    struct rec *r = slot(t, key);
    if (r->key) return r;
    if (t->used >= slots(t) / 4) {
        if (!grow(t) && t->used >= slots(t) / 4 * 3) return NULL;
        r = slot(t, key);
    }
    *r = (struct rec){key, 0, 0};
    t->used++;
    return r;
}

static void del(struct tab *t, struct rec *r) {   // the records after it move up: no gaps, no markers
    unsigned m = slots(t) - 1, i = (unsigned)(r - t->r);
    for (unsigned j = (i + 1) & m; t->r[j].key; j = (j + 1) & m)
        if (((j - home(t, t->r[j].key)) & m) >= ((j - i) & m)) t->r[i] = t->r[j], i = j;
    t->r[i].key = 0;
    t->used--;
}

static struct rec *held(const struct rec *t) {   // the entry texture record t holds a count on, while it is still that entry
    struct rec *e = t->a ? find(&g_ent, t->a) : NULL;
    return e && e->a == t->b ? e : NULL;
}

// The game is about to register texture tex on entry ent. built: ent is being constructed.
__attribute__((used)) static void tg_reg(uintptr_t ent, uintptr_t tex, int built) {
    AcquireSRWLockExclusive(&g_lock);
    struct rec *e = built ? add(&g_ent, ent) : find(&g_ent, ent), *t, *was;
    if (e && built) e->a = ++g_gen, e->b = 0;
    if (e && !*(uintptr_t *)(tex + ENTRY) && (t = add(&g_tex, tex))) {   // the game sets the texture's entry only if it has none
        if ((was = held(t))) was->b--;   // a record left at this address by a texture that never let go
        t->a = ent, t->b = (uint32_t)e->a;
        e->b++;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// ~TEXTURE is about to use and let go of the entry tex names. 1: tex registered on it and it is no longer there.
__attribute__((used)) static int tg_let_go(uintptr_t tex) {
    uintptr_t ent = *(uintptr_t *)(tex + ENTRY);
    int gone = 0;
    AcquireSRWLockExclusive(&g_lock);
    struct rec *t = find(&g_tex, tex), *e;
    if (t) {
        if ((e = held(t))) e->b--;
        gone = !e && t->a == ent;
        del(&g_tex, t);
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (gone) note("texture guard: skipped the release of a texture the game had already freed (%p, texture object %p)", ent, tex);
    return gone;
}

// How many of the textures recorded as holding entry ent still name it. One that does not (its pointer was changed
// behind the guard's back, or its memory is gone) holds nothing from now on and is left to the game.
static unsigned holders(uintptr_t ent, uint32_t gen) {
    unsigned n = 0;
    DWORD err = GetLastError();
    for (struct rec *t = g_tex.r, *end = t + slots(&g_tex); t < end; t++) {
        uintptr_t names;
        if (!t->key || t->a != ent || t->b != gen) continue;
        if (ReadProcessMemory(GetCurrentProcess(), (void *)(t->key + ENTRY), &names, sizeof names, NULL) && names == ent) n++;
        else t->a = 0;
    }
    SetLastError(err);
    return n;
}

// A deleting destructor is about to destroy ent. frame[0]: where the call returns to (into the deleting destructor),
// frame[1]: its saved rbx, frame[2]: where it returns to. 1: textures still hold it.
__attribute__((used)) static int tg_destroy(uintptr_t ent, const uintptr_t *frame) {
    unsigned n = 0, recorded = 0;
    AcquireSRWLockExclusive(&g_lock);
    struct rec *e = find(&g_ent, ent);
    if (e && e->b) recorded = e->b, n = e->b = holders(ent, (uint32_t)e->a);   // only when the game's order went wrong
    // The manager's own reference still counts, unless this is the manager letting go (it clears its flag after the delete).
    if (n) *(int32_t *)(ent + COUNT) = (int32_t)(n + (frame[2] != g_release_ret && *(uint8_t *)(ent + MANAGED)));
    else if (e) del(&g_ent, e);   // gone: textures that still name it skip their release
    ReleaseSRWLockExclusive(&g_lock);
    if (n) note("texture guard: kept a texture the game deleted while %u texture object(s) still used it (deleted by the game's code at %p)", n, frame[2]);
    else if (recorded)   // the records were wrong, the game was right: worth knowing, since each such delete costs a pass over the table
        note("texture guard: %u texture object(s) recorded on a texture the game deleted no longer named it (%p) - left to the game", recorded, ent);
    return n != 0;
}

#pragma clang attribute pop

// ---- the stubs: called in place of a game function with its registers and stack, they end by jumping to it (it
// returns to the game's call) or by returning the way the guard's decision needs. The flags and every register the C
// functions above may change are kept (rax: the target of ~TEXTURE's virtual call); ten pushes and 40 bytes keep rsp
// 16-aligned for the C call (32 of them: the Windows convention's shadow space).
void *tg_ctor_a, *tg_ctor_b, *tg_regdup_a, *tg_regdup_b, *tg_dtor;   // the game's functions (not static: the stubs' assembly names them)
#define SAVE "pushfq\n push %rax\n push %rcx\n push %rdx\n push %rsi\n push %rdi\n push %r8\n push %r9\n push %r10\n push %r11\n sub $40, %rsp\n"
#define LOAD "add $40, %rsp\n pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdi\n pop %rsi\n pop %rdx\n pop %rcx\n pop %rax\n popfq\n"
#define REG(built, to) __asm__(SAVE "mov %rdi, %rcx\n mov %rsi, %rdx\n mov $" #built ", %r8d\n call tg_reg\n" LOAD "jmp *" #to "(%rip)\n")
__attribute__((naked, used)) static void stub_new_a(void) { REG(1, tg_ctor_a); }   // rdi = the entry being built, rsi = the texture
__attribute__((naked, used)) static void stub_new_b(void) { REG(1, tg_ctor_b); }
__attribute__((naked, used)) static void stub_dup_a(void) { REG(0, tg_regdup_a); }
__attribute__((naked, used)) static void stub_dup_b(void) { REG(0, tg_regdup_b); }
// In place of ~TEXTURE's `mov rdi,rbx; call rax` (rbx = the texture, rax = its flags function). Gone: back to ~TEXTURE
// at +0x95, past both release calls, 0x2E bytes after this call's own return address (the flags are dead there).
__attribute__((naked, used)) static void stub_let_go(void) {
    __asm__("mov %rbx, %rdi\n" SAVE "mov %rbx, %rcx\n call tg_let_go\n test %eax, %eax\n jnz 1f\n" LOAD "jmp *%rax\n"
            "1:" LOAD "addq $0x2E, (%rsp)\n ret\n");
}
// The deleting destructor's call of ~TEXTURE_MANAGER_ENTRY (rdi = the entry; on the stack: this call's return, the
// saved rbx, the deleting destructor's return). Kept: back to its caller as it returns itself (rbx restored) with
// nothing destroyed or freed.
__attribute__((naked, used)) static void stub_destroy(void) {
    __asm__(SAVE "mov %rdi, %rcx\n lea 120(%rsp), %rdx\n call tg_destroy\n test %eax, %eax\n jnz 1f\n" LOAD "jmp *tg_dtor(%rip)\n"
            "1:" LOAD "mov 8(%rsp), %rbx\n lea 16(%rsp), %rsp\n ret\n");
}


int texguard_install(void) {
    struct site *const s[] = {&S_tg_new_a1, &S_tg_new_a2, &S_tg_new_a3, &S_tg_new_b1, &S_tg_new_b2, &S_tg_new_b3, &S_tg_dup_a1, &S_tg_dup_b1, &S_tg_ctor_a,
                              &S_tg_ctor_b, &S_tg_regdup_a, &S_tg_regdup_b, &S_tg_addref, &S_tg_release, &S_tg_unreg, &S_tg_munreg, &S_tg_texdtor, &S_tg_del,
                              &S_tg_del16, &S_tg_del24};
    uint8_t *at[sizeof s / sizeof *s];
    for (unsigned i = 0; i < sizeof s / sizeof *s; i++)
        if (!(at[i] = site(s[i]))) return 0;
    g_ent.r = VirtualAlloc(NULL, slots(&g_ent) * sizeof(struct rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    g_tex.r = VirtualAlloc(NULL, slots(&g_tex) * sizeof(struct rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_ent.r || !g_tex.r) return say("texture guard: no memory for its tables - not installed"), 0;
    tg_ctor_a = at[8], tg_ctor_b = at[9], tg_regdup_a = at[10], tg_regdup_b = at[11];
    tg_dtor = call_target(at[17] + 4);   // ~TEXTURE_MANAGER_ENTRY, as the deleting destructor calls it (the thunks call the same: their bytes are verified)
    g_release_ret = (uintptr_t)at[13] + 0xB4;
    // the records first, then the two places that act on them: the game is consistent after each of these writes
    static const struct { uint8_t site, off; void (*to)(void); } calls[] = {
        {0, 0x12, stub_new_a}, {1, 0x12, stub_new_a}, {2, 0x13, stub_new_a}, {3, 0x12, stub_new_b}, {4, 0x12, stub_new_b}, {5, 0x13, stub_new_b},
        {6, 0x12, stub_dup_a}, {7, 0x12, stub_dup_b}, {16, 0x62, stub_let_go}, {17, 4, stub_destroy}, {18, 0xB, stub_destroy}, {19, 0xB, stub_destroy}};
    for (unsigned i = 0; i < sizeof calls / sizeof *calls; i++) call_to(at[calls[i].site] + calls[i].off, (const void *)calls[i].to);
    say("texture guard: a texture the game frees while units still use it is kept until they let it go, and a late release of a freed one"
        " is skipped");
    return 1;
}
