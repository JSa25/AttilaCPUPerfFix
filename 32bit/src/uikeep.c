// Menus: the pictures of closed menus stay loaded, so opening a panel again does not load them again (a province's
// panel froze one frame for about 100 ms on every open, with or without mods; about 30 ms with this, 19 ms with the
// file cache too).
//
// In the game: a menu picture has a place on the picture sheets with a count of its users (+0x38 of its entry in the
// place table). The last release puts its name on a queue (the game's "non visible sprites"). The queue step takes one
// name a call: when the picture still has no user (count <= 0) and is not held (+0x3C == 0) it deletes it with one
// call, the only call of the delete function in the game, and takes the name off the queue. The engine runs the step
// in its sprite pass after any change until one sheet is empty or the queue is (that is what deletes a closed panel's
// pictures within a few frames), again and again when a new picture finds no room on the sheets, and to empty the
// queue. The two functions that take a picture look it up first and, when it is there with a count of 0 or more,
// only count it up: nothing is loaded. So here the step's delete call keeps the picture and remembers its name; the
// step goes on as after a delete. A kept picture is an ordinary unused one: the game may still delete it itself (its
// "delete all"), and it moves when the picture table grows, so it is found again by name with the game's own
// lookups, never by address. Past the limit the oldest kept one is deleted the game's way if the step's own test
// still holds for it. Kept pictures keep their room on the sheets until a new picture finds none: the sprite handler
// then runs `while (step()) if (it fits) break;` (+0x1749A92), and without that room the picture would get a texture of
// its own. That one call goes to room(): the step deletes the game's way there, and once the queue is empty the
// oldest unused kept picture goes, one a call, so the game checks the room after each.
// The game takes no lock around this queue (one thread at a time is its own rule); the list of names here is only
// touched inside the step's call, so the same rule covers it.
//
// Nothing is kept while the main loop stands still (a load) and for 10 s after it came back: a player's game froze at
// the start, when the menus first showed, unless this fix was off (7.6).
//@ uikeep_step   0x174CCA0 0x111   the queue step, whole: call find +0x4B, place table +0x58, call place +0x5D, mov ecx,[manager]; push name; call delete +0xE8
//@ uikeep_delete 0x174CC20 0x29    thiscall (manager, name): the picture's place is released, then it leaves the picture table (its destructor runs)
//@ uikeep_find   0x174B470 0x8     thiscall (manager, name): add ecx,10h; jmp to the lookup below
//@ uikeep_lookup 0x174D950 0xC7    thiscall (table, name) -> the picture (its own name at +4) or 0; reads the name's length (+0) and text (+8) only
//@ uikeep_place  0x174D880 0xC7    thiscall (place table, name) -> the picture's place or 0; the same reads
//@ uikeep_loaded 0x175D590 0x3C    "it is there": in the picture table and in the place table
//@ uikeep_take   0x175D5D0 0xEC    taking a picture that is there: count < 0 sets it up again, else only count + 1 (+0x175D68F)
//@ uikeep_take2  0x175D6C0 0xB2    the same for the other loader (+0x175D750)
//@ uikeep_room   0x1749A8E 0xD     the sprite handler's slot 5: test al,al; jne; call the step (+4) while a new picture finds no room; test; je
#include "base.h"
#include "uikeep.sites.h"

enum { SETTLE_MS = 10000, MOST = 1024 };

typedef struct { uint32_t len, cap; const char *text; } name_t;   // the game's string; its lookups read len and text
static char *(__thiscall *game_find)(void *manager, const name_t *name);
static char *(__thiscall *game_place)(void *places, const name_t *name);
static void(__thiscall *game_delete)(void *manager, const name_t *name);
static char(__cdecl *game_step)(void);
static void *g_places, **g_manager;   // the place table; where the step reads the manager it passes to the delete (+0xE3)
static struct kept { uint32_t hash, len; char *text; } *g_ring;   // the kept names: filled in order, then the oldest (at g_next) is replaced
static unsigned g_keep, g_next;
static int g_room;   // inside room(): the step deletes the game's way
volatile DWORD g_uikeep_tid;   // the thread that is inside this fix right now, else 0: the crash log names uikeep_off.txt for it

static int steady(void) {   // a frame in the last second (never, before the main loop's first), and none missing for 10 s
    DWORD now = GetTickCount();
    return now - g_frame_tick < 1000 && now - g_steady_since >= SETTLE_MS;
}

// A name leaves the list; its picture is deleted if the game still has it and the step's own test holds (1).
static int forget(void *manager, struct kept *k) {
    name_t n = {k->len, k->len, k->text};
    char *picture = game_find(manager, &n), *place = picture ? game_place(g_places, (const name_t *)(picture + 4)) : NULL;
    int del = place && *(int32_t *)(place + 0x38) <= 0 && !*(uint32_t *)(place + 0x3C);
    if (del) game_delete(manager, (const name_t *)(picture + 4));
    HeapFree(GetProcessHeap(), 0, k->text);
    k->text = NULL;
    return del;
}

static int remember(void *manager, const name_t *name) {   // 0: no memory for the name
    uint32_t hash = 0x811C9DC5u;   // FNV-1a: the full list is searched in 0.25 us by number, 6 us by text (measured)
    for (uint32_t i = 0; i < name->len; i++) hash = (hash ^ (uint8_t)name->text[i]) * 0x01000193u;
    for (unsigned i = 0; i < g_keep; i++)   // kept before, used again, closed again (room() leaves gaps)
        if (g_ring[i].text && g_ring[i].hash == hash && g_ring[i].len == name->len && !memcmp(g_ring[i].text, name->text, name->len)) return 1;
    char *text = HeapAlloc(GetProcessHeap(), 0, name->len);
    if (!text) return 0;
    memcpy(text, name->text, name->len);
    struct kept oldest = g_ring[g_next];
    g_ring[g_next] = (struct kept){hash, name->len, text};
    g_next = (g_next + 1) % g_keep;
    if (oldest.text) forget(manager, &oldest);   // last: the list is whole before the game's delete runs
    return 1;
}

// In place of the step's delete call (same arguments, same convention); the step then takes the name off the queue.
static void __thiscall keep(void *manager, const name_t *name) {
    g_uikeep_tid = GetCurrentThreadId();
    if (g_room || !steady() || !remember(manager, name)) game_delete(manager, name);
    g_uikeep_tid = 0;
}

// In place of the handler's step call while a new picture finds no room (1: something went, the game checks the room)
static char room(void) {
    g_room = 1;
    char r = game_step();
    g_room = 0;
    g_uikeep_tid = GetCurrentThreadId();
    for (unsigned i = 0; !r && i < g_keep; i++) {   // the queue is empty: the oldest kept one (g_next is the oldest)
        struct kept *k = &g_ring[(g_next + i) % g_keep];
        if (k->text) r = (char)forget(*g_manager, k);
    }
    g_uikeep_tid = 0;
    return r;
}

int uikeep_install(void) {
    struct site *all[9] = {&S_uikeep_step, &S_uikeep_delete, &S_uikeep_find, &S_uikeep_lookup, &S_uikeep_place, &S_uikeep_loaded, &S_uikeep_take, &S_uikeep_take2,
                           &S_uikeep_room};
    for (int i = 0; i < 9; i++)
        if (!site(all[i])) return 0;
    uint8_t *step = site(&S_uikeep_step), *at_room = site(&S_uikeep_room) + 4;
    if (call_target(at_room) != step) return say("menu textures: the handler's call is not the queue step - not kept"), 0;
    int n = ini_int(L"tuning", L"menu_textures_kept", MOST);
    g_keep = n < 1 ? 1 : n > MOST ? MOST : (unsigned)n;
    if (!(g_ring = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, g_keep * sizeof *g_ring))) return say("menu textures: no memory for the list - not kept"), 0;
    game_find = call_target(step + 0x4B), game_place = call_target(step + 0x5D), game_delete = call_target(step + 0xE8);
    memcpy(&g_places, step + 0x58, 4), memcpy(&g_manager, step + 0xE3, 4);   // mov ecx, [manager] before the delete call
    game_step = (void *)step;
    call_to(step + 0xE8, keep);
    call_to(at_room, room);
    say("menu textures: the last %d closed ones stay loaded (faster reopening)", g_keep);
    return 1;
}
