// Diagnostics for bug reports: what heapfix.log needs to explain a problem on a PC we do not have.
//   At start: the mod's version and the process, the game build, Windows / CPU / RAM / address space, the GPUs and the
//   display, the game's preferences, the mods the launcher turned on, free disk space, other DLLs in the game folder
//   that hook the game, Mat's Attila Stability Fix.
//   With [mod] crash_logging on (default): crash records ("EXCEPTION n: ..." with module+offset, the thread, uptime and
//   frames, registers, the likely return addresses; the first of a session with the modules from outside Windows and a
//   minidump crash_YYYYMMDD_HHMMSS.dmp, the newest 3 kept), written at the first chance (the game and its crash reporter
//   still see every exception) and once more for the one nothing handled; and a freeze watchdog ("FREEZE? ...").
//
// A crash record must not make the crash worse: the crashed thread may hold the heap's or the loader's lock, or have no
// stack left. So a record is formatted by put() below (no C library) into static buffers, finds modules with
// VirtualQuery and their names in the PE export directory (no loader call), and goes out as one WriteFile to the log
// handle the loader opened at start. What can wait on such a lock (the modules' file names, the dump) comes after the
// record is on disk, and not at all where that lock is known to be at risk.
//
// In the game: FUN_101033e0 (cdecl: int, float) stores its first argument in a global of its own. Its only callers, in
// both builds, are three pairs of calls in the main loop (FUN_100c4940): (10000, 0.0) before and (0, 1.0) after each
// change of the game's state: the old state is destroyed and the new one created (a loading screen), and the step that
// follows it in the next pass. No path leaves a pair sideways, the global is written nowhere else and the game file
// holds 10000 in it. The loop's per-frame call (frame.c counts it) lies outside the pairs, so no frame is counted for as
// long as a load takes: while that global is not 0 the game is loading, and the watchdog waits.
// And FUN_100c6770 (cdecl: the exception's pointers), called from one place, the game's own crash handler: it loads
// <Windows>\System32\FaultRep.dll and calls its ReportFault. That call returns when Windows Error Reporting is done
// with the crash, which takes longer than 20 s: a main thread with that call's return address on its stack has crashed
// (and has its record), it is not frozen.
//@ state_mark 0x1033E0 0x18     movss xmm0,[esp+8]; mov eax,[esp+4]; mov [mark],eax (its address at +0xB); movss [..],xmm0; ret
//@ crash_report 0x0C6770 0xEA   ... LoadLibraryW; GetProcAddress(.., "ReportFault"); push 0; push the pointers; call eax at +0xCA: back at +0xCC
#include "base.h"
#include "diag.sites.h"
#include "version.h"
#include <stdarg.h>
#include <stdio.h>
#include <psapi.h>
#include <cpuid.h>

enum { MAX_RECORDS = 8 };   // a session: the first ones are what matters, and a loop of faults must not flood the log
int g_crash_logging = 1;    // heapfix.ini [mod] crash_logging: the loader sets it before diag_install()
extern volatile DWORD g_uikeep_tid __attribute__((weak));   // uikeep.c: the thread working on a menu picture right now, else 0
extern IMAGE_DOS_HEADER __ImageBase;                        // this DLL

static DWORD g_main_tid, g_exe, g_ntdll;   // the thread that loaded the game (the main loop runs on it); image bases
static HANDLE g_main_thread;
static ULONGLONG g_start;
static volatile LONG g_records, g_busy, g_dumped;
static const volatile LONG *g_loading;     // the game's state-change mark (above)
static DWORD g_reporting;                  // where the game's crash handler comes back to from ReportFault

// ---- text without the C library: %s, %d, %u, %X (an l before the letter is allowed: all are 32 bits here), a width
// pads with zeros. Writes at most up to end, never a terminator.
static char *put(char *p, char *end, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    for (; *fmt && p < end; fmt++) {
        if (*fmt != '%') { *p++ = *fmt; continue; }
        unsigned width = 0, n = 0;
        for (fmt++; *fmt >= '0' && *fmt <= '9'; fmt++) width = width * 10 + (unsigned)(*fmt - '0');
        if (*fmt == 'l') fmt++;
        if (*fmt == 's') {
            for (const char *s = va_arg(a, const char *); *s && p < end;) *p++ = *s++;
            continue;
        }
        unsigned v = va_arg(a, unsigned), base = *fmt == 'X' ? 16 : 10;
        char d[12];
        if (*fmt == 'd' && (int)v < 0) *p++ = '-', v = 0u - v;
        do d[n++] = "0123456789ABCDEF"[v % base]; while (v /= base);
        while (n < width && n < sizeof d) d[n++] = '0';
        while (n && p < end) *p++ = d[--n];
    }
    va_end(a);
    return p;
}
static void out(const char *s, const char *end) {   // one append: lines of several threads never mix
    DWORD w;
    WriteFile(g_log, s, (DWORD)(end - s), &w, NULL);
}

// n bytes at p in committed pages that can be read (one region: enough for the small headers read here)
static int readable(const void *p, DWORD n) {
    MEMORY_BASIC_INFORMATION m;
    return VirtualQuery(p, &m, sizeof m) && m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           (const BYTE *)p + n <= (const BYTE *)m.BaseAddress + m.RegionSize;
}
// The image an address is code of, and its name: VirtualQuery gives the image, its export directory the name (no
// loader lock). NULL when the address is not executable memory of an image. The headers are read only where they can
// be: a protector may leave them unreadable, and a fault here would be a second crash.
static const char *image_of(DWORD a, DWORD *base) {
    MEMORY_BASIC_INFORMATION m;
    if (a < 0x10000 || !VirtualQuery((void *)(uintptr_t)a, &m, sizeof m) || m.Type != MEM_IMAGE || m.State != MEM_COMMIT ||
        !(m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return NULL;
    const BYTE *b = m.AllocationBase;
    *base = (DWORD)(uintptr_t)b;
    const char *plain = *base == g_exe ? "exe" : "image";
    const IMAGE_DOS_HEADER *dh = (const void *)b;
    if (!readable(dh, sizeof *dh) || dh->e_magic != IMAGE_DOS_SIGNATURE || (DWORD)dh->e_lfanew > 4096) return plain;
    const IMAGE_NT_HEADERS32 *nt = (const void *)(b + dh->e_lfanew);
    if (!readable(nt, sizeof *nt) || nt->Signature != IMAGE_NT_SIGNATURE) return plain;
    DWORD size = nt->OptionalHeader.SizeOfImage;
    const IMAGE_DATA_DIRECTORY *d = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const IMAGE_EXPORT_DIRECTORY *ed = (const void *)(b + d->VirtualAddress);
    return d->VirtualAddress && d->Size && d->VirtualAddress < size && readable(ed, sizeof *ed) && ed->Name && ed->Name < size && readable(b + ed->Name, 1)
               ? (const char *)(b + ed->Name) : plain;
}
// "name.dll+0x1234" for code of a loaded module, else the bare address
static char *where(char *p, char *end, DWORD a) {
    DWORD base;
    const char *name = image_of(a, &base);
    return name ? put(p, end, "%s+0x%lX", name, a - base) : put(p, end, "%08lX", a);
}
// Up to max values of [sp, top) that point into a module's code, the likely return addresses; the last one goes to *last
static char *returns(char *p, char *end, const DWORD *sp, const DWORD *top, int max, DWORD *last) {
    DWORD base;
    for (int found = 0; sp < top && found < max && end - p > 80; sp++)
        if (image_of(*sp, &base)) p = where(put(p, end, " "), end, *last = *sp), found++;
    return p;
}
// Where the readable stack that holds sp ends: the end of sp's committed region, or sp when nothing can be read there
// (a wild ESP: scanning it faulted inside the handler, and that record and every later one were lost)
static const DWORD *stack_end(const DWORD *sp) {
    MEMORY_BASIC_INFORMATION m;
    return VirtualQuery(sp, &m, sizeof m) && m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD))
               ? (const DWORD *)((const BYTE *)m.BaseAddress + m.RegionSize) : sp;
}

static const char *code_name(DWORD c) {
    switch (c) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case EXCEPTION_IN_PAGE_ERROR: return "in-page error (file or disk read failed)";
    case 0xC0000374: return "heap corruption";
    case 0xC0000017: return "out of memory";
    default: return NULL;
    }
}

// Modules loaded from outside the Windows folder (overlays, injectors, other mods), found by walking the address space
// (no loader lock); the name only, the full path is in the dump. GetMappedFileNameA takes the process heap's lock.
static char *outside_modules(char *p, char *end) {
    MEMORY_BASIC_INFORMATION m;
    const BYTE *last = NULL;
    int n = 0;
    p = put(p, end, "  modules not from Windows:");
    for (BYTE *a = (BYTE *)0x10000; VirtualQuery(a, &m, sizeof m) == sizeof m && end - p > 80; a = (BYTE *)m.BaseAddress + m.RegionSize) {
        if ((BYTE *)m.BaseAddress + m.RegionSize < a) break;
        if (m.Type != MEM_IMAGE || m.AllocationBase == last) continue;
        last = m.AllocationBase;
        char path[MAX_PATH];
        if (!GetMappedFileNameA(GetCurrentProcess(), m.AllocationBase, path, sizeof path) || strstr(path, "\\Windows\\") || strstr(path, "\\WINDOWS\\")) continue;
        const char *b = strrchr(path, '\\');
        p = put(p, end, "%s %s", n++ ? "," : "", b ? b + 1 : path);
    }
    return put(p, end, "%s\n", n ? "" : " none");
}

// ---- the minidump: written by a thread of its own (the crashed one may have no stack left), with dbghelp loaded when
// that thread starts and from the Windows folder, never one planted next to the game
static HANDLE g_dump_go, g_dump_done, g_dump_thread;
static volatile LONG g_dump_stale;   // the record stopped waiting: a dump finished later is deleted
static EXCEPTION_RECORD g_dump_rec;  // copies: after the 5 s the crashed thread goes on and its own are reused
static CONTEXT g_dump_ctx;
static DWORD g_dump_tid;
static char g_dump_line[160];

static DWORD WINAPI dump_thread(LPVOID arg) {
    (void)arg;
    BOOL(WINAPI *write)(HANDLE, DWORD, HANDLE, int, void *, void *, void *) = NULL;
    wchar_t p[MAX_PATH], all[MAX_PATH];
    UINT n = GetSystemDirectoryW(p, MAX_PATH - 16);
    HMODULE d = n && n < MAX_PATH - 16 ? LoadLibraryW(wcscat(p, L"\\dbghelp.dll")) : NULL;
    if (d) write = (void *)GetProcAddress(d, "MiniDumpWriteDump");
    WaitForSingleObject(g_dump_go, INFINITE);
    // Older dumps: the newest 2 stay, so with this one there are 3. Only now, not at every start: a player who starts
    // the game again before reporting keeps the dump. The names sort by time.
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
    char name[40], *end = g_dump_line + sizeof g_dump_line - 1;
    SYSTEMTIME t;
    GetLocalTime(&t);
    *put(name, name + sizeof name - 1, "crash_%04d%02d%02d_%02d%02d%02d.dmp", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond) = 0;
    if (!write) {
        *put(g_dump_line, end, "  crash dump: not written (dbghelp.dll not available)\n") = 0;
        SetEvent(g_dump_done);
        return 0;
    }
    _snwprintf(p, MAX_PATH, L"%ls\\%hs", g_dir, name);
    HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    EXCEPTION_POINTERS ep = {&g_dump_rec, &g_dump_ctx};
    struct { DWORD tid; EXCEPTION_POINTERS *ep; BOOL client; } ei = {g_dump_tid, &ep, FALSE};
    // threads, their stacks and the memory those point at, unloaded modules: a few MB, not the whole heap
    BOOL ok = f != INVALID_HANDLE_VALUE &&
              write(GetCurrentProcess(), GetCurrentProcessId(), f, 0x40 /* IndirectlyReferencedMemory */ | 0x1000 /* ThreadInfo */ | 0x20 /* UnloadedModules */, &ei, NULL, NULL);
    DWORD kb = ok ? GetFileSize(f, NULL) >> 10 : 0;
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (!ok || g_dump_stale) DeleteFileW(p);
    *put(g_dump_line, end, ok ? "  crash dump: %s (%lu KB) in the game folder - please attach it to a crash report\n" : "  crash dump: could not be written (%s)\n", name, kb) = 0;
    SetEvent(g_dump_done);
    return 0;
}

// ---- the freeze watchdog: 20 s without a frame (after the first one) and without the game changing its state: the
// main thread's place and stack, once per stall. Not when the main thread is in the game's crash handler, waiting for
// Windows Error Reporting (in players' logs the old watchdog wrote a FREEZE? right behind the crash record).
static DWORD WINAPI watchdog(LPVOID arg) {
    (void)arg;
    static char text[4096];
    static DWORD copy[2048];
    DWORD loading = 0, stalled = 0;   // GetTickCount when the game was last seen changing state; the last frame's time of the stall looked at
    int said = 0;
    for (;;) {
        Sleep(1000);
        DWORD frame = g_frame_tick, now = GetTickCount();   // in this order: a frame finished in between must not lie in the future
        if (stalled && frame != stalled) {
            if (said) out(text, put(text, text + sizeof text, "[watchdog] main thread finished a frame again after %lu s\n", (frame - stalled) / 1000));
            stalled = 0;
        }
        if (*g_loading) loading = now;
        if (!frame || stalled || now - frame < 20000 || now - loading < 20000) continue;
        stalled = frame;
        char *p = text, *end = text + sizeof text - 64;
        SYSTEMTIME t;
        GetLocalTime(&t);
        p = put(p, end, "[%02d:%02d:%02d.%03d] FREEZE? the main thread has finished no frame for 20 s (a long loading screen can do this too; if the game "
                        "froze, this is where)\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        // while it is stopped only its stack is copied: it may hold a lock that anything else here would wait for
        DWORD n = 0, eip = 0, last, reporting = 0;
        CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
        if (g_main_thread && SuspendThread(g_main_thread) != (DWORD)-1) {
            if (GetThreadContext(g_main_thread, &c)) {
                for (const DWORD *sp = (const DWORD *)(uintptr_t)c.Esp, *top = stack_end(sp); sp < top; sp++) {
                    if (n < 2048) copy[n++] = *sp;
                    reporting |= *sp == g_reporting;
                }
                eip = c.Eip;
            }
            ResumeThread(g_main_thread);
        }
        if (!(said = !reporting)) continue;   // in the game's crash handler: a crash, with its record, not a freeze
        if (eip) p = put(returns(put(where(put(p, end, "  at "), end, eip), end, "\n  stack:"), end, copy, copy + n, 24, &last), end, "\n");
        out(text, p);
    }
}

// ---- a crash record. First chance (the vectored handler) and, for the exception nothing handled, last chance (the
// unhandled filter): handled ones count too, so the last chance has a record of its own past MAX_RECORDS; the same
// exception is not written twice.
static const EXCEPTION_RECORD *g_last_rec;
static LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter;

static LONG record(EXCEPTION_POINTERS *e, int last_chance) {
    static char text[8192], more[2048];   // static: a stack overflow's record needs no stack
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    const CONTEXT *c = e->ContextRecord;
    DWORD code = r->ExceptionCode, tid = GetCurrentThreadId();
    const char *what = code_name(code);
    if (!what || g_records >= MAX_RECORDS + last_chance || (last_chance && r == g_last_rec) || InterlockedExchange(&g_busy, 1)) {
        // a first chance not written: the same fault at its last chance is then no repeat of an older record (one call
        // site reuses the same EXCEPTION_RECORD address, and the fatal one went unrecorded)
        if (!last_chance && what) g_last_rec = NULL;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    g_last_rec = r;
    LONG nrec = InterlockedIncrement(&g_records);
    char *p = text, *end = text + sizeof text - 64;
    SYSTEMTIME t;
    GetLocalTime(&t);
    DWORD at = (DWORD)(uintptr_t)r->ExceptionAddress, at_base = 0, up = (DWORD)((GetTickCount64() - g_start) / 1000), frame = g_frame_tick;
    const char *at_name = image_of(at, &at_base);
    int ours = at_base == (DWORD)(uintptr_t)&__ImageBase, game = at_base && at_base == (DWORD)(uintptr_t)g_game;
    p = put(p, end, "[%02d:%02d:%02d.%03d] EXCEPTION %d: 0x%08lX %s at ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, (int)nrec, code, what);
    p = put(where(p, end, at), end, ", %s thread %lu (first chance: the game may still handle it)\n", tid == g_main_tid ? "main" : "worker", tid);
    p = put(p, end, "  -> %s%s. If the game closed or froze right now, this is why; if it kept running, it recovered.\n",
            ours ? "inside this mod (please report it)" : game ? "in the game's own code, not in this mod" : "not in this mod, in ",
            ours || game ? "" : at_name ? at_name : "code outside any DLL");
    p = put(p, end, "  game running %lu min %lu s", up / 60, up % 60);   // a crash at start, in a load, or after hours
    if (frame) p = put(p, end, ", %ld frames, last frame about %lu s ago", g_frames, (GetTickCount() - frame) / 1000);
    p = put(p, end, "\n");
    if (&g_uikeep_tid && g_uikeep_tid && g_uikeep_tid == tid)
        p = put(p, end, "  -> it happened while the menu texture fix was keeping or deleting a menu picture. To switch that fix off, create an empty "
                        "uikeep_off.txt in the game folder, and please report it.\n");
    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) && r->NumberParameters >= 2) {
        ULONG_PTR k = r->ExceptionInformation[0];
        size_t all, big;   // a read of 0 after a failed map or allocation is the game out of address space
        address_space(&all, &big);
        p = put(p, end, "  %s address %08lX\n  address space: %u MB free, largest free block %u MB%s\n", k == 0 ? "read of" : k == 1 ? "write to" : "execute at",
                (DWORD)r->ExceptionInformation[1], (unsigned)(all >> 20), (unsigned)(big >> 20),
                big < (64u << 20) ? " - VERY LOW: likely out of memory space (32-bit game, 4 GB at most)" : "");
    }
    p = put(p, end, "  eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX ebp=%08lX esp=%08lX\n  stack:", c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi,
            c->Edi, c->Ebp, c->Esp);
    // The likely return addresses (for a stack overflow: the innermost frames, the loop that ran away). The thread's
    // own stack up to its base; with ESP elsewhere (a game worker on a stack of its own) that region's readable end.
    const NT_TIB *tib = (const NT_TIB *)NtCurrentTeb();
    const DWORD *sp = (const DWORD *)(uintptr_t)c->Esp, *top = sp < (const DWORD *)tib->StackBase && sp >= (const DWORD *)tib->StackLimit ? tib->StackBase : stack_end(sp);
    DWORD last = 0;
    p = put(returns(p, end, sp, top < sp + 4096 ? top : sp + 4096, code == EXCEPTION_STACK_OVERFLOW ? 40 : 24, &last), end, "\n");
    if (code == EXCEPTION_STACK_OVERFLOW && last) {
        // the rest of the overflowed stack: which modules fill it, and the frames just outside the outermost
        // occurrence of the innermost address (the loop's own return address): who started the loop
        static DWORD bases[24], counts[24];
        static const char *names[24];
        const DWORD *first = NULL;
        int mods = 0, i;
        for (const DWORD *s = sp; s < top; s++) {
            DWORD base;
            const char *name = image_of(*s, &base);
            if (!name) continue;
            if (*s == last) first = s;
            for (i = 0; i < mods && bases[i] != base;) i++;
            if (i == mods && mods < 24) bases[i] = base, names[i] = name, counts[i] = 0, mods++;
            if (i < mods) counts[i]++;
        }
        p = put(p, end, "  stack used %lu KB; module-pointing values:", (DWORD)((top - sp) * 4 / 1024));
        for (i = 0; i < mods && end - p > 80; i++) p = put(p, end, " %s %lu", names[i], counts[i]);
        p = put(p, end, "\n  outside the loop (from %lu KB below the stack top, outward):", first ? (DWORD)((top - first) * 4 / 1024) : 0);
        int found = 0;
        for (const DWORD *s = first ? first + 1 : top; s < top && found < 48 && end - p > 80; s++) {
            DWORD base;
            if (*s != last && image_of(*s, &base)) p = where(put(p, end, " "), end, *s), found++;
        }
        p = put(p, end, "\n");
    }
    out(text, p);   // on disk before anything below can fail or wait
    InterlockedExchange(&g_busy, 0);
    // the first record of a session: the modules from outside Windows and a minidump (once; a few MB, 0.1 to 1 s)
    if (!InterlockedExchange(&g_dumped, 1)) {
        char *q = put(more, more + sizeof more - 64, "  (record %d)\n", (int)nrec), *qe = more + sizeof more - 64;   // a second write: other lines may come between
        // the modules' file names and dbghelp take the process heap's lock: neither with the heap broken or a fault
        // inside ntdll; dbghelp waits for the loader's lock, which this thread may hold (its owner: PEB+0xA0 -> a
        // critical section, OwningThread = a thread id)
        int heap_risk = code == 0xC0000374 || (at_base && at_base == g_ntdll);
        const RTL_CRITICAL_SECTION *loader = *(RTL_CRITICAL_SECTION **)((const BYTE *)__readfsdword(0x30) + 0xA0);
        if (!heap_risk) q = outside_modules(q, qe);
        if (!g_dump_thread)
            ;   // no dump thread could be started: the modules only
        else if (heap_risk)
            q = put(q, qe, "  crash dump: skipped (the crash is in Windows' memory manager)\n");
        else if (loader && (DWORD)(uintptr_t)loader->OwningThread == tid)
            q = put(q, qe, "  crash dump: skipped (it happened while Windows was loading a DLL)\n");
        else {
            g_dump_rec = *r, g_dump_rec.ExceptionRecord = NULL, g_dump_ctx = *c, g_dump_tid = tid;
            SetEvent(g_dump_go);
            HANDLE w[2] = {g_dump_done, g_dump_thread};   // the thread itself: ended by the process's exit
            if (WaitForMultipleObjects(2, w, FALSE, 5000) == WAIT_OBJECT_0) q = put(q, qe, "%s", g_dump_line);
            else InterlockedExchange(&g_dump_stale, 1), q = put(q, qe, "  crash dump: not written (it did not finish in 5 s)\n");
        }
        out(more, q);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG CALLBACK on_exception(EXCEPTION_POINTERS *e) { return record(e, 0); }
static LONG WINAPI on_unhandled(EXCEPTION_POINTERS *e) {
    record(e, 1);
    return g_prev_filter ? g_prev_filter(e) : EXCEPTION_CONTINUE_SEARCH;
}

// ---- the start-up lines
// A whole file into buf (cap - 1 bytes at most, a 0 behind them); its length, or -1 when it cannot be opened
static int slurp(const wchar_t *path, char *buf, int cap) {
    DWORD n = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    if (!ReadFile(f, buf, (DWORD)cap - 1, &n, NULL)) n = 0;
    CloseHandle(f);
    buf[n] = 0;
    return (int)n;
}
// %APPDATA%\The Creative Assembly\Attila\scripts\<name>: the game's own settings folder
static const wchar_t *script_file(const wchar_t *name, wchar_t *path) {
    wchar_t appdata[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    return n && n < MAX_PATH - 64 && _snwprintf(path, MAX_PATH, L"%ls\\The Creative Assembly\\Attila\\scripts\\%ls", appdata, name) > 0 ? path : L"";
}

// The launcher's mod list as plain bytes, in load order (mod "x.pack"; and add_working_directory "..."; lines): the file
// the launcher names on the command line (Attila.exe used_mods.txt; - in the game folder unless a full path, quoted when
// it has spaces; ASCII, or UTF-16 with a byte-order mark), else user.script.txt. Returns its length, 0 when there is
// none; text is always terminated. The Flag Wave's pack switch reads the same list, so the two agree on what is loaded.
int diag_mods_text(const wchar_t *dir, char *text, int cap) {
    const wchar_t *cl = GetCommandLineW(), *arg = NULL, *b;
    wchar_t name[200], path[MAX_PATH];
    int len = -1;
    for (const wchar_t *q = cl; (q = wcsstr(q, L".txt;")) != NULL; q++) arg = q;
    if (arg) {
        for (b = arg; b > cl && b[-1] != L'"' && (b[-1] != L' ' || arg[5] == L'"');) b--;
        int n = (int)(arg + 4 - b);
        if (n > 0 && n < 200) {
            memcpy(name, b, (size_t)n * sizeof *name);
            name[n] = 0;
            if (n > 2 && name[1] == L':') len = slurp(name, text, cap - 1);
            else if (_snwprintf(path, MAX_PATH, L"%ls\\%ls", dir, name) > 0) len = slurp(path, text, cap - 1);
        }
    }
    if (len < 0) len = slurp(script_file(L"user.script.txt", path), text, cap - 1);
    if (len < 0) len = 0;
    text[len] = text[len + 1] = 0;
    if (len >= 2 && (BYTE)text[0] == 0xFF && (BYTE)text[1] == 0xFE) {   // UTF-16: to the bytes an ASCII list has
        char *utf8 = HeapAlloc(GetProcessHeap(), 0, (size_t)cap);
        int n = utf8 ? WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)(text + 2), (len - 2) / 2, utf8, cap - 1, NULL, NULL) : 0;
        if (n > 0) memcpy(text, utf8, (size_t)n);
        if (utf8) HeapFree(GetProcessHeap(), 0, utf8);
        text[len = n > 0 ? n : 0] = 0;
    }
    return len;
}

// One preference ("name value;" at the start of a line) from the game's preferences.script.txt, or "?"
static const char *pref(const char *text, const char *name, char *value, unsigned cap) {
    size_t len = strlen(name), n = 0;
    for (const char *s = text; (s = strstr(s, name)) != NULL; s++) {
        if ((s != text && s[-1] != '\n') || s[len] != ' ') continue;
        for (s += len + 1; s[n] && s[n] != ';' && s[n] != '\r' && s[n] != '\n' && n < cap - 1; n++) value[n] = s[n];
        value[n] = 0;
        return value;
    }
    return "?";
}
static const char *utf8(const wchar_t *w, char *buf, int cap) {   // the log's bytes for a name that may not be ASCII
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, cap, NULL, NULL)) buf[0] = 0;
    return buf;
}

// 1: crash logging is on; 0: off (the start-up lines are written either way). On the thread that loads the game.
int diag_install(void) {
    char a[3 * MAX_PATH], b[256], line[2048];
    wchar_t path[MAX_PATH];
    g_main_tid = GetCurrentThreadId();
    g_start = GetTickCount64();
    g_exe = (DWORD)(uintptr_t)GetModuleHandleW(NULL);
    g_ntdll = (DWORD)(uintptr_t)GetModuleHandleW(L"ntdll.dll");
    GetModuleFileNameW(NULL, path, MAX_PATH);
    say("Attila Engine Performance Fix v" MOD_VERSION_STR " loaded into %s", utf8(path, a, sizeof a));
    if (!g_game) return 0;
    const IMAGE_NT_HEADERS32 *nt = (const void *)(g_game + ((const IMAGE_DOS_HEADER *)g_game)->e_lfanew);
    const IMAGE_NT_HEADERS32 *exe = (const void *)((const BYTE *)(uintptr_t)g_exe + ((const IMAGE_DOS_HEADER *)(uintptr_t)g_exe)->e_lfanew);
    DWORD stamp = nt->FileHeader.TimeDateStamp;
    say("game: empire.retail.dll build %08lX, image %lu bytes, loaded at %08lX; Attila.exe large-address-aware: %s", stamp, nt->OptionalHeader.SizeOfImage,
        (DWORD)(uintptr_t)g_game, exe->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE ? "yes" : "NO");
    if (stamp == 0x69CE1786u) say("Game version: normal Steam version (1.6.0) - supported");
    else if (stamp == 0x6A4F4723u) say("Game version: GOG version (6A4F4723) - supported");
    else if (stamp == 0x698089B0u) say("Game version: older GOG version - partly supported (some fixes do not fit it and stay off, see STATUS)");
    else
        say("Game version: unknown (build %08lX) - NOT supported yet: each fix checks the game's code and switches itself off where it does not fit (see "
            "STATUS); the game then runs as without it.", stamp);

    OSVERSIONINFOW os = {.dwOSVersionInfoSize = sizeof os};
    LONG(WINAPI *version)(OSVERSIONINFOW *) = (void *)GetProcAddress((HMODULE)(uintptr_t)g_ntdll, "RtlGetVersion");   // what Windows it is, not what it tells old programs
    if (version) version(&os);
    unsigned id[13] = {0};
    for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &id[4 * i], &id[4 * i + 1], &id[4 * i + 2], &id[4 * i + 3]);
    char *cpu = (char *)id;
    for (size_t i = strlen(cpu); i && cpu[i - 1] == ' ';) cpu[--i] = 0;
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    GlobalMemoryStatusEx(&ms);
    say("system: Windows %lu.%lu build %lu; %s, %lu logical CPUs; RAM %lu MB; address space %lu MB", os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber,
        cpu + strspn(cpu, " "), si.dwNumberOfProcessors, (DWORD)(ms.ullTotalPhys >> 20), (DWORD)(ms.ullTotalVirtual >> 20));

    // the GPUs from the registry's display-adapter class: no graphics DLL is loaded this early
    HKEY cls, k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}", 0, KEY_READ, &cls) == ERROR_SUCCESS) {
        wchar_t sub[16];
        for (DWORD i = 0, n = 16; RegEnumKeyExW(cls, i, sub, &n, NULL, NULL, NULL, NULL) == ERROR_SUCCESS; i++, n = 16) {
            if (RegOpenKeyExW(cls, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
            wchar_t name[128] = L"", driver[64] = L"";
            ULONGLONG vram = 0;
            DWORD vram32 = 0;   // older drivers: a 32-bit size
            RegQueryValueExW(k, L"DriverDesc", NULL, NULL, (BYTE *)name, (n = sizeof name - sizeof *name, &n));
            RegQueryValueExW(k, L"DriverVersion", NULL, NULL, (BYTE *)driver, (n = sizeof driver - sizeof *driver, &n));
            if (RegQueryValueExW(k, L"HardwareInformation.qwMemorySize", NULL, NULL, (BYTE *)&vram, (n = sizeof vram, &n)) != ERROR_SUCCESS) {
                RegQueryValueExW(k, L"HardwareInformation.MemorySize", NULL, NULL, (BYTE *)&vram32, (n = sizeof vram32, &n));
                vram = vram32;
            }
            RegCloseKey(k);
            if (name[0] && vram)   // no memory of its own: a virtual adapter (Remote Display, Parsec, Basic Display)
                say("GPU: %s, driver %s, %lu MB", utf8(name, a, sizeof a), driver[0] ? utf8(driver, b, sizeof b) : "?", (DWORD)(vram >> 20));
        }
        RegCloseKey(cls);
    }
    DEVMODEW dm = {.dmSize = sizeof dm};
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm))
        say("display: %lux%lu at %lu Hz (main screen, desktop)", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
    SYSTEM_POWER_STATUS ps;
    int battery = GetSystemPowerStatus(&ps) && ps.BatteryFlag != 128 && ps.BatteryFlag != 255;   // 128: none
    say("memory: RAM %lu of %lu MB free, commit (RAM + page file) %lu of %lu MB free%s", (DWORD)(ms.ullAvailPhys >> 20), (DWORD)(ms.ullTotalPhys >> 20),
        (DWORD)(ms.ullAvailPageFile >> 20), (DWORD)(ms.ullTotalPageFile >> 20),
        !battery ? "" : ps.ACLineStatus == 0 ? "; laptop ON BATTERY (slower)" : "; laptop plugged in");

    enum { TEXT = 65536 };
    char *text = HeapAlloc(GetProcessHeap(), 0, TEXT);
    if (text) {
        char th[16], vm[16], xr[16], yr[16], fs[16];
        if (slurp(script_file(L"preferences.script.txt", path), text, TEXT) > 0)
            say("preferences: number_of_threads %s, gfx_video_memory %s, %sx%s, fullscreen %s", pref(text, "number_of_threads", th, 16),
                pref(text, "gfx_video_memory", vm, 16), pref(text, "x_res", xr, 16), pref(text, "y_res", yr, 16), pref(text, "gfx_fullscreen", fs, 16));
        else say("preferences: preferences.script.txt not found or empty");
        // the mods the launcher turned on, in load order: all counted, names until the line is full
        int used = 0, mods = 0;
        line[0] = 0;
        diag_mods_text(g_dir, text, TEXT);
        for (const char *q = text, *e; (q = strstr(q, "mod \"")) != NULL; q++) {
            if ((q != text && q[-1] != '\n') || !(e = strchr(q + 5, '"')) || e - (q + 5) > 120) continue;   // a whole line, not a word inside a path
            if (used < (int)sizeof line - 160) used += _snprintf(line + used, sizeof line - used, "%s%.*s", mods ? ", " : "", (int)(e - (q + 5)), q + 5);
            else if (line[used - 1] != '.') used += _snprintf(line + used, sizeof line - used, ", ...");
            mods++;
        }
        say("mods on: %d%s%s", mods, mods ? " - " : "", line);
        HeapFree(GetProcessHeap(), 0, text);
    }
    ULARGE_INTEGER left, all;   // a full disk breaks saves and the shader cache
    if (GetDiskFreeSpaceExW(g_dir, &left, &all, NULL)) say("game drive: %lu of %lu GB free", (DWORD)(left.QuadPart >> 30), (DWORD)(all.QuadPart >> 30));

    // other DLLs that hook the game when they lie next to it (ReShade, overlays, other mods' proxies)
    static const wchar_t *const hooks[] = {L"d3d11.dll", L"dxgi.dll", L"d3d9.dll", L"version.dll", L"winmm.dll", L"dsound.dll", L"xinput1_3.dll",
                                           L"opengl32.dll", L"wininet.dll", L"ReShade.ini", L"dxvk.conf"};
    int used = 0;
    for (unsigned i = 0; i < sizeof hooks / sizeof *hooks; i++)
        if (in_game_dir(hooks[i])) used += _snprintf(line + used, sizeof line - used, " %ls", hooks[i]);
    say("other hook DLLs in the game folder:%s", used ? line : " none");
    // Mat's Attila Stability Fix (xinput1_3.dll, Workshop 3832772653) changes how address space is handed out (it holds
    // 192 MB back, parks big holes, empties the NVIDIA shader cache at each start), so a report says that it is there.
    // The game DLL imports xinput1_3.dll, so it is mapped by now; its version export returns a constant (140 = 1.4)
    // and can be called before its own start-up has run.
    HMODULE xinput = GetModuleHandleW(L"xinput1_3.dll");
    int(__cdecl *stability)(void) = xinput ? (void *)GetProcAddress(xinput, "AttilaStabilityFixVersion") : NULL;
    if (stability) {
        int v = stability();
        _snwprintf(path, MAX_PATH, L"%ls\\attila_stability.ini", g_dir);
        say("Attila Stability Fix %d.%d (Mat's xinput1_3.dll, version code %d) is loaded: address_reserve_mb=%u, large_top_down=%u, park_big_holes=%u, "
            "clear_shader_cache=%u (attila_stability.log has its own lines)", v / 100, v % 100 / 10, v, GetPrivateProfileIntW(L"stability", L"address_reserve_mb", 192, path),
            GetPrivateProfileIntW(L"stability", L"large_top_down", 1, path), GetPrivateProfileIntW(L"stability", L"park_big_holes", 1, path),
            GetPrivateProfileIntW(L"stability", L"clear_shader_cache", 1, path));
    }

    if (!g_crash_logging) return say("crash logging off (crash_logging=0 in heapfix.ini)"), 0;
    AddVectoredExceptionHandler(0, on_exception);                 // last in the chain: it only writes
    g_prev_filter = SetUnhandledExceptionFilter(on_unhandled);    // the crash itself, past the record limit too
    // the threads start once Windows has finished loading this DLL; small stacks: address space is what the game lacks
    g_dump_go = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_dump_done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (g_dump_go && g_dump_done) g_dump_thread = CreateThread(NULL, 256 << 10, dump_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    // the watchdog only where the game's state-change mark and crash handler are the known code: without them every
    // long load and every crash was a FREEZE?
    const uint8_t *mark = site(&S_state_mark), *report = site(&S_crash_report);
    HANDLE dog = NULL;
    if (mark && report) {
        g_loading = *(const volatile LONG *const *)(mark + 0xB);
        g_reporting = (DWORD)(uintptr_t)report + 0xCC;
        g_main_thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_main_tid);
        if ((dog = CreateThread(NULL, 64 << 10, watchdog, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL))) CloseHandle(dog);
    }
    say("crash logging on: exceptions are recorded here as EXCEPTION lines, the first one with a crash_*.dmp file (the newest 3 kept)%s",
        dog ? "; a main thread stuck for 20 s is logged as FREEZE?" : "");
    return 1;
}
