// Float rounding. The game turns a float into a whole number in 2,972 places with one inline-assembly routine
// (CA::round_to_int / CA::round_to_float, CAMaths.inl:52-77) that switches the x87 rounding mode for one instruction and
// back. Rewritten, a block takes 0.4 to 0.8 ns less (this PC, notes/x87.md); src/x87.h lists the 2,853 that can be
// rewritten in place (tools/x87_gen.py reads them from the game file and its debug information):
//     movw $MODE,M ; flds A ; fstcw C ; movw C,%ax ; orw M,%ax ; movw %ax,T ; fldcw T ;
//     fistpl R  (or: frndint ; fstps R) ; fldcw C                                     all [rsp+disp]
// MODE 0x400 rounds down and 0x800 up while the thread's own x87 rounding mode is the default; 0xC00 truncates always.
// The slots are the routine's own variables (f, fp_rnd_state, saved_cw, new_cw, i); every instruction of a block is
// the routine's one asm line; after each listed block rax and the status flags are written before they are read.
//  - truncate (round_to_int): the game's instructions with fisttp (SSE3: truncates in any mode) and without the two
//    fldcw. Slots, ax, flags and the x87 state as the game leaves them, in any FPU state.
//  - down / up, and round_to_float: roundss (SSE4.1) with the mode in its immediate; xmm0's low part waits in R (in eax
//    for round_to_float, which rounds in place); rax, C and T are left otherwise. Right while the thread's x87
//    rounding mode is the default, SSE's denormals-are-zero is off and every exception is masked: checked here at
//    install, and every 10 s by a watcher on every thread started in attila64.exe (its pthread shim) or SDL2.dll. A
//    thread that keeps another state has these blocks put back to the game's own bytes, with every other thread stopped.
// Nothing in the game's code leaves another rounding mode, DAZ or an unmasked exception (build/x87/state.py: the only
// other fldcw are three more blocks of this routine; the only ldmxcsr is Wwise's flush-to-zero switch, which a roundss
// that names its mode does not see). Windows starts a thread with x87 0x27F, MXCSR 0x1F80.
#include "base.h"
#include "x87.h"
#include <cpuid.h>
#include <xmmintrin.h>

// A block: its flds, A, the other slots from A, kind = mode (1 down, 2 up, 3 truncate: MODE >> 10) + 4 for round_to_float.
struct block { uint32_t at; int32_t a; int16_t c, m, t, r; uint8_t kind, len, fast; };
static struct block *g_b;
static int g_n;
static volatile LONG g_dep;   // rewritten blocks that are right only in the default FPU / SSE state (0: nothing to guard)
static volatile LONG g_bad;   // the watcher saw a game thread that keeps another state

// An instruction on [rsp+d]: its opcode bytes, ModRM with this reg field, SIB, disp in the shortest form (as every block has it).
static uint8_t *ins(uint8_t *o, const char *op, int reg, int32_t d) {
    while (*op) *o++ = (uint8_t)*op++;
    *o++ = (uint8_t)((!d ? 0x04 : d == (int8_t)d ? 0x44 : 0x84) | reg << 3), *o++ = 0x24;
    if (d && d == (int8_t)d) *o++ = (uint8_t)d;
    else if (d) memcpy(o, &d, 4), o += 4;
    return o;
}
static uint8_t *raw(uint8_t *o, const char *b, unsigned n) { return memcpy(o, b, n), o + n; }

// The game's block from flds on, from its values; with `store`, its mode store first.
static unsigned game_block(const struct block *b, uint8_t *o0, int store) {
    int32_t a = b->a, c = a + b->c, m = a + b->m, t = a + b->t, r = a + b->r;
    uint8_t *o = o0;
    if (store) o = ins(o, "\x66\xC7", 0, m), *o++ = 0, *o++ = (uint8_t)((b->kind & 3) << 2);   // movw $MODE,M
    o = ins(o, "\xD9", 0, a);                                                    // flds A
    o = ins(o, "\x9B\xD9", 7, c);                                                // fstcw C
    o = ins(o, "\x66\x8B", 0, c);                                                // movw C,%ax
    o = ins(o, "\x66\x0B", 0, m);                                                // orw M,%ax
    o = ins(o, "\x66\x89", 0, t);                                                // movw %ax,T
    o = ins(o, "\xD9", 5, t);                                                    // fldcw T
    o = b->kind & 4 ? ins(o, "\xD9\xFC\xD9", 3, r) : ins(o, "\xDB", 3, r);       // frndint; fstps R  |  fistpl R
    o = ins(o, "\xD9", 5, c);                                                    // fldcw C
    return (unsigned)(o - o0);
}

// The displacement of the [rsp+d] operand whose ModRM is at p, and where the instruction ends; NULL if it is not one.
static const uint8_t *disp(const uint8_t *p, int32_t *d) {
    if ((p[0] & 0xC7) != 0x04 && (p[0] & 0xC7) != 0x44 && (p[0] & 0xC7) != 0x84) return NULL;
    if (p[1] != 0x24) return NULL;
    if (p[0] >> 6 == 1) return *d = (int8_t)p[2], p + 3;
    if (p[0] >> 6 == 2) return memcpy(d, p + 2, 4), p + 6;
    return *d = 0, p + 2;
}
// 1 when the bytes at p (a mode store, from x87.h) are a block, byte for byte; b gets its values.
static int read_block(const uint8_t *p, struct block *b) {
    int32_t m, a, c, t, r, x;
    const uint8_t *q = disp(p + 2, &m), *f = q + 2;   // f: the flds after the mode's two bytes
    unsigned mode = q ? q[0] | q[1] << 8 : 0;
    if (!q || (mode != 0x400 && mode != 0x800 && mode != 0xC00) || !(q = disp(f + 1, &a)) || !(q = disp(q + 2, &c)) ||
        !(q = disp(q + 2, &x)) || !(q = disp(q + 2, &x)) || !(q = disp(q + 2, &t)) || !(q = disp(q + 1, &x)))
        return 0;
    int frnd = q[0] == 0xD9 && q[1] == 0xFC;
    if (!(q = disp(q + (frnd ? 3 : 1), &r)) || !disp(q + 1, &x)) return 0;
    *b = (struct block){(uint32_t)(f - g_game), a, (int16_t)(c - a), (int16_t)(m - a), (int16_t)(t - a), (int16_t)(r - a),
                        (uint8_t)(mode >> 10 | frnd << 2), 0, 0};
    uint8_t want[80];
    unsigned n = game_block(b, want, 1);
    b->len = (uint8_t)(n - (f - p));
    return b->c == c - a && b->m == m - a && b->t == t - a && b->r == r - a && memcmp(p, want, n) == 0;
}

// What a block becomes (n bytes; the rest of its bytes are long nops). Checked against the game's block for every float
// there is, kind by kind, and each block on edge values with every register and the frame (tests/x87_test.c).
static unsigned fast_block(const struct block *b, uint8_t *o0) {
    int32_t a = b->a, r = a + b->r;
    char imm = (char)(8 + (b->kind & 3));   // roundss: 9 down, 10 up, 11 truncate; no precision exception
    uint8_t *o = o0;
    if (b->kind == 3) {   // the game's block to its movw %ax,T, then fisttpl R
        o = ins(o, "\xD9", 0, a), o = ins(o, "\x9B\xD9", 7, a + b->c), o = ins(o, "\x66\x8B", 0, a + b->c), o = ins(o, "\x66\x0B", 0, a + b->m);
        o = ins(o, "\x66\x89", 0, a + b->t), o = ins(o, "\xDB", 1, r);
    } else if (b->kind < 4) {   // xmm0's low part waits in R
        o = ins(o, "\xF3\x0F\x11", 0, r);                        // movss %xmm0,R
        o = ins(o, "\x66\x0F\x3A\x0A", 0, a), *o++ = (uint8_t)imm;   // roundss $imm,A,%xmm0
        o = raw(o, "\xF3\x0F\x2C\xC0", 4);                        // cvttss2si %xmm0,%eax
        o = ins(o, "\x66\x0F\x3A\x22", 0, r), *o++ = 0;          // pinsrd $0,R,%xmm0
        o = ins(o, "\x89", 0, r);                                // movl %eax,R
    } else {   // round_to_float, in place: xmm0's low part waits in eax
        o = raw(o, "\x66\x0F\x7E\xC0", 4);                        // movd %xmm0,%eax
        o = ins(o, "\x66\x0F\x3A\x0A", 0, a), *o++ = (uint8_t)imm;   // roundss $imm,A,%xmm0
        o = ins(o, "\xF3\x0F\x11", 0, r);                        // movss %xmm0,R
        o = raw(o, "\x66\x0F\x3A\x22\xC0\x00", 6);                // pinsrd $0,%eax,%xmm0
    }
    return (unsigned)(o - o0);
}
static void nops(uint8_t *o, unsigned n) {   // the recommended long nops, 9 bytes at most each
    static const char *const nop[10] = {"", "\x90", "\x66\x90", "\x0F\x1F\x00", "\x0F\x1F\x40\x00", "\x0F\x1F\x44\x00\x00", "\x66\x0F\x1F\x44\x00\x00",
                                        "\x0F\x1F\x80\x00\x00\x00\x00", "\x0F\x1F\x84\x00\x00\x00\x00\x00", "\x66\x0F\x1F\x84\x00\x00\x00\x00\x00"};
    for (unsigned k; n; n -= k, o += k) k = n > 9 ? 9 : n, memcpy(o, nop[k], k);
}

// One protection change for all writes (the loader maps the game as one region, line 283 of loader.c).
static DWORD text_open(void) {
    DWORD old = 0;
    uint8_t *lo = g_game + g_b[0].at, *hi = g_game + g_b[g_n - 1].at + g_b[g_n - 1].len;
    return VirtualProtect(lo, (SIZE_T)(hi - lo), PAGE_EXECUTE_READWRITE, &old) ? old : 0;
}
static void text_close(DWORD old) {
    uint8_t *lo = g_game + g_b[0].at, *hi = g_game + g_b[g_n - 1].at + g_b[g_n - 1].len;
    VirtualProtect(lo, (SIZE_T)(hi - lo), old, &old);
    FlushInstructionCache(GetCurrentProcess(), lo, (SIZE_T)(hi - lo));
}

// ---- the guard. x87: rounding mode 00 and every exception masked; SSE: every exception masked and DAZ off.
static int state_ok(unsigned cw, unsigned mxcsr) { return (cw & 0x0C3F) == 0x003F && (mxcsr & 0x1FC0) == 0x1F80; }
static int depends(const struct block *b) { return b->kind != 3; }

// Two ntdll calls, there since Windows Vista: this process's threads one by one, and where a thread was started.
static LONG(NTAPI *g_next)(HANDLE process, HANDLE after, ACCESS_MASK access, ULONG attributes, ULONG flags, HANDLE *next);   // NtGetNextThread
static LONG(NTAPI *g_info)(HANDLE thread, int what, PVOID out, ULONG size, PULONG used);                                  // NtQueryInformationThread
enum { ACCESS = THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, MAX_THREADS = 1024 };

static int busy(uintptr_t rip) {   // a stopped thread stands in a block that is about to change back
    for (int i = 0; i < g_n; i++)
        if (g_b[i].fast && depends(&g_b[i]) && rip - ((uintptr_t)g_game + g_b[i].at) < g_b[i].len) return 1;
    return 0;
}
// With every other thread of the process stopped and none inside such a block: the game's bytes back. 0: not now
// (a thread was inside one, or could not be stopped). Nothing here takes a lock another thread could hold.
static int put_back(void) {
    HANDLE h[MAX_THREADS];
    uint8_t stopped[MAX_THREADS];
    int n = 0, inside = 0;
    while (n < MAX_THREADS && g_next(GetCurrentProcess(), n ? h[n - 1] : NULL, ACCESS, 0, 0, &h[n]) == 0) {
        CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
        stopped[n] = GetThreadId(h[n]) != GetCurrentThreadId() && SuspendThread(h[n]) != (DWORD)-1;
        if (GetThreadId(h[n]) != GetCurrentThreadId() && (!stopped[n] || !GetThreadContext(h[n], &c) || busy(c.Rip))) inside = 1;
        n++;
    }
    DWORD old = inside || n == MAX_THREADS ? 0 : text_open();
    if (old) {
        for (int i = 0; i < g_n; i++)
            if (g_b[i].fast && depends(&g_b[i])) game_block(&g_b[i], g_game + g_b[i].at, 0), g_b[i].fast = 0;
        text_close(old);
    }
    while (n--) {
        if (stopped[n]) ResumeThread(h[n]);
        CloseHandle(h[n]);
    }
    return old != 0;
}

static int state_of(HANDLE h, unsigned *cw, unsigned *mxcsr) {
    CONTEXT c = {.ContextFlags = CONTEXT_FLOATING_POINT};
    if (SuspendThread(h) == (DWORD)-1) return 0;
    BOOL got = GetThreadContext(h, &c);
    ResumeThread(h);
    *cw = c.FltSave.ControlWord, *mxcsr = c.MxCsr;
    return got;
}
// 1 when the thread shows another state in four reads over 18 ms. One read proves nothing: the game's blocks that stay,
// and the C library, hold the truncate mode for a few instructions. The waits are uneven and spun: Sleep ends on the
// timer tick a sleeping thread wakes on, so every read would meet such a thread at the same point.
static int keeps_bad_state(HANDLE h, unsigned *cw, unsigned *mxcsr) {
    static const uint8_t wait_ms[4] = {0, 2, 5, 11};
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    for (int i = 0; i < 4; i++) {
        for (QueryPerformanceCounter(&t0), t = t0; (t.QuadPart - t0.QuadPart) * 1000 < f.QuadPart * wait_ms[i]; QueryPerformanceCounter(&t)) YieldProcessor();
        if (!state_of(h, cw, mxcsr) || state_ok(*cw, *mxcsr)) return 0;
    }
    return 1;
}
static int in_image(HMODULE m, const void *p) {
    const IMAGE_NT_HEADERS64 *nt = m ? (const void *)((const uint8_t *)m + ((const IMAGE_DOS_HEADER *)m)->e_lfanew) : NULL;
    return nt && (uintptr_t)p - (uintptr_t)m < nt->OptionalHeader.SizeOfImage;
}
// The threads that run the game's code: the loader's (its pthread shim starts every game thread in attila64.exe, and
// the main thread starts there) and SDL2.dll's (the game's sound and timer callbacks). Others keep states of their own.
static int game_thread(HANDLE h) {
    void *start = NULL;
    return g_info(h, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof start, NULL) == 0 &&
           (in_image(GetModuleHandleW(NULL), start) || in_image(GetModuleHandleW(L"SDL2.dll"), start));
}

// One look at every other game thread, then the blocks put back if one keeps another state (the test calls it too).
void x87_watch(void) {
    HANDLE h = NULL, next;
    unsigned cw, mxcsr;
    while (!g_bad && g_next(GetCurrentProcess(), h, ACCESS, 0, 0, &next) == 0) {
        if (h) CloseHandle(h);
        h = next;
        if (GetThreadId(h) == GetCurrentThreadId() || !game_thread(h) || !keeps_bad_state(h, &cw, &mxcsr)) continue;
        say("x87 rounding fix: thread %lu runs with x87 control word %04X, MXCSR %08X - the rounding blocks that need the default go back to the game's own",
            GetThreadId(h), cw, mxcsr);
        g_bad = 1;
    }
    if (h) CloseHandle(h);
    if (g_bad && g_dep && put_back()) {
        say("x87 rounding fix: %ld rounding blocks put back to the game's own code (the truncating ones stay: they are right in any state)", g_dep);
        g_dep = 0;
    }
}
static DWORD WINAPI watcher(LPVOID unused) {
    (void)unused;
    while (g_dep) Sleep(g_bad ? 10 : 10000), x87_watch();   // after a bad look: again until no thread is inside a block
    return 0;
}

// Every block of x87.h checked first (another fix or the loader may have changed one), then all written at once.
// Before the game's code runs, on a thread in the game's state: that state decides whether the roundss forms go in.
int x87_install(void) {
    unsigned a, b, c = 0, d;
    unsigned short cw;
    __get_cpuid(1, &a, &b, &c, &d);
    __asm__("fnstcw %0" : "=m"(cw));
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    g_next = (void *)GetProcAddress(ntdll, "NtGetNextThread"), g_info = (void *)GetProcAddress(ntdll, "NtQueryInformationThread");
    // fisttp: SSE3. roundss: SSE4.1, this thread in the state it needs, and the two calls the watcher is made of
    int sse3 = c & 1, dep_ok = (c >> 19 & 1) && state_ok(cw, _mm_getcsr()) && g_next && g_info, t = 0, s = 0;
    if (!sse3 || !(g_b = HeapAlloc(GetProcessHeap(), 0, X87_BLOCKS * sizeof *g_b)))
        return say("x87 rounding fix: %s - nothing rewritten", sse3 ? "no memory" : "this CPU has no SSE3 (fisttp)"), 0;
    for (int i = 0; i < X87_BLOCKS; i++) g_n += read_block((const uint8_t *)(uintptr_t)x87_at[i], &g_b[g_n]);
    DWORD old = g_n ? text_open() : 0;
    for (int i = 0; old && i < g_n; i++) {
        struct block *k = &g_b[i];
        uint8_t o[80];
        unsigned n = fast_block(k, o);
        if (n > k->len || (depends(k) && !dep_ok)) continue;
        nops(o + n, k->len - n);
        memcpy(g_game + k->at, o, k->len);
        k->fast = 1;
        ++*(depends(k) ? &s : &t);
    }
    if (old) text_close(old);
    if (g_n != X87_BLOCKS) say("x87 rounding fix: %d of the %d rounding blocks are the known code - the others were changed by something else and stay as they are", g_n, X87_BLOCKS);
    say("x87 rounding fix: %d of %d rounding blocks rewritten (%d truncating via fisttp, %d via SSE4.1 roundss)%s", t + s, X87_BLOCKS, t, s,
        s || !g_n ? "" : !(c >> 19 & 1) ? " - this CPU has no SSE4.1: only the truncating ones" : " - non-default FPU state on this thread: only the truncating ones");
    if ((g_dep = s)) CloseHandle(CreateThread(NULL, 64 << 10, watcher, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL));
    return t + s == X87_BLOCKS ? 1 : t + s ? 2 : 0;
}
