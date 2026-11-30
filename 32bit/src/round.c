// Float rounding. In 1,287 places the game turns a float into a whole number by switching the x87 rounding mode for
// one instruction and back (two fldcw, and a 2-byte store read back as 4 bytes). The functions that do it most took
// 14 % of the main thread on the campaign map and 7 % in battle; with the blocks rewritten in place, so that nothing
// switches any more, 5 % and 4 % (measured in game with the old fix).
//
// In the game (both builds; build/round/*.py are the checks, notes/round.md the numbers): the blocks are one inline
// assembly routine, the same bytes everywhere but for four stack displacements A C T R and the mode:
//     push eax; fld dword [esp+A]; fstcw [esp+C]; mov eax,[esp+C]; or eax,MODE; mov [esp+T],eax; fldcw [esp+T];
//     fistp dword [esp+R]  (or: frndint; fstp dword [esp+R]);  fldcw [esp+C]; pop eax
// MODE 0x400 rounds down and 0x800 up while the thread's own rounding mode is the default, 0xC00 truncates always.
// No call, jump or relocated pointer in the whole .text lands inside a block; none holds a relocated address; the
// status flags a block leaves are written again before anything reads them.
// The five blocks of the campaign map's fog of war, terrain height and curve table have their own switch:
//@ round_fog    0x0D79AC8 0x6E   two blocks (round down) in the fog-of-war cell test FUN_10d79aa0
//@ round_height 0x189B363 0x24   one block (round up) in the terrain height grid FUN_1189b2f0
//@ round_curve  0x174A8BD 0x56   two blocks (frndint down, then truncate) in the curve table FUN_1174a780
#include "base.h"
#include "round.sites.h"
#include <cpuid.h>
#include <xmmintrin.h>

// A block as found: where it is and the six values that are all it differs by. a c t r: the displacements from esp
// (after the block's push) of the input, the saved control word, its changed copy and the result.
struct block { uint32_t rva; uint8_t a, c, t, r, mode, frnd, len, campaign, fast; };   // mode: 1 down, 2 up, 3 truncate
enum { MAX_BLOCKS = 2048 };
static struct block *g_blocks;
static int g_n;                   // blocks found
static volatile LONG g_dep;       // rewritten ones that are only right in the default FPU / SSE state (0: nothing to guard)
static uint8_t *g_text;
static uint32_t g_text_size;
static volatile LONG g_bad;       // the watcher saw a game thread that keeps another state

// The game's block from its six values: 36 bytes, 38 with frndint.
static unsigned game_block(const struct block *b, uint8_t *o) {
    static const uint8_t head[27] = {0x50, 0xD9, 0x44, 0x24, 0, 0x9B, 0xD9, 0x7C, 0x24, 0, 0x8B, 0x44, 0x24, 0, 0x0D, 0, 0, 0, 0,
                                     0x89, 0x44, 0x24, 0, 0xD9, 0x6C, 0x24, 0};
    memcpy(o, head, 27);
    o[4] = b->a, o[9] = o[13] = b->c, o[16] = (uint8_t)(b->mode << 2), o[22] = o[26] = b->t;
    uint8_t *p = o + 27;
    if (b->frnd) memcpy(p, "\xD9\xFC\xD9\x5C\x24", 5), p += 5;   // frndint; fstp dword [esp+R]
    else memcpy(p, "\xDB\x5C\x24", 3), p += 3;                    // fistp dword [esp+R]
    *p++ = b->r;
    memcpy(p, "\xD9\x6C\x24", 3), p[3] = b->c, p[4] = 0x58;
    return (unsigned)(p + 5 - o);
}

// 1 when the bytes at p are a block, byte for byte. The four slots must be apart (input and result may be the same
// one, as with frndint) and within 4..0x7C, as they are in all 1,287: the forms below use them up to +2 and -4.
static int apart(int x, int y) { return x - y >= 4 || y - x >= 4; }
static int block_at(const uint8_t *p, struct block *b) {
    uint8_t want[38];
    b->a = p[4], b->c = p[9], b->mode = p[16] >> 2, b->t = p[22], b->frnd = p[27] == 0xD9, b->r = p[b->frnd ? 32 : 30];
    b->len = (uint8_t)game_block(b, want);
    int a = b->a, c = b->c, t = b->t, r = b->r;
    return memcmp(p, want, b->len) == 0 && b->mode >= 1 && b->mode <= 3 && a >= 4 && c >= 4 && t >= 4 && r >= 4 && a <= 0x7C && c <= 0x7C &&
           t <= 0x7C && r <= 0x7C && apart(c, t) && apart(a, c) && apart(a, t) && apart(r, c) && apart(r, t) && (a == r || apart(a, r));
}

// What a block becomes; the rest of its bytes are nops. Checked against the game's block for every float there is, and
// every block against its own on 752 edge values with the registers and the whole frame compared (tests/round_test.c).
// - truncate: the game's own instructions with fisttp (SSE3: truncates whatever the mode) for the mode switch, and the
//   two scratch slots filled by 2-byte stores instead of the 4-byte reload. Same result, slots, eax and x87 state in
//   any FPU state.
// - round down / up: roundss (SSE4.1), then cvttss2si for an int result. Same result while the thread's x87 rounding
//   mode is the default (the game's `or` only then means down / up) and SSE has denormals-are-zero off (a tiny
//   negative value must still round down to -1); all exceptions masked, as the game runs. xmm0's low part waits in
//   the scratch slot T; the saved control word C is not written. Both slots are the routine's own variables: the code
//   after a block writes them before it reads them (followed path by path for 1,036 of these 1,121 blocks; after the
//   others a slot's address goes to a call first: notes/round.md).
static int needs_state(const struct block *b) { return b->frnd || b->mode != 3; }
static void fast_block(const struct block *b, uint8_t *o) {
    uint8_t a = b->a, c = b->c, t = b->t, r = b->r, imm = (uint8_t)(8 + b->mode);   // roundss: 9 down, 10 up, 11 truncate; no precision exception
    memset(o, 0x90, b->len);
    if (b->frnd) {   // no push: the displacements are 4 less
        const uint8_t f[28] = {0xF3, 0x0F, 0x11, 0x44, 0x24, t - 4,              // movss [T],xmm0
                               0x66, 0x0F, 0x3A, 0x0A, 0x44, 0x24, a - 4, imm,   // roundss xmm0,[A],imm
                               0xF3, 0x0F, 0x11, 0x44, 0x24, r - 4,              // movss [R],xmm0
                               0x66, 0x0F, 0x3A, 0x22, 0x44, 0x24, t - 4, 0};    // pinsrd xmm0,[T],0
        memcpy(o, f, sizeof f);
    } else if (b->mode == 3) {
        const uint8_t f[34] = {0x50, 0xD9, 0x44, 0x24, a,        // push eax; fld dword [A]
                               0x9B, 0xD9, 0x7C, 0x24, c,        // fstcw [C]
                               0xD9, 0x7C, 0x24, t,              // fnstcw [T]
                               0x80, 0x4C, 0x24, t + 1, 0x0C,    // or byte [T+1],0Ch
                               0x66, 0x8B, 0x44, 0x24, c + 2,    // mov ax,[C+2]     the half of C the game never set ...
                               0x66, 0x89, 0x44, 0x24, t + 2,    // mov [T+2],ax     ... is in its copy too
                               0xDB, 0x4C, 0x24, r, 0x58};       // fisttp dword [R]; pop eax
        memcpy(o, f, sizeof f);
    } else {
        const uint8_t f[32] = {0x50, 0xF3, 0x0F, 0x11, 0x44, 0x24, t,            // push eax; movss [T],xmm0
                               0x66, 0x0F, 0x3A, 0x0A, 0x44, 0x24, a, imm,       // roundss xmm0,[A],imm
                               0xF3, 0x0F, 0x2C, 0xC0, 0x89, 0x44, 0x24, r,      // cvttss2si eax,xmm0; mov [R],eax
                               0x66, 0x0F, 0x3A, 0x22, 0x44, 0x24, t, 0, 0x58};  // pinsrd xmm0,[T],0; pop eax
        memcpy(o, f, sizeof f);
    }
}

// ---- the guard: the state the round down / up forms are right in
// x87: rounding mode 00 and every exception masked; SSE: every exception masked and denormals-are-zero off (its own
// rounding mode and flush-to-zero do not reach a roundss that names its mode).
static int state_ok(unsigned cw, unsigned mxcsr) { return (cw & 0x0C3F) == 0x003F && (mxcsr & 0x1FC0) == 0x1F80; }

// One protection change for all writes: poke() once a block is 3 system calls a block, 7 ms for the 1,287.
static int text_open(DWORD *old) { return VirtualProtect(g_text, g_text_size, PAGE_EXECUTE_READWRITE, old); }
static void text_close(DWORD old) {
    VirtualProtect(g_text, g_text_size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_text, g_text_size);
}

static int busy(uintptr_t eip) {   // a stopped thread stands in a block that is about to change back
    uint32_t rva = (uint32_t)(eip - (uintptr_t)g_game);
    for (int i = 0; i < g_n; i++)
        if (g_blocks[i].fast && needs_state(&g_blocks[i]) && rva - g_blocks[i].rva < g_blocks[i].len) return 1;
    return 0;
}
static void put_back(void) {   // every other thread is stopped (no log line here); the truncating blocks stay: they are right in any state
    DWORD old;
    if (!text_open(&old)) return;
    for (int i = 0; i < g_n; i++)
        if (g_blocks[i].fast && needs_state(&g_blocks[i])) game_block(&g_blocks[i], g_game + g_blocks[i].rva), g_blocks[i].fast = 0;
    text_close(old);
    g_dep = 0;
}
static void check(void) {   // the main thread, once a frame
    unsigned short cw;
    __asm__("fnstcw %0" : "=m"(cw));
    int n = g_dep;
    if (!n || (!g_bad && state_ok(cw, _mm_getcsr())) || !paused(busy, put_back)) return;   // a thread in a block: again next frame
    say(g_dep ? "x87 fix: non-default rounding control or DAZ seen on a game thread - the game's code cannot be written, %d rounding sites stay"
              : "x87 fix: non-default rounding control or DAZ seen on a game thread - %d rounding sites restored", n);
    g_dep = 0;
}

// ---- the watcher: the other game threads' state, every 10 s. Two ntdll calls, there since Windows Vista: this process's
// threads handed out one by one (a Toolhelp snapshot walks every thread of the system: 75 ms a look with 14,000 of
// them, against 0.04 ms), and where a thread was started.
static LONG(NTAPI *g_next_thread)(HANDLE process, HANDLE after, ACCESS_MASK access, ULONG attributes, ULONG flags, HANDLE *next);   // NtGetNextThread
static LONG(NTAPI *g_thread_info)(HANDLE thread, int what, PVOID out, ULONG size, PULONG used);                                  // NtQueryInformationThread

static int state_of(HANDLE h, unsigned *cw, unsigned *mxcsr) {
    CONTEXT c = {.ContextFlags = CONTEXT_FLOATING_POINT | CONTEXT_EXTENDED_REGISTERS};
    if (SuspendThread(h) == (DWORD)-1) return 0;
    BOOL got = GetThreadContext(h, &c);
    ResumeThread(h);
    *cw = c.FloatSave.ControlWord & 0xFFFF;
    memcpy(mxcsr, c.ExtendedRegisters + 24, 4);   // the FXSAVE picture: MXCSR at byte 24
    return got;
}
// 1 when the thread shows another state in four reads over 18 ms. One read proves nothing: the game's blocks that are
// not rewritten, and its C library, hold the truncate mode for a few instructions. The waits are uneven and spun: Sleep
// ends on the timer tick a sleeping thread wakes on, so every read would meet such a thread at the same point.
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
    const IMAGE_NT_HEADERS32 *nt = (const void *)((const uint8_t *)m + ((const IMAGE_DOS_HEADER *)m)->e_lfanew);
    return (uintptr_t)p - (uintptr_t)m < nt->OptionalHeader.SizeOfImage;
}
// Only threads started in the game's code or the exe run the game's code as a rule; others keep states of their own
// (XAudio2's thread has DAZ on and once had every block put back for nothing).
static int game_thread(HANDLE h) {
    void *start = NULL;
    return g_thread_info(h, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof start, NULL) == 0 &&
           (in_image((HMODULE)g_game, start) || in_image(GetModuleHandleW(NULL), start));
}
void round_watch(void) {   // one look at every other thread (the test calls it too)
    HANDLE h = NULL, next;
    unsigned cw, mxcsr;
    while (!g_bad && g_next_thread(GetCurrentProcess(), h, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, 0, 0, &next) == 0) {
        if (h) CloseHandle(h);
        h = next;
        if (GetThreadId(h) == GetCurrentThreadId() || !game_thread(h) || !keeps_bad_state(h, &cw, &mxcsr)) continue;
        say("x87 fix: thread %lu runs with x87 control word %04X, MXCSR %08X - rounding sites will be restored", GetThreadId(h), cw, mxcsr);
        g_bad = 1;
    }
    if (h) CloseHandle(h);
}
static DWORD WINAPI watcher(LPVOID unused) {
    (void)unused;
    while (g_dep && !g_bad) {
        Sleep(10000);
        round_watch();
    }
    return 0;
}

// ---- finding and rewriting
static struct site *const g_campaign[3] = {&S_round_fog, &S_round_height, &S_round_curve};

// Every block of the .text, once. Only in the two builds the blocks were checked in (nothing jumps into one; flags and
// scratch slots dead after it). Safe on code other fixes have changed: every byte of a block is compared, so one that
// something wrote into is not a block any more and stays as it is, and a jump written beside one changes nothing.
static int scan(void) {
    const IMAGE_NT_HEADERS32 *nt = (const void *)(g_game + ((const IMAGE_DOS_HEADER *)g_game)->e_lfanew);
    const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    DWORD stamp = nt->FileHeader.TimeDateStamp;
    if (g_blocks) return 1;
    if ((stamp != 0x69CE1786 && stamp != 0x6A4F4723) || memcmp(s->Name, ".text", 6) != 0 || s->Misc.VirtualSize < 38 ||
        !(g_blocks = HeapAlloc(GetProcessHeap(), 0, MAX_BLOCKS * sizeof *g_blocks)))
        return say("x87 fix: not the game version whose rounding blocks are known (or no memory) - nothing rewritten"), 0;
    g_text = g_game + s->VirtualAddress, g_text_size = s->Misc.VirtualSize;
    for (const uint8_t *p = g_text, *end = g_text + g_text_size - 38; p <= end && g_n < MAX_BLOCKS; p++) {
        struct block *b = &g_blocks[g_n];
        if (p[5] != 0x9B || p[0] != 0x50 || !block_at(p, b)) continue;   // the wait: the rarest fixed byte, tried first
        b->rva = (uint32_t)(p - g_game), b->fast = b->campaign = 0;
        for (int i = 0; i < 3; i++)
            if (b->rva - g_campaign[i]->rva[g_gog] < g_campaign[i]->len) b->campaign = (uint8_t)(i + 1);
        g_n++;
        p += b->len - 1;
    }
    if (g_n != 1287) say("x87 fix: %d of the game's 1287 rounding blocks found - the others were changed by something else and stay as they are", g_n);
    return 1;
}

// One half: the campaign map's five blocks, or all the others. found: how many there are; t and s: rewritten with
// fisttp and with roundss. Must run before the game's code does (as all installs), on a thread in the game's state.
static int rewrite(int campaign, const int *stretch_ok, int *found, int *t, int *s) {
    unsigned a, b, c = 0, d;
    unsigned short cw;
    DWORD old;
    *found = *t = *s = 0;
    if (!scan()) return 0;
    if (!text_open(&old)) return say("x87 fix: the game's code cannot be written (Windows error %lu)", GetLastError()), 0;
    __get_cpuid(1, &a, &b, &c, &d);
    __asm__("fnstcw %0" : "=m"(cw));
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    g_next_thread = (void *)GetProcAddress(ntdll, "NtGetNextThread"), g_thread_info = (void *)GetProcAddress(ntdll, "NtQueryInformationThread");
    // fisttp: SSE3. roundss: SSE4.1, this thread in the state it needs, and the two calls the watcher is made of
    int sse3 = c & 1, sse41 = (c >> 19) & 1 && state_ok(cw, _mm_getcsr()) && g_next_thread && g_thread_info, dep = 0;
    for (int i = 0; i < g_n; i++) {
        struct block *k = &g_blocks[i];
        if (!k->campaign != !campaign) continue;
        ++*found;
        if ((campaign && !stretch_ok[k->campaign - 1]) || !(needs_state(k) ? sse41 : sse3)) continue;
        fast_block(k, g_game + k->rva);
        k->fast = 1;
        ++*(needs_state(k) ? s : t), dep += needs_state(k);
    }
    text_close(old);
    int first = dep && !g_dep;   // the first blocks that need the guard
    g_dep += dep;                // before the watcher starts: it ends when there is nothing to guard
    if (first) {
        each_frame(check);
        CloseHandle(CreateThread(NULL, 64 << 10, watcher, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL));
    }
    return *t + *s == *found ? *found != 0 : *t + *s ? 2 : 0;
}

int round_campaign_install(void) {
    int ok[3], found, t, s;
    for (int i = 0; i < 3; i++) ok[i] = site(g_campaign[i]) != NULL;
    int r = rewrite(1, ok, &found, &t, &s);
    say("campaign fix: %d of %d x87 rounding-mode blocks replaced (fog of war, terrain height, curve table)", t + s, found);
    return r;
}

int round_x87_install(void) {
    int found, t, s, r = rewrite(0, NULL, &found, &t, &s);
    say("x87 fix: %d of %d rounding-mode blocks replaced (%d truncating via fisttp, %d via SSE4.1 roundss)%s", t + s, found, t, s,
        t + s == found ? "" : !t ? " - SSE3 missing: none of the truncating ones" : " - SSE4.1 missing or non-default FPU state: only the truncating ones");
    return r;
}
