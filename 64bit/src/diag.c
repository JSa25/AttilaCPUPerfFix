// Crash records of this plugin, for bug reports. Sol's loader logs the PC (Windows, processor, memory, graphics cards,
// screens, drive, the game folder's DLLs), the mods it loads and, at a crash, its own CRASH lines (registers, the stack's
// game and loader addresses): every line of ours goes into its log too, so none of that is repeated here. What it
// cannot know is added: where a crash is by module (the game file, a Windows DLL, this plugin), whether this plugin's
// code is at the fault or on the call stack, and a minidump.
//
// The loader's handler is a vectored one, added before plugins load, and it ends the game at every exception but a C++
// one (E06D7363) and three debugger notices with the top bit clear (loader.c crash_filter). So with [mod]
// crash_logging on (the default) a vectored handler goes in front of it here, and the first exception it would end the
// game with gets: "crash: the game ends on exception ..." (code, where, thread), when this plugin's code is at the
// fault or behind a call on the thread's stack an "EXCEPTION ..." line, and a minidump attila64\crash_<date>_<time>.dmp
// (the newest 3 kept). Then the loader's handler runs as before.
//
// A record must not make the crash worse: the crashed thread may hold the heap's or the loader's lock, or have no stack
// left. So the lines are formatted by put() below (no C library) into static buffers, modules are found with VirtualQuery
// and named from their PE export directory (no loader call), and each line goes out as one WriteFile to the log handle
// opened at start (and to the loader's log, whose own handler writes there next anyway). The dump is written by a thread
// of its own (dbghelp loaded at the start, from System32), not when the fault is in Windows' memory manager and not while
// this thread holds the loader's lock: dbghelp would wait for them.
#include "parts.h"
#include <stdarg.h>
#include <stdio.h>
#include <dbghelp.h>

extern IMAGE_DOS_HEADER __ImageBase;   // this plugin
static uintptr_t g_self, g_self_end, g_code, g_code_end, g_stubs, g_game_end, g_ntdll, g_ntdll_end;
static DWORD g_main_tid;
static volatile LONG g_once;

// ---- text without the C library: %s, %u (unsigned), %x (uintptr_t, hex); a width pads with zeros. Up to end, no 0.
static char *put(char *p, char *end, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    for (; *fmt && p < end; fmt++) {
        if (*fmt != '%') { *p++ = *fmt; continue; }
        unsigned width = 0, n = 0;
        for (fmt++; *fmt >= '0' && *fmt <= '9'; fmt++) width = width * 10 + (unsigned)(*fmt - '0');
        if (*fmt == 's') {
            for (const char *s = va_arg(a, const char *); *s && p < end;) *p++ = *s++;
            continue;
        }
        uint64_t v = *fmt == 'x' ? (uint64_t)va_arg(a, uintptr_t) : va_arg(a, unsigned), base = *fmt == 'x' ? 16 : 10;
        char d[24];
        do d[n++] = "0123456789ABCDEF"[v % base]; while (v /= base);
        while (n < width && n < sizeof d) d[n++] = '0';
        while (n && p < end) *p++ = d[--n];
    }
    va_end(a);
    return p;
}
static void line(char *text, char *p) {   // one line: perffix64.log (time first, one append) and the loader's log
    static char out[1024];
    SYSTEMTIME t;
    DWORD w;
    GetLocalTime(&t);
    *p = 0;
    char *q = put(out, out + sizeof out - 2, "%02u:%02u:%02u.%03u %s", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, text);
    *q++ = '\r', *q++ = '\n';
    WriteFile(g_log, out, (DWORD)(q - out), &w, NULL);
    if (g_loader_log) g_loader_log("perffix64: %s", text);
}

// The image an address is code of: its base and name, from VirtualQuery and the image's export directory (read only
// where it can be: a fault here would be a second crash). NULL when it is no image's code.
static int readable(const void *p, size_t n) {
    MEMORY_BASIC_INFORMATION m;
    return VirtualQuery(p, &m, sizeof m) && m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           (const BYTE *)p + n <= (const BYTE *)m.BaseAddress + m.RegionSize;
}
static const char *image_of(uintptr_t a, uintptr_t *base) {
    MEMORY_BASIC_INFORMATION m;
    if (a < 0x10000 || !VirtualQuery((void *)a, &m, sizeof m) || m.Type != MEM_IMAGE || m.State != MEM_COMMIT ||
        !(m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return NULL;
    const BYTE *b = m.AllocationBase;
    const IMAGE_DOS_HEADER *dh = (const void *)b;
    *base = (uintptr_t)b;
    if (!readable(dh, sizeof *dh) || dh->e_magic != IMAGE_DOS_SIGNATURE || (DWORD)dh->e_lfanew > 4096) return "image";
    const IMAGE_NT_HEADERS64 *nt = (const void *)(b + dh->e_lfanew);
    if (!readable(nt, sizeof *nt) || nt->Signature != IMAGE_NT_SIGNATURE) return "image";
    DWORD size = nt->OptionalHeader.SizeOfImage;
    const IMAGE_DATA_DIRECTORY *d = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const IMAGE_EXPORT_DIRECTORY *ed = (const void *)(b + d->VirtualAddress);
    return d->VirtualAddress && d->Size && d->VirtualAddress < size && readable(ed, sizeof *ed) && ed->Name && ed->Name < size && readable(b + ed->Name, 1)
               ? (const char *)(b + ed->Name) : "image";
}
// "Attila+0x1234" for the game file (the loader maps it, it is no Windows module), this plugin and its stubs by name,
// "name.dll+0x1234" for a module's code, else the bare address
static char *where(char *p, char *end, uintptr_t a) {
    uintptr_t base;
    const char *name;
    if (a >= (uintptr_t)g_game && a < g_game_end) return put(p, end, "Attila+0x%x", a - (uintptr_t)g_game);
    if (a - g_self < g_self_end - g_self) return put(p, end, "perffix64.dll+0x%x", a - g_self);
    if (g_stubs && a - g_stubs < 0x10000) return put(p, end, "perffix64 stubs+0x%x", a - g_stubs);
    if ((name = image_of(a, &base)) != NULL) return put(p, end, "%s+0x%x", name, a - base);
    return put(p, end, "0x%x", a);
}
// a return address of this plugin's code: in its code, right behind a call (E8 rel32, or FF /2 in its 2, 3, 6, 7 byte
// forms); a plain number on the stack that only lies in its range (its handle, a pointer to its data) does not count
static int our_return(uintptr_t a) {
    if (a - g_code - 7 >= g_code_end - g_code - 7) return 0;
    const uint8_t *p = (const uint8_t *)a;
    if (p[-5] == 0xE8) return 1;
    static const int back[4] = {2, 3, 6, 7};
    for (int k = 0; k < 4; k++)
        if (p[-back[k]] == 0xFF && (p[-back[k] + 1] & 0x38) == 0x10) return 1;
    return 0;
}
static const char *code_name(DWORD c) {
    switch (c) {
    case EXCEPTION_ACCESS_VIOLATION: return " (access violation)";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return " (illegal instruction)";
    case EXCEPTION_PRIV_INSTRUCTION: return " (privileged instruction)";
    case EXCEPTION_STACK_OVERFLOW: return " (stack overflow)";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return " (integer divide by zero)";
    case EXCEPTION_IN_PAGE_ERROR: return " (in-page error: a file or disk read failed)";
    case EXCEPTION_BREAKPOINT: return " (breakpoint)";
    case 0xC0000374: return " (heap corruption)";
    case 0xC0000409: return " (stack buffer overrun / fast fail)";
    default: return "";
    }
}

// ---- the minidump, by its own thread
typedef BOOL(WINAPI *dump_fn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, void *, void *);
static HANDLE g_go, g_done;
static EXCEPTION_POINTERS *g_ep;
static DWORD g_tid, g_kb, g_err;
static int g_have, g_ok;   // dbghelp's MiniDumpWriteDump found; the dump written
static wchar_t g_name[40];

static DWORD WINAPI dump_thread(void *arg) {
    (void)arg;
    wchar_t p[MAX_PATH], all[MAX_PATH];
    UINT n = GetSystemDirectoryW(p, MAX_PATH - 16);
    HMODULE d = n && n < MAX_PATH - 16 ? LoadLibraryW(wcscat(p, L"\\dbghelp.dll")) : NULL;
    dump_fn write = d ? (dump_fn)(void *)GetProcAddress(d, "MiniDumpWriteDump") : NULL;
    WaitForSingleObject(g_go, INFINITE);
    // the older dumps: the newest 2 stay, so with this one there are 3; only now (a player who starts again before
    // reporting keeps the dump); the names sort by time
    _snwprintf(all, MAX_PATH, L"%ls\\crash_*.dmp", g_dir);
    for (;;) {
        WIN32_FIND_DATAW fd;
        wchar_t oldest[MAX_PATH];
        int files = 0;
        HANDLE h = FindFirstFileW(all, &fd);
        if (h == INVALID_HANDLE_VALUE) break;
        do if (!files++ || wcscmp(fd.cFileName, oldest) < 0) wcscpy(oldest, fd.cFileName); while (FindNextFileW(h, &fd));
        FindClose(h);
        _snwprintf(p, MAX_PATH, L"%ls\\%ls", g_dir, oldest);
        if (files <= 2 || !DeleteFileW(p)) break;
    }
    if ((g_have = write != NULL)) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        _snwprintf(g_name, 40, L"crash_%04u%02u%02u_%02u%02u%02u.dmp", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        _snwprintf(p, MAX_PATH, L"%ls\\%ls", g_dir, g_name);
        HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        MINIDUMP_EXCEPTION_INFORMATION ei = {g_tid, g_ep, FALSE};
        // threads, their stacks and the memory those point at, unloaded modules: a few MB, not the whole heap
        BOOL ok = f != INVALID_HANDLE_VALUE &&
                  write(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules, &ei, NULL, NULL);
        g_ok = ok, g_err = ok ? 0 : GetLastError();
        g_kb = ok ? GetFileSize(f, NULL) >> 10 : 0;
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        if (!ok) DeleteFileW(p);
    }
    SetEvent(g_done);
    return 0;
}

// ---- the record: the first exception the loader ends the game with
static LONG CALLBACK on_exception(EXCEPTION_POINTERS *e) {
    static char text[1024], list[256];   // static: a stack overflow's record needs no stack
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    DWORD code = r->ExceptionCode, tid = GetCurrentThreadId();
    if (!(code & 0x80000000u) || code == 0xE06D7363u || InterlockedExchange(&g_once, 1)) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t at = (uintptr_t)r->ExceptionAddress;
    char *end = text + sizeof text - 1;
    line(text, put(where(put(text, end, "crash: the game ends on exception %8x%s at ", (uintptr_t)code, code_name(code)), end, at), end, ", %s thread %u",
                   tid == g_main_tid ? "the main" : "a", tid));
    // this plugin at the fault, or behind a call on this thread's own stack (not with no stack left)
    char *p = list;
    int found = 0;
    const NT_TIB *tib = (const NT_TIB *)NtCurrentTeb();
    uintptr_t sp = (uintptr_t)e->ContextRecord->Rsp, top = (uintptr_t)tib->StackBase;
    if (code != EXCEPTION_STACK_OVERFLOW && sp >= (uintptr_t)tib->StackLimit && sp < top && !(sp & 7))
        for (const uintptr_t *s = (const uintptr_t *)sp; (uintptr_t)(s + 1) <= top && s < (const uintptr_t *)sp + 512 && found < 4; s++)
            if (our_return(*s)) p = put(p, list + sizeof list - 1, "%sperffix64.dll+0x%x", found++ ? ", " : "", *s - g_self);
    *p = 0;
    if (at - g_self < g_self_end - g_self || (g_stubs && at - g_stubs < 0x10000))
        line(text, put(where(put(text, end, "EXCEPTION %8x inside the engine fix: ", (uintptr_t)code), end, at), end,
                       " (thread %u) - please report this with the log; heapfix.ini switches single fixes off", tid));
    else if (found)
        line(text, put(text, end, "EXCEPTION %8x with the engine fix on the call stack (%s; thread %u) - please report this with the log; heapfix.ini "
                       "switches single fixes off", (uintptr_t)code, list, tid));
    // the dump: not with Windows' memory manager broken or a fault inside ntdll (dbghelp takes the heap's lock), not while
    // this thread holds the loader's lock (PEB +0x110, a critical section whose owner is a thread id)
    const RTL_CRITICAL_SECTION *loader = *(RTL_CRITICAL_SECTION *const *)(__readgsqword(0x60) + 0x110);   // TEB +0x60: the PEB
    if (!g_go) return EXCEPTION_CONTINUE_SEARCH;
    if (code == 0xC0000374 || at - g_ntdll < g_ntdll_end - g_ntdll) line(text, put(text, end, "crash: no dump (the crash is in Windows' memory manager)"));
    else if (loader && (DWORD)(uintptr_t)loader->OwningThread == tid) line(text, put(text, end, "crash: no dump (it happened while Windows was loading a DLL)"));
    else {
        g_ep = e, g_tid = tid;
        SetEvent(g_go);
        if (WaitForSingleObject(g_done, 15000) != WAIT_OBJECT_0) line(text, put(text, end, "crash: the dump took longer than 15 s - it may be incomplete"));
        else if (g_ok) {
            char name[40];
            for (int i = 0; i < 39; i++) name[i] = (char)g_name[i];
            name[39] = 0;
            line(text, put(text, end, "crash: dump %s (%u KB) in the attila64 folder - please attach it and perffix64.log to a crash report", name, g_kb));
        } else if (!g_have) line(text, put(text, end, "crash: no dump written (no dbghelp.dll)"));
        else line(text, put(text, end, "crash: no dump written (dbghelp failed, error 0x%x)", (uintptr_t)g_err));
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int diag_install(int crash_logging) {
    if (!crash_logging) return say("crash logging: off (crash_logging=0 in heapfix.ini)"), 0;
    const IMAGE_NT_HEADERS64 *nt = (const void *)((const BYTE *)&__ImageBase + __ImageBase.e_lfanew);
    g_self = (uintptr_t)&__ImageBase, g_self_end = g_self + nt->OptionalHeader.SizeOfImage, g_code = g_self_end;
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            if (g_self + sec->VirtualAddress < g_code) g_code = g_self + sec->VirtualAddress;
            if (g_self + sec->VirtualAddress + sec->Misc.VirtualSize > g_code_end) g_code_end = g_self + sec->VirtualAddress + sec->Misc.VirtualSize;
        }
    // base.c's one 64 KB block of stubs: 16 bytes of it give its address (its start is 64 KB aligned)
    g_stubs = (uintptr_t)stub(NULL, 1) & ~(uintptr_t)0xFFFF;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const IMAGE_NT_HEADERS64 *nn = (const void *)((const BYTE *)ntdll + ((const IMAGE_DOS_HEADER *)ntdll)->e_lfanew);
    g_ntdll = (uintptr_t)ntdll, g_ntdll_end = g_ntdll + nn->OptionalHeader.SizeOfImage;
    // the game file's end: its last load segment (the ELF program headers at 0x400000, which main checked)
    uint64_t phoff, top = 0;
    uint16_t phnum;
    memcpy(&phoff, g_game + 32, 8), memcpy(&phnum, g_game + 56, 2);
    for (unsigned i = 0; i < phnum && i < 32; i++) {
        uint32_t type;
        uint64_t va, memsz;
        memcpy(&type, g_game + phoff + i * 56, 4), memcpy(&va, g_game + phoff + i * 56 + 16, 8), memcpy(&memsz, g_game + phoff + i * 56 + 40, 8);
        if (type == 1 && va + memsz > top) top = va + memsz;
    }
    g_game_end = (uintptr_t)top;
    g_main_tid = GetCurrentThreadId();   // plugins load on the game's main thread
    g_go = CreateEventW(NULL, TRUE, FALSE, NULL), g_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE t = g_go && g_done ? CreateThread(NULL, 256 << 10, dump_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL) : NULL;
    if (t) CloseHandle(t);
    else g_go = NULL;
    AddVectoredExceptionHandler(1, on_exception);   // in front of the loader's: it writes, then the loader's runs
    say("crash logging: on (a crash gets crash: lines here and a crash_*.dmp file in this folder, the newest 3 kept)");
    return 1;
}
