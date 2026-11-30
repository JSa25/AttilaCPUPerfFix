// What every part uses: the game, the log, and the one way game code is found and changed (64-bit plugin for Sol
// Invictus's loader). The game is Feral's Linux build, mapped by the loader at its own addresses (0x400000); its
// functions use the Linux calling convention (GAME_CALL). Plugins are loaded on the game's thread after the loader's
// own patches and before any game code runs (sol_1320 loader.c:679-684): nothing here pauses threads.
// C library: only functions ntdll.dll exports too (mem*, str*, wcs*, _vsnprintf, _snwprintf, atoi, qsort), files and
// memory through Windows (as in rewrite/enginefix32/src/base.h).
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>

#define GAME_CALL __attribute__((sysv_abi))   // a game function, or ours that the game calls

extern uint8_t *const g_game;   // the game's code at 0x400000 (the loader's api->game_lo; main checks they agree)
extern HANDLE g_log;            // attila64\perffix64.log, opened for appending; tests point it at their output
extern void (*g_loader_log)(const char *fmt, ...);   // the loader's attila64_log.txt (api->log), NULL in tests

// A stretch of game code a part relies on (a whole function, as a rule): its address and the hash of its bytes as they
// are in memory under the loader. Each part names its own in //@ lines; tools/sites64.py writes <part>.sites.h.
struct site { uintptr_t at; uint32_t hash, len; const char *name; unsigned char known; };

void say(const char *fmt, ...);                // one line to perffix64.log, and with "perffix64: " to the loader's log
uint8_t *site(struct site *s);                 // its address, or NULL when the code there is not the verified one
void poke(void *at, const void *bytes, unsigned n);    // writes code or read-only data
void jump(void *at, const void *to, unsigned len);     // the code at `at` now jumps to `to` (through a near stub when
                                                       // `to` is out of rel32 reach); len (>= 5) bytes are replaced
void *detour(void *at, const void *to, unsigned len);  // the same; returns code that runs the len replaced bytes (no
                                                       // rip-relative operand among them), then the rest
void *call_target(const void *at);                     // where the call (E8) or jmp (E9) at `at` goes
void call_to(void *at, const void *to);                // the call at `at` now goes to `to`
void *stub(const void *code, unsigned n);              // executable memory within rel32 reach of the game (below 2 GB)
void *import_hook(HMODULE m, const char *name, void *to);   // m's import of `name` now goes to `to`; returns where it went

// ---- folders and heapfix.ini
extern wchar_t g_dir[MAX_PATH];    // attila64 (the plugins folder's parent: heapfix.ini, perffix64.log), no backslash at the end
extern wchar_t g_root[MAX_PATH];   // the game folder above it (used_mods_64.txt)
int in_dir(const wchar_t *name);   // 1 when that file or folder is in attila64
int ini_int(const wchar_t *section, const wchar_t *key, int def);   // numbers; on / true / yes = 1, off / false / no = 0; else def
void ini_text(const wchar_t *section, const wchar_t *key, const wchar_t *def, wchar_t *out, unsigned n);

// ---- the frame (gfx.c: the loader's device and swap chain, through attila64.exe's import of D3D11CreateDevice)
extern volatile LONG g_frames;     // frames presented
void each_frame(void (*f)(void));  // f runs on the presenting thread before each Present (up to 8, in the order given)
