#include "base.h"
#include <stdarg.h>
#include <stdio.h>
#include <tlhelp32.h>

uint8_t *g_game;
int g_gog;
HANDLE g_log;

static const IMAGE_NT_HEADERS32 *headers(void) { return (const void *)(g_game + ((const IMAGE_DOS_HEADER *)g_game)->e_lfanew); }

void game_is(HMODULE m) {
    g_game = (uint8_t *)m;
    g_gog = headers()->FileHeader.TimeDateStamp == 0x6A4F4723;
}

void say(const char *fmt, ...) {
    char b[4096];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = _snprintf(b, 32, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    memset(b + n, 0, sizeof b - n);
    int m = _vsnprintf(b + n, sizeof b - n - 2, fmt, a);
    va_end(a);
    // -1: the line was cut at the buffer's end, or a %ls text has a letter the C library cannot write (it stops there);
    // either way what was written so far is the line
    n += m < 0 ? (int)strlen(b + n) : m;
    b[n++] = '\r';
    b[n++] = '\n';
    DWORD w;
    WriteFile(g_log, b, (DWORD)n, &w, NULL);   // one append: lines of several threads never mix
}

// FNV-1a of game code as it is in the file. In memory the loader has added (base - 0x10000000) to every address the
// relocation table lists (both builds are linked for 0x10000000 and are moved at every start), so that is taken off.
static uint32_t code_hash(uint32_t rva, uint32_t len) {
    const IMAGE_NT_HEADERS32 *nt = headers();
    uint8_t *b = rva + len <= nt->OptionalHeader.SizeOfImage ? HeapAlloc(GetProcessHeap(), 0, len) : NULL;
    if (!b) return 0;
    memcpy(b, g_game + rva, len);
    uint32_t delta = (uint32_t)(uintptr_t)g_game - 0x10000000u;
    const IMAGE_DATA_DIRECTORY *d = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    for (uint32_t off = 0; off + 8 <= d->Size;) {
        const IMAGE_BASE_RELOCATION *r = (const void *)(g_game + d->VirtualAddress + off);
        if (r->SizeOfBlock < 8) break;
        if (r->VirtualAddress + 0x1000 > rva && r->VirtualAddress < rva + len)
            for (const WORD *e = (const WORD *)(r + 1), *end = (const WORD *)((const uint8_t *)r + r->SizeOfBlock); e < end; e++) {
                uint32_t at = r->VirtualAddress + (*e & 0xFFF), v;
                if (*e >> 12 != IMAGE_REL_BASED_HIGHLOW || at < rva || at + 4 > rva + len) continue;
                memcpy(&v, b + at - rva, 4);
                v -= delta;
                memcpy(b + at - rva, &v, 4);
            }
        off += r->SizeOfBlock;
    }
    uint32_t h = 0x811C9DC5u;
    for (uint32_t i = 0; i < len; i++) h = (h ^ b[i]) * 0x01000193u;
    HeapFree(GetProcessHeap(), 0, b);
    return h;
}

uint8_t *site(struct site *s) {
    uint32_t rva = s->rva[g_gog];
    if (!s->known) {   // 1 verified, 2 not; asked once, so the fix's own change does not fail its next look
        s->known = rva && code_hash(rva, s->len) == s->hash[g_gog] ? 1 : 2;
        if (s->known == 2)
            say("the game's code is not the known one at %s (+0x%X): another game version, or something changed it", s->name, rva);
    }
    return s->known == 1 ? g_game + rva : NULL;
}

void poke(void *at, const void *bytes, unsigned n) {
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) {
        say("could not write %u bytes at %p (Windows error %lu)", n, at, GetLastError());
        return;
    }
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
}

static void rel32(uint8_t *op, const uint8_t *at, const void *to) {   // a 5-byte call / jmp for address `at`
    int32_t d = (int32_t)((const uint8_t *)to - (at + 5));
    memcpy(op + 1, &d, 4);
}

void jump(void *at, const void *to, unsigned len) {
    uint8_t b[16];
    memset(b, 0x90, sizeof b);   // the rest of the replaced instructions: never run
    b[0] = 0xE9;
    rel32(b, at, to);
    poke(at, b, len);
}

void *stub(const void *code, unsigned n) {
    static uint8_t *arena;
    static unsigned used;
    enum { SIZE = 0x10000 };
    if (!arena) arena = VirtualAlloc(NULL, SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!arena || used + n > SIZE) return NULL;
    uint8_t *p = arena + used;
    used += (n + 15) & ~15u;
    if (code) memcpy(p, code, n);
    return p;
}

void *detour(void *at, const void *to, unsigned len) {
    uint8_t *t = stub(at, len + 5);
    if (!t) return NULL;
    t[len] = 0xE9;
    rel32(t + len, t + len, (uint8_t *)at + len);
    jump(at, to, len);
    return t;
}

void *call_target(const void *at) {
    int32_t d;
    memcpy(&d, (const uint8_t *)at + 1, 4);
    return (uint8_t *)at + 5 + d;
}

void call_to(void *at, const void *to) {
    uint8_t b[5] = {0xE8};
    rel32(b, at, to);
    poke(at, b, 5);
}

void *import_hook(const char *name, void *to) {
    const IMAGE_DATA_DIRECTORY *dd = &headers()->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd->VirtualAddress) return NULL;
    for (const IMAGE_IMPORT_DESCRIPTOR *d = (const void *)(g_game + dd->VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        const IMAGE_THUNK_DATA32 *names = (const void *)(g_game + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA32 *iat = (void *)(g_game + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL32(names->u1.Ordinal) ||
                strcmp((const char *)((const IMAGE_IMPORT_BY_NAME *)(g_game + names->u1.AddressOfData))->Name, name) != 0)
                continue;
            void *old = (void *)(uintptr_t)iat->u1.Function;
            if (old) poke(&iat->u1.Function, &to, sizeof to);
            return old;
        }
    }
    return NULL;
}

// All threads are found before any is suspended: one suspended inside LoadLibrary holds the loader's lock, which
// looking threads up takes. Every thread is stopped, not only the game's own: other mods' threads call game code too.
// Nothing that takes a lock (heap, loader, C library) may run in busy() or write().
int paused(int (*busy)(uintptr_t eip), void (*write)(void)) {
    HANDLE th[1024];
    int n = 0, stopped = 0, clear = 1;
    DWORD pid = GetCurrentProcessId(), me = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te = {.dwSize = sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok && n < 1024; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == pid && te.th32ThreadID != me &&
            (th[n] = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID)))
            n++;
    CloseHandle(snap);
    while (stopped < n && clear) {
        CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
        if (SuspendThread(th[stopped]) == (DWORD)-1) {   // it has ended: out of the list, never resumed
            CloseHandle(th[stopped]);
            th[stopped] = th[--n];
        } else if (!GetThreadContext(th[stopped++], &c) || busy(c.Eip))
            clear = 0;
    }
    if (clear) write();
    for (int i = 0; i < n; i++) {
        if (i < stopped) ResumeThread(th[i]);
        CloseHandle(th[i]);
    }
    return clear;
}

void address_space(size_t *free_bytes, size_t *largest) {
    MEMORY_BASIC_INFORMATION m;
    *free_bytes = *largest = 0;
    for (uint8_t *a = (uint8_t *)0x10000; VirtualQuery(a, &m, sizeof m) == sizeof m; a = (uint8_t *)m.BaseAddress + m.RegionSize) {
        if (m.State == MEM_FREE) {
            *free_bytes += m.RegionSize;
            if (m.RegionSize > *largest) *largest = m.RegionSize;
        }
        if ((uint8_t *)m.BaseAddress + m.RegionSize < a) break;   // past the top
    }
}

wchar_t g_dir[MAX_PATH];
static const wchar_t *in_dir(const wchar_t *name, wchar_t *path) { return _snwprintf(path, MAX_PATH, L"%ls\\%ls", g_dir, name) > 0 ? path : L""; }

int in_game_dir(const wchar_t *name) {
    wchar_t p[MAX_PATH];
    return g_dir[0] && GetFileAttributesW(in_dir(name, p)) != INVALID_FILE_ATTRIBUTES;
}

void ini_text(const wchar_t *section, const wchar_t *key, const wchar_t *def, wchar_t *out, unsigned n) {
    wchar_t p[MAX_PATH];
    if (g_dir[0]) GetPrivateProfileStringW(section, key, def, out, n, in_dir(L"heapfix.ini", p));
    else wcsncpy(out, def, n - 1), out[n - 1] = 0;
}

int ini_int(const wchar_t *section, const wchar_t *key, int def) {
    static const wchar_t *const word[6] = {L"on", L"true", L"yes", L"off", L"false", L"no"};   // GetPrivateProfileInt reads "on" as 0
    wchar_t v[32];
    ini_text(section, key, L"", v, 32);
    if ((v[0] >= L'0' && v[0] <= L'9') || v[0] == L'-') return _wtoi(v);
    for (int i = 0; i < 6; i++)
        if (!_wcsicmp(v, word[i])) return i < 3;
    return def;
}
