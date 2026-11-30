// What every fix uses: the game module, the log, and the one way game code is found and changed.
// C library: only functions ntdll.dll exports too (mem*, str*, wcs*, _vsnprintf, _snwprintf, atoi, qsort), files and
// memory through Windows; so the DLL can be linked without the Universal CRT once the old D3D files are gone.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>

extern uint8_t *g_game;   // empire.retail.dll in memory
extern int g_gog;         // 1: the GOG build 6A4F4723; 0: the Steam build's addresses (another build fails the hashes)
extern HANDLE g_log;      // heapfix.log, opened for appending; tests point it at their output

// A stretch of game code a fix relies on (a whole function, as a rule): where it is in the Steam and the GOG build and
// the hash of its bytes in the game file. Each fix names its own in //@ lines; tools/sites.py writes <fix>.sites.h.
struct site { unsigned rva[2], hash[2], len; const char *name; unsigned char known; };

void game_is(HMODULE m);                       // sets g_game and g_gog
void say(const char *fmt, ...);                // one line to the log
uint8_t *site(struct site *s);                 // its address in memory, or NULL when the code there is not the verified one
void poke(void *at, const void *bytes, unsigned n);    // writes code or read-only data
void jump(void *at, const void *to, unsigned len);     // the code at `at` now jumps to `to`; len bytes are replaced
void *detour(void *at, const void *to, unsigned len);  // the same; returns code that runs the len replaced bytes, then the rest
void *call_target(const void *at);                      // where the call (E8) at `at` goes
void call_to(void *at, const void *to);                 // the call at `at` now goes to `to`
void *stub(const void *code, unsigned n);              // executable memory holding these n bytes
void *import_hook(const char *name, void *to);         // the game's KERNEL32 import now goes to `to`; returns where it went
void address_space(size_t *free_bytes, size_t *largest);   // of this process: all free address space, and its largest piece
int paused(int (*busy)(uintptr_t eip), void (*write)(void));   // write() with every other thread stopped; 0: one was busy

// ---- the game folder and heapfix.ini (base.c)
extern wchar_t g_dir[MAX_PATH];                 // the game folder (where this DLL is), no backslash at the end
int in_game_dir(const wchar_t *name);           // 1 when that file or folder is in the game folder
int ini_int(const wchar_t *section, const wchar_t *key, int def);   // numbers; on / true / yes = 1, off / false / no = 0; else def
void ini_text(const wchar_t *section, const wchar_t *key, const wchar_t *def, wchar_t *out, unsigned n);

// ---- the main loop (frame.c)
extern volatile LONG g_frames;                  // frames the main loop has finished
extern volatile DWORD g_steady_since;           // GetTickCount when the main loop came back after 1 s or more without a frame
extern volatile DWORD g_frame_tick;             // GetTickCount of the last frame
void each_frame(void (*f)(void));               // f runs on the main thread once a frame (up to 8, in the order given)

// ---- the allocator (heap.c)
void __cdecl heap_trim(void);                   // the game's own trim and the pools': free memory goes back to Windows
