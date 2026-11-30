// The texture guard: stops a crash when a battle, a campaign or the game closes. The game shares one "entry" (the
// loaded file, 0x16C bytes) between all texture objects of that file and frees it when its count of them reaches 0. If
// the count gets there while a texture object still names the entry, that object's destructor later runs into freed
// memory. Here every texture's registration is recorded, and with that:
//   - an entry the game deletes while recorded textures still name it stays (the delete is skipped, the count set back
//     to those textures); their own releases take it to 0 later and the game deletes it then;
//   - a texture whose entry is gone all the same (destroyed in place, or rebuilt at the same address) skips its release.
// While the game's order is right, every call reaches the game's functions as before.
//
// In the game (both builds, read from its code; notes/texguard.md has the listing for each line):
//   entry: +0x14C count = textures registered + 1 while the manager holds it (+0x94 = 1); texture: +0x10 its entry.
//   The count changes in five functions only. Up: the entry's constructor (3 calls: tg_new_a/b/c) and
//   register_duplicate (1 call: tg_dup), each for the texture on the stack, whose +0x10 they set if it is 0, and the
//   manager's own reference (tg_addref). Down: tg_unreg, reached only from ~TEXTURE (directly or through tg_munreg),
//   and tg_release (the manager lets go). At 0 both delete through the entry's vtable; every vtable's deleting
//   destructor ends in tg_del, the only caller of the entry's destructor.
//   ~TEXTURE (tg_texdtor): for a texture that is not weak, its first use of the entry is the flags call at +0x4D
//   (ecx = the texture); +0x70 is the first instruction after its two release calls.
//@ tg_new_a    0x17746E8 0x0E    TEXTURE_MANAGER register: push texture; mov ecx, the new entry; call the constructor at +9
//@ tg_new_b    0x1774938 0x12    the same, second place: call at +0xD
//@ tg_new_c    0x181C2A5 0x4E    an entry outside the manager: mov ecx, the new entry; 17 pushes; call the constructor at +0x49
//@ tg_dup      0x177494C 0x65    TEXTURE_MANAGER register: ecx = the entry found, 15 pushes; call register_duplicate at +0x60
//@ tg_ctor     0x17CDA60 0x30E   the entry's constructor: count = 0 (+0x206), count + 1 (+0x28E), texture = [esp+4]
//@ tg_regdup   0x18757A0 0x1C    register_duplicate: count + 1, texture = [esp+4]
//@ tg_addref   0x1890950 0x0E    the manager's reference: count + 1, +0x94 = 1
//@ tg_release  0x1890960 0x2F    the manager lets go: count - 1, at 0 delete (returns to +0x20), then +0x94 = 0
//@ tg_unreg    0x1892710 0x47    a texture lets go: the manager first if only it and one texture are left; count - 1, at 0 delete
//@ tg_munreg   0x1790580 0x158   the manager's unregister: takes the entry out of its table, then tg_unreg
//@ tg_texdtor  0x17166C0 0x96    ~TEXTURE
//@ tg_del      0x17DC620 0x23    the entry's deleting destructor: push esi; mov esi, ecx; call the destructor at +3; flags at [esp+8]
#include "base.h"
#include "texguard.sites.h"

enum { COUNT = 0x14C, MANAGED = 0x94, ENTRY = 0x10 };

// Two tables of the same kind: entry -> {a: its generation, b: recorded textures holding it} and
// texture -> {a: the entry it registered on, b: that entry's generation}. A generation is one construction: an entry
// rebuilt at the address of a freed one is another. Open addressing; 48 KB each when the fix goes in, doubled as the
// game's textures need it, never past 6.75 MB together (393,000 textures, 49,000 entries; more are left to the game).
struct rec { uint32_t key, a, b; };
struct tab { struct rec *r; unsigned shift, used, least; };   // 2^(32 - shift) slots; least: the shift at full size
static struct tab g_ent = {NULL, 20, 0, 16}, g_tex = {NULL, 20, 0, 13};
static SRWLOCK g_lock = SRWLOCK_INIT;   // the game takes no lock in this code, and which of its threads run it is not known
static uint32_t g_gen, g_release_ret;

static void note(const char *fmt, unsigned a, unsigned b) {   // the guard acted: the first ten times go to the log
    static LONG lines = 10;
    if (InterlockedDecrement(&lines) < 0) return;
    DWORD err = GetLastError();
    say(fmt, a, b);
    SetLastError(err);
}

// Everything from here to the pop runs between a call in the game and the function it meant: integer registers only,
// so the stubs' pushal / pushfl give the game back the CPU exactly as it was.
#pragma clang attribute push(__attribute__((target("general-regs-only"))), apply_to = function)

static unsigned slots(const struct tab *t) { return 1u << (32 - t->shift); }
// Heap addresses come at regular spacings, and a multiplication alone piles some spacings up (3 probes a look-up at
// 0x80 apart); with the high half folded in first it stays near what a random spread gives.
static unsigned home(const struct tab *t, uint32_t key) { return (key ^ key >> 15) * 0x9E3779B1u >> t->shift; }

// The key's record, or the empty slot where it would go (a quarter of the slots or more is always empty: it ends).
static struct rec *slot(const struct tab *t, uint32_t key) {
    unsigned m = slots(t) - 1, i = home(t, key);
    while (t->r[i].key && t->r[i].key != key) i = (i + 1) & m;
    return &t->r[i];
}
static struct rec *find(const struct tab *t, uint32_t key) {
    struct rec *r = slot(t, key);
    return r->key ? r : NULL;
}

static int grow(struct tab *t) {
    if (t->shift == t->least) return 0;
    DWORD err = GetLastError();   // the game's last error stays the game's
    struct tab big = {VirtualAlloc(NULL, 2 * slots(t) * sizeof(struct rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), t->shift - 1, t->used,
                      t->least};
    if (big.r) {
        for (unsigned i = 0; i < slots(t); i++)
            if (t->r[i].key) *slot(&big, t->r[i].key) = t->r[i];
        VirtualFree(t->r, 0, MEM_RELEASE);
        *t = big;
    } else
        t->least = t->shift;   // no memory: this is its size from now on
    SetLastError(err);
    return big.r != NULL;
}

// The key's record, a new one zeroed. A quarter full, the table doubles (measured: fuller, a look-up takes several
// probes the CPU cannot predict, 2 to 9 ns a call); at its limit it fills to 3/4. NULL: no room, and what has no record
// is left to the game as if there were no guard.
static struct rec *add(struct tab *t, uint32_t key) {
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
__attribute__((used)) static void __cdecl tg_reg(uint32_t ent, uint32_t tex, int built) {
    AcquireSRWLockExclusive(&g_lock);
    struct rec *e = built ? add(&g_ent, ent) : find(&g_ent, ent), *t, *was;
    if (e && built) e->a = ++g_gen, e->b = 0;
    if (e && !*(uint32_t *)(tex + ENTRY) && (t = add(&g_tex, tex))) {   // the game sets the texture's entry only if it has none
        if ((was = held(t))) was->b--;   // a record left at this address by a texture that never let go
        t->a = ent, t->b = e->a;
        e->b++;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// ~TEXTURE is about to use and let go of the entry tex names. 1: tex registered on it and it is no longer there.
__attribute__((used)) static int __cdecl tg_let_go(uint32_t tex) {
    uint32_t ent = *(uint32_t *)(tex + ENTRY);
    int gone = 0;
    AcquireSRWLockExclusive(&g_lock);
    struct rec *t = find(&g_tex, tex), *e;
    if (t) {
        if ((e = held(t))) e->b--;
        gone = !e && t->a == ent;
        del(&g_tex, t);
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (gone) note("texture guard: skipped the release of a texture the game had already freed (%08X, texture object %08X)", ent, tex);
    return gone;
}

// How many of the textures recorded as holding entry ent still name it. One that does not (its pointer was changed
// behind the guard's back, or its memory is gone) holds nothing from now on and is left to the game.
static unsigned holders(uint32_t ent, uint32_t gen) {
    unsigned n = 0;
    DWORD err = GetLastError();
    for (struct rec *t = g_tex.r, *end = t + slots(&g_tex); t < end; t++) {
        uint32_t names;
        if (!t->key || t->a != ent || t->b != gen) continue;
        if (ReadProcessMemory(GetCurrentProcess(), (void *)(t->key + ENTRY), &names, 4, NULL) && names == ent) n++;
        else t->a = 0;
    }
    SetLastError(err);
    return n;
}

// The entry's deleting destructor is about to destroy ent. frame[0]: where it returns to, frame[1]: its flags (bit 0:
// the memory is freed too; without it the memory is the caller's and cannot be kept). 1: textures still hold it.
__attribute__((used)) static int __cdecl tg_destroy(uint32_t ent, const uint32_t *frame) {
    unsigned n = 0, recorded = 0;
    AcquireSRWLockExclusive(&g_lock);
    struct rec *e = find(&g_ent, ent);
    if (e && e->b && (frame[1] & 1)) recorded = e->b, n = e->b = holders(ent, e->a);   // only when the game's order went wrong
    // The manager's own reference still counts, unless this is the manager letting go (it clears its flag after the delete).
    if (n) *(uint32_t *)(ent + COUNT) = n + (frame[0] != g_release_ret && *(uint8_t *)(ent + MANAGED));
    else if (e) del(&g_ent, e);   // gone: textures that still name it skip their release
    ReleaseSRWLockExclusive(&g_lock);
    if (n)
        note("texture guard: kept a texture the game deleted while %u texture object(s) still used it (deleted from empire.retail.dll+0x%X)", n,
             frame[0] - (uint32_t)(uintptr_t)g_game);
    else if (recorded)   // the records were wrong, the game was right: worth knowing, since each such delete costs a pass over the table
        note("texture guard: %u texture object(s) recorded on a texture the game deleted no longer named it (%08X) - left to the game", recorded, ent);
    return n != 0;
}

#pragma clang attribute pop

// ---- the stubs: called in place of a game function with its registers and stack, they end by jumping to it (it
// returns to the game's call) or by returning the way the guard's decision needs. pushal + pushfl are 36 bytes.
void *tg_ctor, *tg_regdup, *tg_flags, *tg_dtor;   // the game's functions (not static: the stubs' assembly names them)

__attribute__((naked, used)) static void stub_new(void) {   // ecx = the entry, 4(%esp) = the texture
    __asm__("pushal\n pushfl\n pushl $1\n pushl 44(%esp)\n pushl %ecx\n call _tg_reg\n addl $12, %esp\n popfl\n popal\n jmp *_tg_ctor\n");
}
__attribute__((naked, used)) static void stub_dup(void) {
    __asm__("pushal\n pushfl\n pushl $0\n pushl 44(%esp)\n pushl %ecx\n call _tg_reg\n addl $12, %esp\n popfl\n popal\n jmp *_tg_regdup\n");
}
// ~TEXTURE's flags call (ecx = the texture; the flags are read from the entry). Gone: back to ~TEXTURE at +0x70, past
// its two release calls, 0x1E bytes after this call's own return address.
__attribute__((naked, used)) static void stub_let_go(void) {
    __asm__("pushal\n pushfl\n pushl %ecx\n call _tg_let_go\n addl $4, %esp\n testl %eax, %eax\n jnz 1f\n popfl\n popal\n jmp *_tg_flags\n"
            "1: addl $0x1E, 36(%esp)\n popfl\n popal\n ret\n");
}
// The deleting destructor's call of the destructor (ecx = esi = the entry; on the stack: this call's return, the saved
// esi, the deleting destructor's return, its flags). Kept: back to its caller as it returns itself (eax = the entry,
// esi restored, the flags popped) with nothing destroyed or freed.
__attribute__((naked, used)) static void stub_destroy(void) {
    __asm__("pushal\n pushfl\n leal 44(%esp), %eax\n pushl %eax\n pushl %ecx\n call _tg_destroy\n addl $8, %esp\n testl %eax, %eax\n jnz 1f\n"
            "popfl\n popal\n jmp *_tg_dtor\n"
            "1: popfl\n popal\n movl %esi, %eax\n movl 4(%esp), %esi\n leal 8(%esp), %esp\n ret $4\n");
}

int texguard_install(void) {
    uint8_t *na = site(&S_tg_new_a), *nb = site(&S_tg_new_b), *nc = site(&S_tg_new_c), *dup = site(&S_tg_dup), *ctor = site(&S_tg_ctor),
            *regdup = site(&S_tg_regdup), *addref = site(&S_tg_addref), *release = site(&S_tg_release), *unreg = site(&S_tg_unreg),
            *munreg = site(&S_tg_munreg), *texdtor = site(&S_tg_texdtor), *deldtor = site(&S_tg_del);
    if (!na || !nb || !nc || !dup || !ctor || !regdup || !addref || !release || !unreg || !munreg || !texdtor || !deldtor) return 0;
    g_ent.r = VirtualAlloc(NULL, slots(&g_ent) * sizeof(struct rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    g_tex.r = VirtualAlloc(NULL, slots(&g_tex) * sizeof(struct rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_ent.r || !g_tex.r) return say("texture guard: no memory for its tables - not installed"), 0;
    tg_ctor = ctor, tg_regdup = regdup;
    tg_flags = call_target(texdtor + 0x4D), tg_dtor = call_target(deldtor + 3);
    g_release_ret = (uint32_t)(uintptr_t)release + 0x20;
    // the records first, then the two places that act on them: the game is consistent after each of these writes
    call_to(na + 9, stub_new);
    call_to(nb + 0xD, stub_new);
    call_to(nc + 0x49, stub_new);
    call_to(dup + 0x60, stub_dup);
    call_to(texdtor + 0x4D, stub_let_go);
    call_to(deldtor + 3, stub_destroy);
    say("texture guard: a texture the game frees while units still use it is kept until they let it go, and a late release of a freed one"
        " is skipped");
    return 1;
}
