#include "base.h"
#include <stdarg.h>
#include <stdio.h>

uint8_t *const g_game = (uint8_t *)0x400000;
HANDLE g_log = INVALID_HANDLE_VALUE;
void (*g_loader_log)(const char *fmt, ...);

void say(const char *fmt, ...) {
    char b[4096];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = _snprintf(b, 32, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    memset(b + n, 0, sizeof b - n);
    int m = _vsnprintf(b + n, sizeof b - n - 2, fmt, a);
    va_end(a);
    // -1: the line was cut at the buffer's end, or a %ls text has a letter the C library cannot write (it stops there)
    m = m < 0 ? (int)strlen(b + n) : m;
    if (g_loader_log) g_loader_log("perffix64: %s", b + n);
    n += m;
    b[n++] = '\r';
    b[n++] = '\n';
    DWORD w;
    WriteFile(g_log, b, (DWORD)n, &w, NULL);   // one append: lines of several threads never mix
}

uint8_t *site(struct site *s) {
    if (!s->known) {   // 1 verified, 2 not; asked once, so the part's own change does not fail its next look
        uint32_t h = 0x811C9DC5u;
        if (s->at >= (uintptr_t)g_game)
            for (uint32_t i = 0; i < s->len; i++) h = (h ^ ((const uint8_t *)s->at)[i]) * 0x01000193u;
        s->known = s->at >= (uintptr_t)g_game && h == s->hash ? 1 : 2;
        if (s->known == 2)
            say("the game's code is not the known one at %s (%p): the loader or another plugin changed it", s->name, (void *)s->at);
    }
    return s->known == 1 ? (uint8_t *)s->at : NULL;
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

// One block of executable memory below 2 GB, where every 32-bit jump of the game reaches (the game ends at 0x527D000).
void *stub(const void *code, unsigned n) {
    static uint8_t *arena;
    static unsigned used;
    enum { SIZE = 0x10000 };
    for (uintptr_t a = 0x7FF00000; !arena && a > 0x10000000; a -= 0x10000)
        arena = VirtualAlloc((void *)a, SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!arena || used + n > SIZE) return NULL;
    uint8_t *p = arena + used;
    used += (n + 15) & ~15u;
    if (code) memcpy(p, code, n);
    return p;
}

static int reach(const void *from, const void *to) {   // a rel32 from the end of a 5-byte instruction at `from`
    intptr_t d = (const uint8_t *)to - ((const uint8_t *)from + 5);
    return d == (int32_t)d;
}

static const void *near_to(const void *at, const void *to) {   // `to`, or a jmp [rip+0] to it where `at` can reach
    if (reach(at, to)) return to;
    uint8_t b[14] = {0xFF, 0x25};
    memcpy(b + 6, &to, 8);
    return stub(b, sizeof b);
}

static void rel32(uint8_t op, void *at, const void *to, unsigned len) {
    uint8_t b[16];
    memset(b, 0x90, sizeof b);   // the rest of the replaced instructions: never run
    b[0] = op;
    int32_t d = (int32_t)((const uint8_t *)to - ((uint8_t *)at + 5));
    memcpy(b + 1, &d, 4);
    poke(at, b, len);
}

void jump(void *at, const void *to, unsigned len) {
    const void *t = near_to(at, to);
    if (t) rel32(0xE9, at, t, len);
    else say("no executable memory below 2 GB: nothing changed at %p", at);
}

void *detour(void *at, const void *to, unsigned len) {
    uint8_t *t = stub(at, len + 14);   // the replaced bytes, then jmp [rip+0] back
    const void *j = t ? near_to(at, to) : NULL;
    if (!j) return NULL;
    const uint8_t *back = (uint8_t *)at + len;
    t[len] = 0xFF, t[len + 1] = 0x25, memset(t + len + 2, 0, 4), memcpy(t + len + 6, &back, 8);
    rel32(0xE9, at, j, len);
    return t;
}

void *call_target(const void *at) {
    int32_t d;
    memcpy(&d, (const uint8_t *)at + 1, 4);
    return (uint8_t *)at + 5 + d;
}

void call_to(void *at, const void *to) {
    const void *t = near_to(at, to);
    if (t) rel32(0xE8, at, t, 5);
    else say("no executable memory below 2 GB: nothing changed at %p", at);
}

void *import_hook(HMODULE m, const char *name, void *to) {
    const uint8_t *b = (const uint8_t *)m;
    const IMAGE_NT_HEADERS64 *nt = (const void *)(b + ((const IMAGE_DOS_HEADER *)b)->e_lfanew);
    const IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd->VirtualAddress) return NULL;
    for (const IMAGE_IMPORT_DESCRIPTOR *d = (const void *)(b + dd->VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        const IMAGE_THUNK_DATA64 *names = (const void *)(b + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA64 *iat = (void *)(b + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal) ||
                strcmp((const char *)((const IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData))->Name, name) != 0)
                continue;
            void *old = (void *)(uintptr_t)iat->u1.Function;
            if (old) poke(&iat->u1.Function, &to, sizeof to);
            return old;
        }
    }
    return NULL;
}

wchar_t g_dir[MAX_PATH], g_root[MAX_PATH];
static const wchar_t *path_of(const wchar_t *name, wchar_t *p) { return _snwprintf(p, MAX_PATH, L"%ls\\%ls", g_dir, name) > 0 ? p : L""; }

int in_dir(const wchar_t *name) {
    wchar_t p[MAX_PATH];
    return g_dir[0] && GetFileAttributesW(path_of(name, p)) != INVALID_FILE_ATTRIBUTES;
}

void ini_text(const wchar_t *section, const wchar_t *key, const wchar_t *def, wchar_t *out, unsigned n) {
    wchar_t p[MAX_PATH];
    if (g_dir[0]) GetPrivateProfileStringW(section, key, def, out, n, path_of(L"heapfix.ini", p));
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
