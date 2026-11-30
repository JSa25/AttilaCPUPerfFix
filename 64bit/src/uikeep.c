// Menus: the pictures of closed menus stay loaded, so opening a panel again does not load them again.
//
// In the game: a menu picture has a descriptor in the current sprite set's table (UI_TEXTURE_HANDLER::m_current_set +0x18)
// and a cached texture region in UI_TEXTURE_HANDLER::m_cache_hash with a count of its users (+0x44) and a pin (+0x48).
// The last release (free_sprite_details) puts the picture's name on a queue (the game's "non visible sprites"). The queue
// step (free_non_visible_sprite) takes the names in turn: a picture still without users (count <= 0) and not pinned is
// deleted by an inlined block (descriptor lookup by its key at +8, free_cached_texture of its +0x68, remove), the node
// leaves the queue and the step returns 1; any other name just leaves the queue. Taking a picture that is there with a
// count of 0 or more (initialise_sprite_details) only counts it up: nothing is loaded. So here the step's delete block
// keeps the picture and remembers its name; the step goes on as after a delete. A kept picture is an ordinary unused
// one; it is found again by name with the game's own lookups, never by address. Past the limit the oldest kept one is
// deleted the game's way if the step's own test still holds for it.
// The step has eight callers. Three run it when the game has time: the release (when the game's "free at once" setting is
// on), the incremental defragger's tick and its free-space check. Only for those is anything kept; any other caller
// (a new picture needs room, the display closes, the queue is flushed) gets the game's delete, and everything kept is
// deleted too. A new picture that needs room while the queue is empty never reaches the delete block (ensure_cached:
// while it does not fit, the step; a step that returns 0 ends the loop and the picture gets a texture of its own): that
// one call goes to room(), which gives the kept pictures' room back first. So a kept picture never stands in the way of
// a new one. Nothing is kept while the game shows no frames
// (a load) and for 10 s after they came back (the rule of the 32-bit fix: a player's game froze at start with it).
// The game takes no lock around this queue; the list of names here is only touched inside the step, under the same rule.
//@ uikeep_step    0x30A5720 0x28A  free_non_visible_sprite, whole: lookups +0x77 / +0x90 (cache table at +0x89), the delete block +0x188..+0x1B7
//@ uikeep_lookup  0x314F210 0x129  the descriptor table's get: a key's length and text only, through the three below
//@ uikeep_chars   0x4E8C60 0x5     CA::String::get_temporary_chars: mov rax,[rdi+8]
//@ uikeep_length  0x4ECA30 0x3     CA::String::length: mov eax,[rdi]
//@ uikeep_equal   0x50DEF0 0x38    CA::operator==(String, String): lengths, then bytes
//@ uikeep_take    0x30A68F0 0x18E  initialise_sprite_details: a picture there with a count >= 0 is only counted up
//@ uikeep_release 0x30A6C40 0x15B  free_sprite_details: count down, at 0 the name on the queue once; the step's call at +0x13F
//@ uikeep_tick    0x30A81C3 0x5    UI_INCREMENTAL_DEFRAGGER::tick: call the step
//@ uikeep_check   0x30A8CBF 0x5    UI_INCREMENTAL_DEFRAGGER::check_free_space: call the step
//@ uikeep_room    0x3095F23 0x5    WS_TEXTURE_HANDLER_IMP::ensure_cached: call the step while the picture does not fit
#include "parts.h"
#include "uikeep.sites.h"

enum { SETTLE_MS = 10000, MOST = 1024 };
typedef struct { uint32_t len, cap; const char *text; } name_t;   // CA::String
typedef GAME_CALL uint8_t *(*get_fn)(void *table, const name_t *key);
typedef GAME_CALL void (*free_tex_fn)(void *details);
typedef GAME_CALL void (*remove_fn)(void *table, const name_t *key);
static get_fn game_get, cache_get;
static free_tex_fn free_tex;
static remove_fn game_remove;
static uint8_t **g_set, *g_cache;                  // UI_TEXTURE_HANDLER::m_current_set, m_cache_hash
static uintptr_t g_idle[3];                         // the three callers' return addresses
uintptr_t uikeep_back;                              // where the step goes on after its delete block (read by keep_stub)
static struct kept { uint32_t hash, len; char *text; } *g_ring;   // filled in order, then the oldest (at g_next) is replaced
static unsigned g_keep, g_next;
static volatile DWORD g_last, g_since;              // the last frame; the first frame after the last gap of a second

static void frame(void) {
    DWORD now = GetTickCount();
    if (now - g_last > 1000) g_since = now;
    g_last = now;
}

// the step's own delete block: the descriptor by this key, its cached texture, then the descriptor
static void game_delete(const name_t *key) {
    uint8_t *set = *g_set ? *g_set + 0x18 : NULL, *d = set ? game_get(set, key) : NULL;
    if (d) free_tex(*(void **)(d + 0x68)), game_remove(set, key);
}
// The oldest name leaves the list; its picture is deleted if the game still has it and the step's own test holds (1)
static int forget(struct kept *k) {
    name_t n = {k->len, k->len, k->text};
    uint8_t *d = *g_set ? game_get(*g_set + 0x18, &n) : NULL, *c = d ? cache_get(g_cache, (const name_t *)(d + 8)) : NULL;
    int del = c && *(int32_t *)(c + 0x44) <= 0 && !*(int32_t *)(c + 0x48);
    if (del) game_delete((const name_t *)(d + 8));
    HeapFree(GetProcessHeap(), 0, k->text);
    k->text = NULL;
    return del;
}
static int forget_all(void) {   // the pictures deleted
    int n = 0;
    for (unsigned i = 0; i < g_keep; i++)
        if (g_ring[i].text) n += forget(&g_ring[i]);
    return n;
}
static GAME_CALL uint8_t (*game_step)(void);
// ensure_cached's step: when the queue has nothing to delete, the kept pictures make the room (1: the game tries again)
static GAME_CALL uint8_t room(void) { return game_step() || forget_all() > 0; }
static int remember(const name_t *name) {   // 0: no memory for the name
    uint32_t hash = 0x811C9DC5u;
    for (uint32_t i = 0; i < name->len; i++) hash = (hash ^ (uint8_t)name->text[i]) * 0x01000193u;
    for (unsigned i = 0; i < g_keep; i++)   // kept before, used again, closed again (forget_all leaves gaps)
        if (g_ring[i].text && g_ring[i].hash == hash && g_ring[i].len == name->len && !memcmp(g_ring[i].text, name->text, name->len)) return 1;
    char *text = HeapAlloc(GetProcessHeap(), 0, name->len + 1);
    if (!text) return 0;
    memcpy(text, name->text, name->len);
    struct kept oldest = g_ring[g_next];
    g_ring[g_next] = (struct kept){hash, name->len, text};
    g_next = (g_next + 1) % g_keep;
    if (oldest.text) forget(&oldest);   // last: the list is whole before the game's code runs
    return 1;
}

// In place of the step's delete block: name = the queue node's, key = the descriptor's own (what the block deletes by)
__attribute__((used)) GAME_CALL static void keep(const name_t *name, const name_t *key, uintptr_t caller) {
    int idle = caller == g_idle[0] || caller == g_idle[1] || caller == g_idle[2];
    DWORD now = GetTickCount();
    if (idle && now - g_last < 1000 && now - g_since >= SETTLE_MS && remember(name)) return;
    game_delete(key);
    if (!idle) forget_all();   // room is needed now, or the queue is being emptied: nothing kept stays
}
// At the block: r13 = the node's name, r14 = the key, [rsp+0x28] = the step's return address; rsp is 16-aligned (the
// entry's 5 pushes). After it the step uses r12, r13 and rbx (callee-saved): it goes on where the block ends.
__attribute__((naked)) static void keep_stub(void) {
    __asm__("mov %r13, %rdi\n mov %r14, %rsi\n mov 0x28(%rsp), %rdx\n call keep\n jmp *uikeep_back(%rip)\n");
}

int uikeep_install(void) {
    struct site *all[10] = {&S_uikeep_step, &S_uikeep_lookup, &S_uikeep_chars, &S_uikeep_length, &S_uikeep_equal, &S_uikeep_take, &S_uikeep_release,
                            &S_uikeep_tick, &S_uikeep_check, &S_uikeep_room};
    for (int i = 0; i < 10; i++)
        if (!site(all[i])) return 0;
    uint8_t *step = site(&S_uikeep_step);
    int n = ini_int(L"tuning", L"menu_textures_kept", MOST);
    g_keep = n < 1 ? 1 : n > MOST ? MOST : (unsigned)n;
    if (!(g_ring = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, g_keep * sizeof *g_ring))) return say("menu textures: no memory for the list - not kept"), 0;
    int32_t d;
    uint32_t cache;
    memcpy(&d, step + 0x18B, 4), memcpy(&cache, step + 0x89, 4);
    g_set = (uint8_t **)(step + 0x188 + 7 + d), g_cache = (uint8_t *)(uintptr_t)cache;
    game_get = call_target(step + 0x77), cache_get = call_target(step + 0x90), free_tex = call_target(step + 0x1A7), game_remove = call_target(step + 0x1B2);
    g_idle[0] = (uintptr_t)site(&S_uikeep_release) + 0x13F + 5, g_idle[1] = S_uikeep_tick.at + 5, g_idle[2] = S_uikeep_check.at + 5;
    uikeep_back = (uintptr_t)step + 0x1B7;
    game_step = (void *)step;
    each_frame(frame);
    jump(step + 0x188, (void *)keep_stub, 14);   // mov r15,[rip+set]; add r15,18h; mov rdi,r15: nothing relative is moved
    call_to(site(&S_uikeep_room), (void *)room);
    say("menu textures: the last %u closed ones stay loaded (faster reopening)", g_keep);
    return 1;
}
