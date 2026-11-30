// perffix64.dll: the Attila Engine Performance Fix for 64-bit Attila, a plugin of Sol Invictus's loader (attila64.exe;
// its interface: sol_1320/attila64/loader/attila64_plugin.h, version 1). The loader loads every DLL in attila64\plugins
// on the game's thread after its own patches and before any game code runs (loader.c:679-684) and calls
// attila64_plugin_init. Here: the checks, heapfix.ini, the log, then every part from its own file in a fixed order.
// The self-update and the Lua string.sub fix are the loader's own since 1.3.20 / 1.3.33 (the owner, 2026-11-29); the
// version marker stays in this file for the loader's and the 32-bit DLL's update checks.
#include "parts.h"
#include "panel.h"
#include "version.h"
#include <stdio.h>
#include <stdlib.h>

#define STR_(x) #x
#define STR(x) STR_(x)
__attribute__((used)) static const char g_marker[] = "AttilaCPUPerfFix-version:" STR(MOD_VERSION_NUM);   // read by updaters in this file
#define LOADER_CHECKED 1, 3, 33, 0   // the newest loader this build was checked against (attila64.exe's version resource)
#define LOADER_CHECKED_STR "1.3.33"

typedef struct {   // attila64_plugin.h, version 1 (the offsets: api_version +0, game_lo +0x10, log +0x28)
    uint32_t api_version;
    const char *engine_version;
    uintptr_t game_lo, game_hi;
    const char *plugin_dir;
    void (*log)(const char *fmt, ...);
    int (*patch)(uintptr_t at, const uint8_t *expect, const uint8_t *bytes, size_t len);
    void *(*hook)(uintptr_t at, const uint8_t *expect, int len, void *fn);
    void *(*code_near_game)(size_t n);
} api_t;

// ---- heapfix.ini (attila64\heapfix.ini): written with these defaults when missing; a newer version's new settings
// are added to an existing file (rewrite/enginefix32/src/main.c ini_open, the same rule)
static const char INI[] =
    "; Attila Engine Performance Fix (64-bit plugin) settings. 1 = on, 0 = off. Restart the game after a change.\r\n"
    "; The mod writes this file with the defaults when it is missing, and adds settings that a newer version brings.\r\n"
    "; It never changes a value you set (but the F8 panel saves its Culling pick here). Delete the file to get the defaults back.\r\n"
    "\r\n"
    "[fixes]\r\n"
    "; FPS\r\n"
    "x87_rounding=1\r\n"
    "small_object_pools=1\r\n"
    "render_list_sorts=1\r\n"
    "battle_draw_batching=1\r\n"
    "terrain_height_cache=1\r\n"
    "render_loop_prefetch=1\r\n"
    "; the game's strlen and memcmp served by Windows' fast ones instead of the loader's byte loops\r\n"
    "fast_string_functions=1\r\n"
    "; the game's memory on the mimalloc allocator instead of the Windows heap (0 = the Windows heap)\r\n"
    "memory_allocator=1\r\n"
    "; loading\r\n"
    "battle_textures=1\r\n"
    "; loose files that are not there remembered, so loads and menus with many mods ask Windows less\r\n"
    "missing_file_cache=1\r\n"
    "; menus\r\n"
    "menu_textures=1\r\n"
    "; battle: the unit cards shown from a cache, redrawn about 15 times a second and on input\r\n"
    "battle_ui_cache=1\r\n"
    "; crashes\r\n"
    "sound_crash_guard=1\r\n"
    "texture_guard=1\r\n"
    "; Flag Wave: cloth banners on the flags whose models carry it (from a mod pack); 0 = the game's still flags\r\n"
    "flag_wave=1\r\n"
    "\r\n"
    "[tuning]\r\n"
    "; how many closed menus keep their textures (1-1024; fewer uses less memory)\r\n"
    "menu_textures_kept=1024\r\n"
    "; Culling: small parts of far-away soldiers (belts, quivers, bridles) are not drawn, for more fps in big battles:\r\n"
    "; off, light, normal or strong (also in the F8 panel, which saves its pick here)\r\n"
    "culling=light\r\n"
    "\r\n"
    "[mod]\r\n"
    "; the F8 panel (Culling, What's new) over the game\r\n"
    "f8_panel=1\r\n"
    "; say in the log when a crash is inside this mod's own code\r\n"
    "crash_logging=1\r\n";

static wchar_t g_ini[MAX_PATH];
static void ini_open(void) {
    DWORD w;
    _snwprintf(g_ini, MAX_PATH, L"%ls\\heapfix.ini", g_dir);
    HANDLE f = CreateFileW(g_ini, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);   // only when missing
    if (f != INVALID_HANDLE_VALUE) {
        WriteFile(f, INI, sizeof INI - 1, &w, NULL);
        CloseHandle(f);
        return;
    }
    // an existing file: every "key=value" of the text above that the file does not have, under its section
    wchar_t section[32] = L"", key[48], value[32], have[4];
    for (const char *p = INI, *end; *p; p = end + 2) {
        end = strstr(p, "\r\n");
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (*p == '[')
            _snwprintf(section, 32, L"%.*hs", (int)(end - p - 2), p + 1);
        else if (*p != ';' && eq) {
            _snwprintf(key, 48, L"%.*hs", (int)(eq - p), p);
            _snwprintf(value, 32, L"%.*hs", (int)(end - eq - 1), eq + 1);
            GetPrivateProfileStringW(section, key, L"\1", have, 4, g_ini);   // \1: not in the file (an empty value is the player's)
            if (have[0] == 1 && WritePrivateProfileStringW(section, key, value, g_ini))
                say("heapfix.ini: new setting added, [%ls] %ls=%ls", section, key, value);
        }
    }
}

// ---- Culling: off / light / normal / strong, from [tuning] culling=; the F8 panel's pick is saved there
static const wchar_t *const CULL[4] = {L"off", L"light", L"normal", L"strong"};
static int g_culling, g_cull_ok;
void culling_pick(int c) {
    g_culling = c >= 0 && c < 4 ? c : 0;
    cull_level(g_culling);
    WritePrivateProfileStringW(L"tuning", L"culling", CULL[g_culling], g_ini);
    say("culling: %ls (picked in the F8 panel, saved in heapfix.ini)", CULL[g_culling]);
}

// ---- the loader: its version from attila64.exe's version resource (only reported: every part decides by the game's
// bytes, never by this number), and the graphics route it takes this start
static int loader_version(unsigned v[4]) {
    HMODULE exe = GetModuleHandleW(NULL);
    HRSRC r = FindResourceW(exe, MAKEINTRESOURCEW(1), (LPCWSTR)RT_VERSION);
    HGLOBAL g = r ? LoadResource(exe, r) : NULL;
    const uint8_t *p = g ? LockResource(g) : NULL;
    DWORD n = p ? SizeofResource(exe, r) : 0;
    for (DWORD i = 0; i + sizeof(VS_FIXEDFILEINFO) <= n; i += 4) {   // the fixed block starts on a 4-byte boundary
        VS_FIXEDFILEINFO f;
        memcpy(&f, p + i, sizeof f);
        if (f.dwSignature != 0xFEEF04BD) continue;
        v[0] = HIWORD(f.dwFileVersionMS), v[1] = LOWORD(f.dwFileVersionMS), v[2] = HIWORD(f.dwFileVersionLS), v[3] = LOWORD(f.dwFileVersionLS);
        return 1;
    }
    return 0;
}
// DirectX 11 unless attila64\settings.txt says graphics=opengl_fallback (loader 1.3.20: picker.c:135-138, written after a
// DirectX 11 start that never reached the game) or graphics=opengl_chosen (1.3.33: the value is in its exe). The parts are
// made for the DirectX 11 route; with them in, the game stalled at its start under OpenGL (2026-11-22, three starts).
static const char *opengl(void) {
    static char why[64];
    wchar_t p[MAX_PATH];
    char t[4096] = "\n";
    DWORD n = 0;
    _snwprintf(p, MAX_PATH, L"%ls\\settings.txt", g_dir);
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) ReadFile(f, t + 1, sizeof t - 2, &n, NULL), CloseHandle(f);
    t[n + 1] = 0;
    for (char *q = t; (q = strstr(q, "\ngraphics=")) != NULL; q++) {
        char *v = q + 10, *e = v + strcspn(v, "\r\n");
        if ((e - v == 15 && !_strnicmp(v, "opengl_fallback", 15)) || (e - v == 13 && !_strnicmp(v, "opengl_chosen", 13)))
            return _snprintf(why, sizeof why, "graphics=%.*s in attila64\\settings.txt", (int)(e - v), v), why;
    }
    return NULL;
}
static DWORD WINAPI opengl_notice(void *a) {
    (void)a;
    MessageBoxW(NULL, L"64-bit Attila is starting with OpenGL this time.\n\nThe Attila Engine Performance Fix works only with "
                      L"DirectX 11, so it stays off and the game runs without it.\n\nTo use DirectX 11 again, press "
                      L"\"Use DirectX 11 again\" in the 64-bit Attila launcher.",
                L"Attila Engine Performance Fix", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}

// ---- a fix's switch: <key>=0 in [fixes] of heapfix.ini
enum { SWITCHED_OFF = -1, INACTIVE, ON, PARTLY };
static int fix(const wchar_t *key, const char *name, int (*install)(void)) {
    if (ini_int(L"fixes", key, 1)) return install();
    say("%s: off (%ls=0 in heapfix.ini)", name, key);
    return SWITCHED_OFF;
}

static void install(void) {
    ini_open();
    diag_install(ini_int(L"mod", L"crash_logging", 1) != 0);
    enum { HEAP, POOL, SORTS, BATCH, X87, HEIGHT, STRINGS, PREFETCH, UI, MISSING, TEXTURES, MENUS, SOUND, TEXGUARD, ROWS };
    static const char *const row[ROWS] = {
        "FPS: memory allocator", "FPS: small-object pools", "FPS: render-list sorts", "FPS: battle draw batching", "FPS: x87 rounding",
        "FPS: terrain height cache", "FPS: fast string functions", "FPS: render-loop prefetch", "FPS: battle UI (unit cards drawn from a cache)",
        "Loading: missing-file cache", "Loading: battle textures (sieges)", "Menus: textures stay loaded (no stutter on reopening)", "Stability: sound crash guard (huge battles)",
        "Stability: texture guard (crash when a battle, a campaign or the game closes)"};
    int st[ROWS];
    st[HEAP] = fix(L"memory_allocator", "memory allocator", heap_install);
    st[STRINGS] = fix(L"fast_string_functions", "string functions", strings_install);
    st[POOL] = fix(L"small_object_pools", "pool lookup", pool_install);
    st[SORTS] = fix(L"render_list_sorts", "render-list sorts", sort_install);
    st[BATCH] = fix(L"battle_draw_batching", "batch fix", batch_install);
    st[PREFETCH] = fix(L"render_loop_prefetch", "render loop prefetch", prefetch_install);
    st[HEIGHT] = fix(L"terrain_height_cache", "height cache", height_install);
    st[MISSING] = fix(L"missing_file_cache", "missing-file cache", attrcache_install);
    st[TEXTURES] = fix(L"battle_textures", "texture compression", texfix_install);
    st[MENUS] = fix(L"menu_textures", "menu textures", uikeep_install);
    g_cull_ok = cull_install() > 0;
    if (g_cull_ok) {
        wchar_t v[16];
        ini_text(L"tuning", L"culling", L"light", v, 16);
        g_culling = 1;   // unknown words: light, the default (as before)
        for (int i = 0; i < 4; i++)
            if (!_wcsicmp(v, CULL[i])) g_culling = i;
        cull_level(g_culling);
    }
    st[SOUND] = fix(L"sound_crash_guard", "sound crash guard", soundguard_install);
    st[TEXGUARD] = fix(L"texture_guard", "texture guard", texguard_install);
    script_install();   // only with an attila64\lua_ext folder
    // the D3D side, on the loader's DirectX 11 device: the panel first, so the add-on's part runs outside the panel's
    st[UI] = INACTIVE;
    if (!gfx_install()) say("d3d11: attila64.exe does not import D3D11CreateDevice - no F8 panel, battle UI cache, flag wave or upscaling add-on");
    else {
        if (ini_int(L"mod", L"f8_panel", 1) && panel_install()) {
            panel_culling(g_culling, g_cull_ok);
            // What's new on the first start of this version (the last version started is in attila64\heapfix_seen.txt)
            wchar_t seen[MAX_PATH];
            char t[16] = "";
            DWORD n = 0;
            _snwprintf(seen, MAX_PATH, L"%ls\\heapfix_seen.txt", g_dir);
            HANDLE f = CreateFileW(seen, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
            if (f != INVALID_HANDLE_VALUE && ReadFile(f, t, sizeof t - 1, &n, NULL) && atoi(t) != MOD_VERSION_NUM) {
                panel_whatsnew();
                n = (DWORD)_snprintf(t, sizeof t, "%d\n", MOD_VERSION_NUM);
                if (SetFilePointer(f, 0, NULL, FILE_BEGIN) == 0 && SetEndOfFile(f)) WriteFile(f, t, n, &n, NULL);
            }
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        } else say("F8 panel: off (f8_panel=0 in heapfix.ini, or it could not start: see above)");
        st[UI] = fix(L"battle_ui_cache", "battle UI cache", uicache_install);
        if (ini_int(L"fixes", L"flag_wave", 1)) flag_install();
        else say("flag wave: off (flag_wave=0 in heapfix.ini)");
        addon_install();
    }
    // the rounding fix last of all the code changes: it rewrites small blocks all over the game's code (12 of them inside
    // the UI cache's Component::Draw), and every other part has by now checked the code it relies on as the file has it
    st[X87] = fix(L"x87_rounding", "x87 rounding fix", x87_install);
    int on = 0;
    for (int i = 0; i < ROWS; i++) on += st[i] == ON;
    if (on == ROWS) say("STATUS: all %d fixes are on", ROWS);
    else say("STATUS: %d of %d fixes are on", on, ROWS);
    for (int i = 0; i < ROWS; i++)
        say("  %-4s %s%s", st[i] == ON ? "on" : st[i] == PARTLY ? "part" : "OFF", row[i],
            st[i] == SWITCHED_OFF ? " (switched off in heapfix.ini)"
            : st[i] == PARTLY ? " (part of it is the loader's own, or does not fit this game; details above)"
            : st[i] == INACTIVE ? " (does not fit this game or loader, so it stays off; details above)" : "");
    say("  Culling: %ls%s", g_cull_ok ? CULL[g_culling] : L"not available", g_cull_ok ? " (optional; F8 panel or heapfix.ini [tuning] culling=)" : "");
}

__declspec(dllexport) int attila64_plugin_init(const api_t *api) {
    static LONG once;
    if (!api || api->api_version < 1 || !api->log) return 1;
    if (InterlockedExchange(&once, 1)) return 0;
    g_loader_log = api->log;
    // One engine fix per game, the rule and the name of the 32-bit dinput8.dll: a second copy of this plugin under another
    // name finds Local\AttilaEngineFix_<pid> held and stays out. Held for the process's life.
    wchar_t mx[64];
    _snwprintf(mx, 64, L"Local\\AttilaEngineFix_%lu", GetCurrentProcessId());
    HANDLE mh = CreateMutexW(NULL, FALSE, mx);
    if (mh && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mh);
        say("Attila Engine Performance Fix " MOD_VERSION_STR ": another copy is already running in this game (%ls) - this one stays out; "
            "only one engine fix should be installed", mx);
        return 0;
    }
    // this plugin's own log in the attila64 folder: this start's fresh, the last one's kept; opened once
    wchar_t path[MAX_PATH], prev[MAX_PATH];
    _snwprintf(path, MAX_PATH, L"%ls\\perffix64.log", g_dir);
    _snwprintf(prev, MAX_PATH, L"%ls\\perffix64_previous.log", g_dir);
    MoveFileExW(path, prev, MOVEFILE_REPLACE_EXISTING);
    g_log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, 0, NULL);
    unsigned v[4] = {0, 0, 0, 0};
    static const unsigned checked[4] = {LOADER_CHECKED};
    char lv[40] = "";
    int known = loader_version(v), newer = 0;
    if (known) _snprintf(lv, sizeof lv, " %u.%u.%u", v[0], v[1], v[2]);
    for (int i = 0; known && i < 4 && !newer; i++)
        if (v[i] != checked[i]) newer = v[i] > checked[i] ? 1 : -1;
    say("Attila Engine Performance Fix " MOD_VERSION_STR ", 64-bit plugin for 64-bit Attila%s (interface %u); log, settings and crash "
        "records of this plugin are in this folder", lv, api->api_version);
    if (!known) say("loader: its version could not be read from attila64.exe; every fix checks the game's code before it changes it");
    else if (newer > 0)
        say("loader: newer than the newest one this fix was checked with (" LOADER_CHECKED_STR "); every fix checks the game's code before it changes it, the lines below say what went in");
    if (api->game_lo != (uintptr_t)g_game || memcmp(g_game, "\177ELF\2\1", 6)) {   // every address of ours is the game file's own
        say("the game is not at 0x400000 under this loader (it is at %p) - nothing changed", (void *)api->game_lo);
        return 1;
    }
    const char *gl = opengl();
    if (gl) {   // the loader draws with OpenGL this start: nothing of ours goes in, the player is told why
        say("this start draws with OpenGL (%s): the engine fix works only with DirectX 11 and changes nothing in this start", gl);
        CloseHandle(CreateThread(NULL, 64 * 1024, opengl_notice, NULL, 0, NULL));   // the game goes on loading behind it
        return 0;
    }
    install();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID reserved) {
    (void)reserved;
    // thread calls stay on: mimalloc learns of a thread's end through this DLL's TLS callbacks (prim/windows/prim.c, mingw)
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    if (!*(volatile const char *)g_marker) return FALSE;   // never: the read keeps the version marker in the file (--gc-sections)
    // attila64\plugins\perffix64.dll: g_dir = attila64, g_root = the game folder above it
    wchar_t *s = GetModuleFileNameW(self, g_dir, MAX_PATH) < MAX_PATH - 40 ? wcsrchr(g_dir, L'\\') : NULL;
    if (s) *s = 0, s = wcsrchr(g_dir, L'\\');
    if (s) *s = 0;
    else g_dir[0] = 0;
    wcscpy(g_root, g_dir);
    s = wcsrchr(g_root, L'\\');
    if (s) *s = 0;
    else g_root[0] = 0;
    return TRUE;
}
