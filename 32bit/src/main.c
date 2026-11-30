// dinput8.dll for Total War: ATTILA 1.6.0. empire.retail.dll imports DINPUT8.dll for DirectInput8Create (and nothing
// else: checked in the Steam and the GOG file), so Windows loads this DLL with the game's DLL, before any of the game's
// own start-up code has run. The six functions Windows' own dinput8.dll exports are passed on to it; everything else
// here puts the fixes in, each from its own file, and writes heapfix.log.
//@ main_trim 0x1126E0 0x4D   dlmalloc_trim; its first instruction is cmp dword ptr [mparams.magic], 0
#include "base.h"
#include "main.sites.h"
#include "version.h"
#include "panel.h"
#include <stdio.h>
#include <stdlib.h>

// ---- the parts
int heap_install(void), objpool_install(void), sort_install(void), parsort_install(void), batch_install(void), prefetch_install(void);
int round_campaign_install(void), round_x87_install(void), height_install(void), copy_install(void), texfix_install(void);
int fileio_install(void), attrcache_install(void), uikeep_install(void), menuver_install(void), soundguard_install(void);
int texguard_install(void), cull_install(void), uicache_install(void), diag_install(void), memwatch_install(void), script_install(void);
int frame_install(const wchar_t *dir);
void heap_thread_exit(void), sort_thread_exit(void), update_check(void), launcher_check(void), plugins_load(void);
extern int g_heap_srw, g_crash_logging, g_update_state, g_memwatch_trim;
extern volatile LONG g_partcull_on;
extern float g_partcull_px;

// ---- the D3D side: the game's renderer (gfx.c), the F8 panel (panel.c), the upscaling add-on (addon.c), Flag Wave (flag.c)
int gfx_install(void), addon_install(void), flag_install(void);

static int g_late;                        // installed from the DLL-load notification, not from DllMain

// ---- heapfix.log: one header line per game start; past 1 MB only about the newest 256 KB stay
static void log_open(void) {
    enum { MAX = 1 << 20, KEEP = 256 << 10 };
    static const char cut[] = "(older lines removed to keep this log short)\n";
    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH, L"%ls\\heapfix.log", g_dir);
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER size;
    DWORD n = 0, w;
    char *keep = f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &size) && size.QuadPart > MAX ? VirtualAlloc(NULL, KEEP + 1, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
    if (keep && SetFilePointer(f, -KEEP, NULL, FILE_END) != INVALID_SET_FILE_POINTER && ReadFile(f, keep, KEEP, &n, NULL)) {
        char *from = strstr(keep, "\n======== ");   // the first game start inside the kept part
        if (!from) from = strchr(keep, '\n');        // one start longer than that: its newest whole lines
        if (from && SetFilePointer(f, 0, NULL, FILE_BEGIN) == 0 && SetEndOfFile(f))
            WriteFile(f, cut, sizeof cut - 1, &w, NULL), WriteFile(f, from, n - (DWORD)(from - keep), &w, NULL);
    }
    if (keep) VirtualFree(keep, 0, MEM_RELEASE);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    // opened once and kept: an append needs no open (an open takes locks a crash or a freeze may hold)
    g_log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, 0, NULL);
    char head[160];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int len = _snprintf(head, sizeof head, "\r\n======== Attila Engine Performance Fix v%s - game started %04d-%02d-%02d %02d:%02d ========\r\n", MOD_VERSION_STR,
                        t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    WriteFile(g_log, head, (DWORD)len, &w, NULL);
}

// ---- heapfix.ini: written with these defaults when missing; later versions' new settings are added to an existing file
static const char INI[] =
    "; Attila Engine Performance Fix settings. 1 = on, 0 = off. Restart the game after a change.\r\n"
    "; The mod writes this file with the defaults when it is missing, and adds settings that a newer version brings.\r\n"
    "; It never changes a value you set (but the F8 panel saves its Culling pick here). Delete the file to get the defaults back.\r\n"
    "; (The older way still works too: an empty <name>_off.txt file in the game folder switches that fix off.)\r\n"
    "\r\n"
    "[fixes]\r\n"
    "; FPS\r\n"
    "memory_allocator=1\r\n"
    "small_object_pools=1\r\n"
    "render_list_sorts=1\r\n"
    "parallel_sort=1\r\n"
    "battle_draw_batching=1\r\n"
    "campaign_rounding=1\r\n"
    "x87_rounding=1\r\n"
    "terrain_height_cache=1\r\n"
    "small_memory_copies=1\r\n"
    "render_loop_prefetch=1\r\n"
    "battle_ui_cache=1\r\n"
    "; loading\r\n"
    "file_reading=1\r\n"
    "missing_file_cache=1\r\n"
    "battle_textures=1\r\n"
    "; menus\r\n"
    "menu_textures=1\r\n"
    "; stability\r\n"
    "sound_crash_guard=1\r\n"
    "texture_guard=1\r\n"
    "\r\n"
    "[mod]\r\n"
    "; which launcher Steam's Play button opens: 1 = Total War Mod Manager, 2 = CA's launcher\r\n"
    "launcher=1\r\n"
    "; copy a newer version from the Steam Workshop into the game folder at startup\r\n"
    "self_update=1\r\n"
    "; record crashes in heapfix.log (EXCEPTION lines)\r\n"
    "crash_logging=1\r\n"
    "; load other mods' DLLs from the plugins folder in the game folder (any name, e.g. plugins\\smoke.dll)\r\n"
    "plugins=1\r\n"
    "\r\n"
    "[tuning]\r\n"
    "; how many closed menus keep their textures (1-1024; fewer uses less memory)\r\n"
    "menu_textures_kept=1024\r\n"
    "; the memory pools' lock: yield (default) or srw (Windows' SRW lock: try it if the game stutters on an Intel CPU\r\n"
    "; with efficiency cores)\r\n"
    "pool_lock=yield\r\n"
    "; Culling: small parts of far-away soldiers (belts, quivers, bridles) are not drawn, for more fps in big battles:\r\n"
    "; off, light, normal or strong (also in the F8 panel, which saves its pick here)\r\n"
    "culling=light\r\n"
    "\r\n"
    "; The DLSS add-on has its own settings: FrameBridge\\settings.txt (F8 in game).\r\n";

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

// ---- Culling: off / light / normal / strong, from heapfix.ini [tuning] culling=; the F8 panel's pick is saved there
static const wchar_t *const CULL[4] = {L"off", L"light", L"normal", L"strong"};
static int g_culling, g_cull_ok;
static void culling_choose(int c) {
    g_culling = c >= 0 && c < 4 ? c : 0;
    if (g_culling) g_partcull_px = g_panel_cull_px[g_culling];
    InterlockedExchange(&g_partcull_on, g_culling > 0);
}
void culling_pick(int c) {   // from the F8 panel: applied now and saved
    culling_choose(c);
    WritePrivateProfileStringW(L"tuning", L"culling", CULL[g_culling], g_ini);
    say("culling: %ls (picked in the F8 panel, saved in heapfix.ini)", CULL[g_culling]);
}

// ---- a fix's switch: <key>=0 in [fixes] of heapfix.ini, or the older <name>_off.txt in the game folder
enum { SWITCHED_OFF = -1, INACTIVE, ON, PARTLY };
static int off(const wchar_t *key, const wchar_t *file, const char *name, const char *then) {
    if (ini_int(L"fixes", key, 1) && !in_game_dir(file)) return 0;
    say("%s switched off (heapfix.ini or %ls) - %s", name, file, then);
    return 1;
}
static int fix(const wchar_t *key, const wchar_t *file, const char *name, const char *then, int (*install)(void)) {
    return off(key, file, name, then) ? SWITCHED_OFF : install();
}
static int flag_wave_off(void) { return off(L"flag_wave", L"flagwave_off.txt", "flag wave", "not installed"); }

// Everything that changes the game, once empire.retail.dll is in memory and before its own start-up code runs.
static void install(HMODULE game) {
    static int done;
    if (done) return;
    done = 1;
    game_is(game);
    ini_open();
    g_crash_logging = ini_int(L"mod", L"crash_logging", 1) != 0;
    diag_install();   // version, game build, system, settings, mods; crash records
    if (ini_int(L"mod", L"self_update", 1)) update_check();   // a newer Workshop copy replaces this DLL for the next start
    else say("self-update off (self_update=0 in heapfix.ini)");
    launcher_check();   // Steam's Play button opens Total War Mod Manager; launcher=2 in heapfix.ini: CA's, left alone
    {   // the panel's pop-ups: a newer version was installed; What's new on the first start of this one
        wchar_t seen[MAX_PATH];
        char v[16] = "";
        DWORD n = 0;
        _snwprintf(seen, MAX_PATH, L"%ls\\heapfix_seen.txt", g_dir);
        HANDLE f = CreateFileW(seen, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
        panel_update(g_update_state);
        if (f != INVALID_HANDLE_VALUE && ReadFile(f, v, sizeof v - 1, &n, NULL) && atoi(v) != MOD_VERSION_NUM) {
            panel_whatsnew();
            n = (DWORD)_snprintf(v, sizeof v, "%d\n", MOD_VERSION_NUM);
            if (SetFilePointer(f, 0, NULL, FILE_BEGIN) == 0 && SetEndOfFile(f)) WriteFile(f, v, n, &n, NULL);
        }
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    }
    // The game's dlmalloc has been used = its start-up code has run = this DLL came into a running game (it was not
    // loaded with the game's DLL): its code is being executed by other threads and is left alone.
    uint8_t *trim = site(&S_main_trim);
    if (trim && **(uint32_t **)(trim + 2)) {
        say("the game was already running when this DLL was loaded: nothing in it is changed (dinput8.dll must load with the game)");
        return;
    }

    enum { HEAP, POOL, SORTS, BATCH, X87, HEIGHT, COPY, PREFETCH, UI, FILES, MISSING, TEXTURES, MENUS, SOUND, TEXGUARD, ROWS };
    static const char *const row[ROWS] = {
        "FPS: memory allocator (heap)", "FPS: small-object pools", "FPS: render-list sorts", "FPS: battle draw batching", "FPS: x87 rounding",
        "FPS: terrain height cache", "FPS: small memory copies", "FPS: render-loop prefetch", "FPS: battle UI (unit cards drawn from a cache)",
        "Loading: file reading", "Loading: missing-file cache", "Loading: battle textures (sieges)",
        "Menus: textures stay loaded (no stutter on reopening)", "Stability: sound crash guard (huge battles)",
        "Stability: texture guard (crash when a battle, a campaign or the game closes)"};
    int st[ROWS];
    wchar_t v[16];
    ini_text(L"tuning", L"pool_lock", L"yield", v, 16);
    g_heap_srw = !_wcsicmp(v, L"srw");
    st[HEAP] = fix(L"memory_allocator", L"heapfix_off.txt", "memory allocator", "the game keeps its own heap", heap_install);
    st[POOL] = fix(L"small_object_pools", L"pool_off.txt", "pool free lookup", "not replaced", objpool_install);
    st[SORTS] = fix(L"render_list_sorts", L"sortfix_off.txt", "render-list sorts", "not replaced", sort_install);
    if (st[SORTS] > 0) fix(L"parallel_sort", L"parsort_off.txt", "soldier draw lists on several threads", "they are sorted on one thread, as before", parsort_install);
    st[BATCH] = fix(L"battle_draw_batching", L"batchfix_off.txt", "batch fix", "not installed", batch_install);
    int frame = frame_install(g_dir);
    if (frame) script_install();   // the Lua script extender: only with a lua_ext folder in the game folder
    st[HEIGHT] = fix(L"terrain_height_cache", L"heightcache_off.txt", "height cache", "not installed", height_install);
    st[COPY] = fix(L"small_memory_copies", L"memfast_off.txt", "memcpy fast path", "not installed", copy_install);
    st[PREFETCH] = fix(L"render_loop_prefetch", L"loopfetch_off.txt", "render loop prefetch", "not installed", prefetch_install);
    st[FILES] = fix(L"file_reading", L"fileio_off.txt", "file I/O fix", "not installed", fileio_install);   // before the missing-file cache: its open hook passes on to this one
    st[MISSING] = fix(L"missing_file_cache", L"attrcache_off.txt", "missing-file cache", "not installed", attrcache_install);
    st[TEXTURES] = fix(L"battle_textures", L"texfix_off.txt", "texture compression", "not replaced", texfix_install);
    st[MENUS] = fix(L"menu_textures", L"uikeep_off.txt", "menu textures fix", "freed when closed, as the game does", uikeep_install);
    menuver_install();   // the main menu: this mod's version under the game's
    if (in_game_dir(L"partcull_off.txt")) say("culling not installed (partcull_off.txt)");
    else g_cull_ok = cull_install() > 0;
    if (g_cull_ok) {
        ini_text(L"tuning", L"culling", L"light", v, 16);
        int c = v[0] >= L'0' && v[0] <= L'3' ? v[0] - L'0' : 0;
        for (int i = 1; i < 4; i++)
            if (!_wcsicmp(v, CULL[i])) c = i;
        culling_choose(c);
    }
    panel_culling(g_culling, g_cull_ok);
    st[SOUND] = fix(L"sound_crash_guard", L"soundguard_off.txt", "sound crash guard", "not installed", soundguard_install);
    st[TEXGUARD] = fix(L"texture_guard", L"texguard_off.txt", "texture guard", "not installed", texguard_install);
    st[UI] = fix(L"battle_ui_cache", L"uicache_off.txt", "battle UI cache", "the unit cards are drawn every frame, as the game does", uicache_install);
    g_memwatch_trim = st[HEAP] == ON;   // without the allocator fix there is nothing of ours to free: a failed map is only logged
    if (g_crash_logging) memwatch_install();   // failed file maps retried after a trim, low address space logged
    // The rounding fixes last of the code changes: they rewrite small blocks all over the game's code, and every other
    // fix has by now checked the code it relies on as the game file has it. Their checks run once a frame.
    int camp = 0, x87 = 0;
    if (!frame) say("rounding fixes not installed: no frame hook for their per-frame checks");
    else {
        camp = fix(L"campaign_rounding", L"campfix_off.txt", "campaign rounding fixes", "not installed", round_campaign_install);
        x87 = fix(L"x87_rounding", L"x87fix_off.txt", "x87 rounding fix", "not installed", round_x87_install);
    }
    st[X87] = x87 < 0 ? SWITCHED_OFF : x87 == ON && camp == ON ? ON : x87 > 0 || camp > 0 ? PARTLY : INACTIVE;

    // The D3D side, all on the game's own renderer code. The panel first: the add-on wraps the game's present after it,
    // so its part runs outside the panel's and the panel is drawn into the frame before the frame goes to the helper.
    // The add-on checks for itself (FrameBridge\helper64.exe, addon=off); Flag Wave only with a flag pack.
    if (!gfx_install()) say("the game's renderer is not the known code: no F8 panel, upscaling add-on or flag wave");
    else {
        panel_install();
        addon_install();
        if (!frame) say("flag wave not installed: no frame hook");
        else if (!flag_wave_off()) flag_install();
    }

    // other mods' DLLs from <game>\plugins, after every fix is in
    if (!ini_int(L"mod", L"plugins", 1)) say("plugins off (plugins=0 in heapfix.ini)");
    else if (g_late)   // Windows refuses LoadLibrary inside the DLL-load notification (error 1168)
        say("plugins NOT loaded: another program loaded dinput8.dll before the game, and Windows allows no DLL loading at that point - "
            "this game start runs without the plugins folder");
    else plugins_load();

    int on = 0;
    for (int i = 0; i < ROWS; i++) on += st[i] == ON;
    if (on == ROWS) say("STATUS: all %d fixes are on", ROWS);
    else say("STATUS: %d of %d fixes are on", on, ROWS);
    for (int i = 0; i < ROWS; i++)
        say("  %-4s %s%s", st[i] == ON ? "on" : st[i] == PARTLY ? "part" : "OFF", row[i],
            st[i] == SWITCHED_OFF ? " (switched off in heapfix.ini, or by its _off.txt file)"
            : st[i] == PARTLY ? " (only part of it fits this game version)"
            : st[i] == INACTIVE ? " (does not fit this game version, so it stays off; details above)" : "");
    say("  Culling: %ls%s", g_cull_ok ? CULL[g_culling] : L"not available", g_cull_ok ? " (optional; F8 panel or heapfix.ini [tuning] culling=)" : "");
}

// ---- the six exports of Windows' own dinput8.dll (loaded on first use, never inside DllMain)
static FARPROC real(const char *name) {
    static HMODULE m;
    wchar_t path[MAX_PATH];
    UINT n = m ? 0 : GetSystemDirectoryW(path, MAX_PATH - 14);   // SysWOW64 for this 32-bit game
    if (n && n < MAX_PATH - 14) wcscpy(path + n, L"\\dinput8.dll"), m = LoadLibraryW(path);
    return m ? GetProcAddress(m, name) : NULL;
}
HRESULT WINAPI stub_DirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID *o, LPUNKNOWN u) {
    HRESULT(WINAPI *f)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN) = (void *)real("DirectInput8Create");
    return f ? f(h, v, r, o, u) : E_FAIL;
}
HRESULT WINAPI stub_DllCanUnloadNow(void) {
    HRESULT(WINAPI *f)(void) = (void *)real("DllCanUnloadNow");
    return f ? f() : S_FALSE;
}
HRESULT WINAPI stub_DllGetClassObject(REFCLSID c, REFIID r, LPVOID *o) {
    HRESULT(WINAPI *f)(REFCLSID, REFIID, LPVOID *) = (void *)real("DllGetClassObject");
    return f ? f(c, r, o) : E_FAIL;
}
HRESULT WINAPI stub_DllRegisterServer(void) {
    HRESULT(WINAPI *f)(void) = (void *)real("DllRegisterServer");
    return f ? f() : E_FAIL;
}
HRESULT WINAPI stub_DllUnregisterServer(void) {
    HRESULT(WINAPI *f)(void) = (void *)real("DllUnregisterServer");
    return f ? f() : E_FAIL;
}
const void *WINAPI stub_GetdfDIJoystick(void) {
    const void *(WINAPI *f)(void) = (void *)real("GetdfDIJoystick");
    return f ? f() : NULL;
}

// Another program in the process (an overlay, another hook DLL) can load dinput8.dll before the game loads
// empire.retail.dll, and Windows then never runs this DllMain again: so wait for the game's DLL and install when it is
// mapped, which is still before its own start-up code runs.
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } NOTIF_STR;
typedef struct { ULONG Flags; const NOTIF_STR *FullDllName, *BaseDllName; PVOID DllBase; ULONG SizeOfImage; } NOTIF_DATA;
static VOID CALLBACK on_dll_loaded(ULONG reason, const NOTIF_DATA *d, PVOID context) {
    static const wchar_t want[] = L"empire.retail.dll";
    (void)context;
    if (reason != 1 || !d || !d->BaseDllName || d->BaseDllName->Length != sizeof want - sizeof(wchar_t) ||
        _wcsnicmp(d->BaseDllName->Buffer, want, sizeof want / sizeof(wchar_t) - 1) != 0)
        return;
    say("empire.retail.dll is loading now - installing the fixes");
    g_late = 1;
    install(d->DllBase);
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_THREAD_DETACH) heap_thread_exit(), sort_thread_exit();   // its cached blocks go back to their pools; its sort scratch is freed
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    wchar_t *slash = GetModuleFileNameW(self, g_dir, MAX_PATH) < MAX_PATH - 40 ? wcsrchr(g_dir, L'\\') : NULL;   // room for the names put behind it
    if (slash) *slash = 0;
    else g_dir[0] = 0;
    // One engine fix per game: a second copy (another dinput8.dll, one in plugins\, one under another name) would
    // patch the game twice. The first holds Local\AttilaEngineFix_<pid> while the game runs (other mods may open it to
    // see that the fix is there); a later copy finds it and stays out. Copies older than 7.4 do not take it.
    wchar_t name[64], me[MAX_PATH] = L"";
    _snwprintf(name, 64, L"Local\\AttilaEngineFix_%lu", GetCurrentProcessId());
    HANDLE one = CreateMutexW(NULL, FALSE, name);
    int second = one && GetLastError() == ERROR_ALREADY_EXISTS;
    if (g_dir[0] && !second) log_open();
    else if (g_dir[0]) {
        _snwprintf(me, MAX_PATH, L"%ls\\heapfix.log", g_dir);
        g_log = CreateFileW(me, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, 0, NULL);
    }
    if (second) {
        char shown[3 * MAX_PATH] = "";   // the path as UTF-8: the C library's %ls stops at a letter outside its code page
        GetModuleFileNameW(self, me, MAX_PATH);
        WideCharToMultiByte(CP_UTF8, 0, me, -1, shown, sizeof shown, NULL, NULL);
        say("Attila Engine Performance Fix " MOD_VERSION_STR ": another copy is already running in this game (%ls) - this one (%s) stays out; only one "
            "engine fix should be installed", name, shown);
        CloseHandle(one);
        DisableThreadLibraryCalls(self);
        return TRUE;   // the dinput8 exports still pass on to Windows' own DLL
    }
    // Pinned until the process ends: the crash handler, the DLL-load notification, the threads and the jumps into this
    // DLL stay in place that long. Some game exits unload this DLL while the process still runs (Windows Error
    // Reporting: "DINPUT8.dll_unloaded"); every exception after that would call an unmapped handler.
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)(void *)self, &pinned))
        say("could not pin this DLL in memory (error %lu): a game exit that unloads it early may crash", GetLastError());
    HMODULE game = GetModuleHandleW(L"empire.retail.dll");
    LONG(NTAPI *notify)(ULONG, VOID(CALLBACK *)(ULONG, const NOTIF_DATA *, PVOID), PVOID, PVOID *) =
        (void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification");
    PVOID cookie;
    if (game) install(game);
    else if (notify && notify(0, on_dll_loaded, NULL, &cookie) == 0)
        say("dinput8.dll was loaded before empire.retail.dll (by another program or DLL) - the fixes install when the game loads it");
    else say("dinput8.dll was loaded without the game's empire.retail.dll and cannot wait for it: nothing is installed");
    return TRUE;
}
