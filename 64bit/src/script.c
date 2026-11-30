// For modders: loose Lua scripts and a Lua console inside the game's own Lua. Only with a lua_ext\ folder in attila64\;
// without one nothing is looked up, allocated, changed or run.
//  - Every script environment the game makes (a campaign, a battle; the main menu has none) gets ext_print(...) and then
//    runs every lua_ext\*.lua, in name order.
//  - Ctrl+` opens a console window. A line typed there runs in the newest environment (or the one picked with /env N);
//    "1+1" prints 2. /envs lists the environments, /reload runs the scripts again.
//  - What they print and every error goes to the console and to lua_ext\lua_ext.log (appended; started afresh past 8 MB).
// The 32-bit script.c's design, on the 64-bit game (Feral's Linux build, its symbols name every function below).
//
// In the game (Lua 5.1 linked into the game file; the Linux calling convention; numbers are floats): the 11 API
// functions named below are called. Each is the whole function, so a game file with another Lua in it leaves the
// extender off. The game makes each environment in env_new: a Lua thread (stored at the environment's +0) whose
// globals are a table of its own that falls back to the shared ones, listed in a chain of nodes (+8 the next node,
// +0x10 the environment). The chain's first node is read through the address in env_remove's first load (mov rcx,
// [first]); its end is the address env_remove compares with at +0xB (mov eax, end). Globals are index -10002 and "all
// results" is -1 in the game's own calls too (env_new: mov esi, 0FFFFD8EEh; lua_pcall: cmp edx, -1).
// Lua is run only on the thread that makes the environments: the call of lua_newthread in env_new is redirected to
// note that thread (one call; the frame point of this plugin is the loader's Present, and which thread presents is not
// known offline). If environments are made on two threads, nothing is run.
//@ lua_gettop       0x355FA60 0x0D    (L): the number of values on the stack
//@ lua_settop       0x355FA70 0x6E    (L, index)
//@ lua_pushvalue    0x355FE20 0xCF    (L, index)
//@ lua_pushstring   0x3561310 0x79    (L, text)
//@ lua_getfield     0x3561680 0x110   (L, index, key)
//@ lua_setfield     0x3561CB0 0x114   (L, index, key)
//@ lua_pushcclosure 0x3561490 0xA2    (L, function, upvalues)
//@ lua_pcall        0x35622E0 0x12B   (L, arguments, results, error handler)
//@ lua_status       0x3562560 0x05    (L): 0, or 1 for a thread that has yielded
//@ lua_tolstring    0x3560B20 0x1E9   (L, index, length out)
//@ luaL_loadbuffer  0x3563FE0 0x22    (L, text, length, chunk name)
//@ env_new          0x2E03D20 0x20E   ScriptManager::CreateThread(State&, State*): call lua_newthread at +0xAD, mov [r15], rax at +0xB2; the node is linked from +0x16C
//@ env_remove       0x2E04200 0x127   ScriptManager::ReleaseThread(State&): walks the chain by node +8, compares node +0x10
#include "base.h"
#include "script.sites.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct lua_State lua_State;
typedef int GAME_CALL (*lua_CFunction)(lua_State *L);
enum { GLOBALS = -10002, ALL = -1 };
static struct {   // in the order of the //@ lines
    int GAME_CALL (*gettop)(lua_State *L);
    void GAME_CALL (*settop)(lua_State *L, int index);
    void GAME_CALL (*pushvalue)(lua_State *L, int index);
    void GAME_CALL (*pushstring)(lua_State *L, const char *text);
    void GAME_CALL (*getfield)(lua_State *L, int index, const char *key);
    void GAME_CALL (*setfield)(lua_State *L, int index, const char *key);
    void GAME_CALL (*pushcclosure)(lua_State *L, lua_CFunction f, int upvalues);
    int GAME_CALL (*pcall)(lua_State *L, int arguments, int results, int handler);
    int GAME_CALL (*status)(lua_State *L);
    const char *GAME_CALL (*tolstring)(lua_State *L, int index, size_t *length);
    int GAME_CALL (*loadbuffer)(lua_State *L, const char *text, size_t length, const char *name);
} lua;

// The thread that makes the environments (written by the stub below on the game's thread, read each frame).
volatile LONG script_tid, script_mixed;   // not static: the stub's assembly names them
void *script_newthread;                   // the game's lua_newthread
__attribute__((naked, used)) static void stub_newthread(void) {   // gs:[48h]: the thread's id, what GetCurrentThreadId reads
    __asm__("push %rax\n push %rcx\n mov %gs:0x48, %eax\n mov script_tid(%rip), %ecx\n test %ecx, %ecx\n jz 1f\n cmp %eax, %ecx\n je 2f\n"
            "movl $1, script_mixed(%rip)\n jmp 2f\n1: mov %eax, script_tid(%rip)\n2: pop %rcx\n pop %rax\n jmp *script_newthread(%rip)\n");
}

enum { ENVS = 32, LINES = 64, LINE = 1024 };
static struct {   // allocated when lua_ext\ is there
    uint8_t **first, *end;              // in the game: the first node's place and the address that ends the chain
    struct { void *env; lua_State *T; unsigned id, frames, loaded; } env[ENVS];
    unsigned envs, ids, picked;         // picked: the console's environment, 0 = the newest
    char line[LINES][LINE];             // typed in the console: its thread adds at head, the frame takes from tail
    volatile LONG head, tail;
    wchar_t dir[MAX_PATH];              // attila64\lua_ext
    HANDLE log;
    HWND window;
    int key_down, told;
} *x;

static void out(const char *s) {
    HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD w;
    if (GetConsoleWindow() && console && console != INVALID_HANDLE_VALUE) {
        WriteConsoleA(console, s, (DWORD)strlen(s), &w, NULL);
        WriteConsoleA(console, "\r\n", 2, &w, NULL);
    }
    WriteFile(x->log, s, (DWORD)strlen(s), &w, NULL);
    WriteFile(x->log, "\r\n", 2, &w, NULL);
}
static void outf(const char *fmt, ...) {
    char b[1024];
    va_list a;
    va_start(a, fmt);
    _vsnprintf(b, sizeof b - 1, fmt, a);
    va_end(a);
    b[sizeof b - 1] = 0;
    out(b);
}

// Every Lua call that can raise an error runs inside pcall: an error with no pcall around it makes Lua 5.1 call exit(),
// and the game would close without a word. Looking a global up can raise one (a script's __index).
static int GAME_CALL tostring_of(lua_State *L) {   // (value): tostring(value) or the error's message, on top either way
    lua.getfield(L, GLOBALS, "tostring");
    lua.pushvalue(L, 1);
    lua.pcall(L, 1, 1, 0);
    return 1;
}
static const char *text_of(lua_State *L, int index) {   // leaves one value on the stack
    lua.pushcclosure(L, tostring_of, 0);
    lua.pushvalue(L, index);
    if (lua.pcall(L, 1, 1, 0)) return "(tostring failed)";
    const char *s = lua.tolstring(L, -1, NULL);
    return s ? s : "(tostring gave no string)";
}

static int GAME_CALL ext_print(lua_State *L) {   // like print, into the console and lua_ext.log
    char line[2048] = "";
    int n = lua.gettop(L), len = 0;
    for (int i = 1; i <= n && len < (int)sizeof line - 1; i++) {
        int more = _snprintf(line + len, sizeof line - 1 - len, i > 1 ? "\t%s" : "%s", text_of(L, i));
        len = more < 0 ? (int)sizeof line - 1 : len + more;
        lua.settop(L, n);
    }
    line[len] = 0;
    out(line);
    return 0;
}
static int GAME_CALL set_print(lua_State *L) {
    lua.pushcclosure(L, ext_print, 0);
    lua.setfield(L, GLOBALS, "ext_print");
    return 0;
}

// Runs a chunk in T. shown: a console line; what it returns is printed, and a line that is an expression is returned.
static void run(lua_State *T, const char *code, size_t len, const char *name, int shown) {
    static const char print[] = "local print=ext_print return ";
    char line[sizeof print + LINE];
    int top = lua.gettop(T), failed;
    if (shown) {
        memcpy(line, print, sizeof print - 1);
        memcpy(line + sizeof print - 1, code, len);
        failed = lua.loadbuffer(T, line, sizeof print - 1 + len, name);
        if (failed) {   // not an expression: as a statement
            lua.settop(T, top);
            memcpy(line + sizeof print - 8, code, len);
            failed = lua.loadbuffer(T, line, sizeof print - 8 + len, name);
        }
    } else failed = lua.loadbuffer(T, code, len, name);
    if (!failed) failed = lua.pcall(T, 0, shown ? ALL : 0, 0);
    if (failed) {
        const char *e = lua.tolstring(T, -1, NULL);
        outf("error: %s", e ? e : "(no message)");
    } else
        for (int i = 1, n = lua.gettop(T) - top; i <= n && i <= 16; i++) {
            out(text_of(T, top + i));
            lua.settop(T, top + n);
        }
    lua.settop(T, top);
}

static int has(lua_State *T, const char *global) {
    char code[64];
    int top = lua.gettop(T), n = _snprintf(code, sizeof code, "return %s ~= nil and 1 or nil", global);
    int yes = !lua.loadbuffer(T, code, (size_t)n, "=lua_ext") && !lua.pcall(T, 0, 1, 0) && lua.tolstring(T, -1, NULL);
    lua.settop(T, top);
    return yes;
}

// The script that follows `name` by name (the first one after ""), or 0. FindFirstFile's order is the file system's, and
// "*.lua" also matches "x.lua_old" through its 8.3 short name: only a file whose name really ends in .lua is a script.
static int next_script(wchar_t *name) {
    wchar_t pattern[MAX_PATH + 8], best[MAX_PATH] = L"";
    WIN32_FIND_DATAW fd;
    _snwprintf(pattern, MAX_PATH + 8, L"%ls\\*.lua", x->dir);
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        const wchar_t *ext = wcsrchr(fd.cFileName, L'.');
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && ext && !_wcsicmp(ext, L".lua") && _wcsicmp(fd.cFileName, name) > 0 &&
            (!best[0] || _wcsicmp(fd.cFileName, best) < 0))
            wcscpy(best, fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    wcscpy(name, best);
    return best[0] != 0;
}
static void run_scripts(lua_State *T) {
    wchar_t name[MAX_PATH] = L"", file[MAX_PATH * 2];
    char shown[16 + MAX_PATH * 3] = "@lua_ext/";   // the chunk's name: errors read "lua_ext/x.lua:3: ..."
    while (next_script(name)) {
        _snwprintf(file, MAX_PATH * 2, L"%ls\\%ls", x->dir, name);
        WideCharToMultiByte(CP_UTF8, 0, name, -1, shown + 9, sizeof shown - 9, NULL, NULL);
        HANDLE f = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) continue;
        DWORD size = GetFileSize(f, NULL), n = 0;
        char *text = size < 1 << 20 ? HeapAlloc(GetProcessHeap(), 0, size + 1) : NULL;
        if (!text) outf("%s: over 1 MB, not run", shown + 1);
        else if (ReadFile(f, text, size, &n, NULL)) {
            outf("running %s", shown + 1);
            run(T, text, n, shown, 0);
        }
        CloseHandle(f);
        if (text) HeapFree(GetProcessHeap(), 0, text);
    }
}

// The game's chain as it is now. An environment that left it, or whose thread is another one, is gone; a new one waits
// two frames before it is used (the game fills it in after it is listed). A next-node of 0 is a node being linked.
static void look(void) {
    void *seen[ENVS];
    unsigned n = 0, kept = 0;
    for (uint8_t *node = *x->first; node && node != x->end && n < ENVS; node = *(uint8_t **)(node + 8)) seen[n++] = *(void **)(node + 0x10);
    for (unsigned i = 0; i < x->envs; i++) {
        unsigned j = 0;
        while (j < n && (seen[j] != x->env[i].env || *(lua_State **)seen[j] != x->env[i].T)) j++;
        if (j < n) x->env[kept++] = x->env[i];
        else if (x->env[i].loaded) outf("env %u closed", x->env[i].id);
    }
    x->envs = kept;
    for (unsigned j = 0; j < n; j++) {
        unsigned i = 0;
        while (i < x->envs && x->env[i].env != seen[j]) i++;
        if (i == x->envs && x->envs < ENVS && *(lua_State **)seen[j]) {
            memset(&x->env[i], 0, sizeof x->env[i]);
            x->env[i].env = seen[j], x->env[i].T = *(lua_State **)seen[j], x->env[i].id = ++x->ids;
            x->envs++;
        }
    }
}
static lua_State *picked(void) {
    for (unsigned i = x->envs; i--;)
        if ((!x->picked || x->env[i].id == x->picked) && x->env[i].loaded) return x->env[i].T;
    return NULL;
}
static void list(void) {
    if (!x->envs) out("no script environment (the main menu has none; load a campaign or battle)");
    for (unsigned i = 0; i < x->envs; i++) {
        lua_State *T = x->env[i].T;
        int idle = !lua.status(T);   // nothing is run in a suspended thread: its globals go unnamed
        outf("%c env %u: %s%s%s", (x->picked ? x->env[i].id == x->picked : i == x->envs - 1) ? '*' : ' ', x->env[i].id, idle && has(T, "scripting") ? "scripting " : "",
             idle && has(T, "events") ? "events " : "", idle && has(T, "bm") ? "bm " : "");
    }
}

// A line as typed in the console; it runs at the next frame on the game's script thread. One caller at a time (the console's thread).
void script_line(const char *line) {
    if (!x || x->head - x->tail >= LINES) return;
    strncpy(x->line[x->head % LINES], line, LINE - 1);
    x->head++;
}
static void command(const char *line) {
    lua_State *T = picked();
    int reload = !strcmp(line, "/reload");
    outf("> %s", line);
    if (!strcmp(line, "/envs")) list();
    else if (!strncmp(line, "/env ", 5)) x->picked = (unsigned)atoi(line + 5), list();
    else if (line[0] == '/' && !reload) out("commands: /envs, /env N, /reload");
    else if (!T) out(reload ? "no script environment" : x->picked ? "that environment is gone (/env 0 selects the newest)" : "no script environment yet (load a campaign or battle)");
    else if (lua.status(T)) out("that environment is busy (suspended), try again");
    else if (reload) run_scripts(T);
    else run(T, line, strlen(line), "=console", 1);
}

// ---- the console window
static DWORD WINAPI reader(void *unused) {
    char line[LINE];
    DWORD n;
    (void)unused;
    while (ReadConsoleA(GetStdHandle(STD_INPUT_HANDLE), line, sizeof line - 1, &n, NULL)) {
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
        line[n] = 0;
        if (n) script_line(line);
    }
    return 0;
}
static BOOL WINAPI keep_running(DWORD event) { return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT; }   // neither may end the game
static void toggle_console(void) {
    if (x->window) {
        ShowWindow(x->window, IsWindowVisible(x->window) ? SW_HIDE : SW_SHOW);
        if (IsWindowVisible(x->window)) SetForegroundWindow(x->window);
    } else if (AllocConsole()) {
        x->window = GetConsoleWindow();
        SetConsoleTitleA("Attila Lua console - Ctrl+` hides it");
        SetConsoleCtrlHandler(NULL, TRUE);
        SetConsoleCtrlHandler(keep_running, TRUE);
        DeleteMenu(GetSystemMenu(x->window, FALSE), SC_CLOSE, MF_BYCOMMAND);   // closing a console window ends its process
        out("Lua console. Lines run in the selected script environment; '=' is not needed, \"1+1\" prints 2.\r\n"
            "/envs lists the environments, /env N selects one (/env 0: the newest), /reload runs lua_ext\\*.lua again.\r\n"
            "Hide it with Ctrl+` - closing this window from the taskbar closes the game too.");
        CloseHandle(CreateThread(NULL, 0, reader, NULL, 0, NULL));
    }
}

static void frame(void) {
    // Ctrl first: Windows answers for it from memory, for the ` key with a system call (the 32-bit measurement)
    int down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_OEM_3) & 0x8000);
    if (down && !x->key_down) {
        HWND front = GetForegroundWindow();
        DWORD process = 0;
        GetWindowThreadProcessId(front, &process);
        if (front && (process == GetCurrentProcessId() || front == x->window)) toggle_console();
    }
    x->key_down = down;
    if (script_tid && (script_mixed || (DWORD)script_tid != GetCurrentThreadId())) {   // Lua only on the thread that makes the environments
        if (!x->told++)
            say(script_mixed ? "script extender: the game makes script environments on more than one thread - no script or console line is run"
                             : "script extender: frames come on another thread than the game's scripts - no script or console line is run");
        return;
    }
    if (script_tid) look();   // before the first environment there is none to look for (and a line only gets "no script environment yet")
    for (unsigned i = 0; i < x->envs; i++) {
        lua_State *T = x->env[i].T;
        if (x->env[i].loaded || ++x->env[i].frames < 2 || lua.status(T)) continue;
        int top = lua.gettop(T);
        x->env[i].loaded = 1;
        lua.pushcclosure(T, set_print, 0);
        if (lua.pcall(T, 0, 0, 0)) outf("env %u: ext_print could not be set: %s", x->env[i].id, text_of(T, lua.gettop(T)));
        lua.settop(T, top);
        outf("env %u opened%s", x->env[i].id, has(T, "scripting") ? " (campaign scripting)" : "");
        run_scripts(T);
    }
    for (; x->tail != x->head; x->tail++) command(x->line[x->tail % LINES]);
}

// 1: on (lua_ext\ is there and the game's Lua is the known one). Needs the frame point (each_frame).
int script_install(void) {
    struct site *const api[] = {&S_lua_gettop, &S_lua_settop, &S_lua_pushvalue, &S_lua_pushstring, &S_lua_getfield, &S_lua_setfield, &S_lua_pushcclosure, &S_lua_pcall,
                                &S_lua_status, &S_lua_tolstring, &S_luaL_loadbuffer};
    void *at[sizeof api / sizeof *api];
    _Static_assert(sizeof at == sizeof lua, "one site for each function");
    wchar_t dir[MAX_PATH], file[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA a;
    int n = _snwprintf(dir, MAX_PATH, L"%ls\\lua_ext", g_dir), known = 1;
    if (n < 0 || n >= MAX_PATH - 16 || !GetFileAttributesExW(dir, GetFileExInfoStandard, &a) || !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    for (unsigned i = 0; i < sizeof api / sizeof *api; i++) known &= (at[i] = site(api[i])) != NULL;
    uint8_t *chain = site(&S_env_remove), *make = site(&S_env_new);
    if (!known || !chain || !make || !(x = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *x))) {
        say("script extender: lua_ext folder found, but this game build's Lua is not where expected - off");
        return 0;
    }
    memcpy(&lua, at, sizeof lua);
    x->first = (uint8_t **)(chain + 0xB + *(int32_t *)(chain + 7));   // mov rcx, [rip + first]
    x->end = (uint8_t *)(uintptr_t)*(uint32_t *)(chain + 0xC);       // mov eax, end
    wcscpy(x->dir, dir);
    // The log is added to, not emptied at a start: the extender was seen to start 8 more times during one campaign,
    // and each start wiped what a script had just logged. Past 8 MB it is begun again (also while another start has it open).
    _snwprintf(file, MAX_PATH, L"%ls\\lua_ext.log", dir);
    int big = GetFileAttributesExW(file, GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow > 8u << 20);
    x->log = CreateFileW(file, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, big ? CREATE_ALWAYS : OPEN_ALWAYS, 0, NULL);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[80];
    DWORD w;
    WriteFile(x->log, line, (DWORD)_snprintf(line, sizeof line, "---- %04u-%02u-%02u %02u:%02u:%02u process %lu ----\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                                             GetCurrentProcessId()), &w, NULL);
    script_newthread = call_target(make + 0xAD);
    call_to(make + 0xAD, (const void *)stub_newthread);
    each_frame(frame);
    say("script extender on: lua_ext\\*.lua run in each script environment, Ctrl+` opens the Lua console (lua_ext\\lua_ext.log)");
    return 1;
}
