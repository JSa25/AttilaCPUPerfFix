// One hook on the game's main loop: a frame count, the moment the loop came back after a load, and the fixes' checks
// that must run on the main thread once a frame. With fps_on.txt in the game folder at start, frame times go to
// fps_log.csv (one line a second while the file exists, then a summary).
//
// In the game: the main loop (FUN_100c4940) calls its per-frame function FUN_100c1950 (thiscall, 3 arguments) from one
// place only; nothing else in the .text calls, jumps to or points at it. That call is pointed at the stub below, which
// runs our part and then goes on into the game's function with every register, flag and the FPU / SSE state as it was.
//@ frame_call 0x0C56A8 0x14   cmp [ebx+30h],0; je past; push esi; lea eax,[esp+48h]; mov ecx,ebx; push eax; push ebp; call FUN_100c1950 at +0xF
#include "base.h"
#include "frame.sites.h"
#include <stdio.h>
#include <stdlib.h>

volatile LONG g_frames;          // frames finished (only the main thread writes)
volatile DWORD g_steady_since;   // GetTickCount when the main loop came back after 1 s or more without a frame (a load)
volatile DWORD g_frame_tick;     // GetTickCount of the last frame (0: none yet)
static void (*g_each[8])(void);
void *g_frame_fn;                // the game's per-frame function: the stub jumps there

void each_frame(void (*f)(void)) {
    for (int i = 0; i < 8; i++)
        if (!g_each[i]) { g_each[i] = f; return; }
}

enum { RING = 16384 };
static LONG64 *g_stamps;         // with fps_on.txt: the last RING frames' times
static volatile LONG g_stamped;

__attribute__((used)) static void frame(void) {   // called from the stub
    DWORD now = GetTickCount();
    if (now - g_frame_tick >= 1000) g_steady_since = now;
    g_frame_tick = now;
    g_frames++;
    for (int i = 0; i < 8 && g_each[i]; i++) g_each[i]();
    if (g_stamps) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_stamps[g_stamped & (RING - 1)] = t.QuadPart;
        InterlockedIncrement(&g_stamped);
    }
}

__attribute__((naked)) static void frame_stub(void) {
    __asm__("pushal\n pushfl\n movl %esp, %ebp\n subl $512, %esp\n andl $-16, %esp\n fxsave (%esp)\n"
            "call _frame\n"
            "fxrstor (%esp)\n movl %ebp, %esp\n popfl\n popal\n jmp *_g_frame_fn\n");
}

// ---- fps_log.csv
static int by_size(const void *a, const void *b) { return (*(const double *)a > *(const double *)b) - (*(const double *)a < *(const double *)b); }
static void line(HANDLE f, const char *fmt, ...) {
    char b[200];
    va_list a;
    va_start(a, fmt);
    int n = _vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    DWORD w;
    if (n > 0) WriteFile(f, b, (DWORD)n, &w, NULL);
}
static DWORD WINAPI fps_log(LPVOID dir) {
    wchar_t flag[MAX_PATH], csv[MAX_PATH];
    _snwprintf(flag, MAX_PATH, L"%ls\\fps_on.txt", (const wchar_t *)dir);
    _snwprintf(csv, MAX_PATH, L"%ls\\fps_log.csv", (const wchar_t *)dir);
    enum { BINS = 20000 };   // the whole recording's frame times in 0.05 ms steps up to 1 s, for the summary's 1 % low
    double *ms = VirtualAlloc(NULL, RING * sizeof *ms + BINS * sizeof(unsigned), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    unsigned *bin = (unsigned *)(ms + RING), frames = 0;
    HANDLE f = CreateFileW(csv, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (!ms || f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    SYSTEMTIME st;
    GetLocalTime(&st);
    line(f, "# recording %04d-%02d-%02d %02d:%02d:%02d (delete fps_on.txt to stop)\nsecond,fps,one_percent_low_fps,worst_frame_ms\n", st.wYear, st.wMonth,
         st.wDay, st.wHour, st.wMinute, st.wSecond);
    double total = 0, worst_all = 0;
    LONG last = g_stamped;
    for (int sec = 1; GetFileAttributesW(flag) != INVALID_FILE_ATTRIBUTES; sec++) {
        Sleep(1000);
        LONG now = g_stamped;
        if (now - last > RING - 1) last = now - (RING - 1);   // more frames than the ring holds: the newest
        int n = 0;
        double secs = 0;
        for (LONG i = last + 1; i < now; i++) {
            double d = (double)(g_stamps[i & (RING - 1)] - g_stamps[(i - 1) & (RING - 1)]) * 1000.0 / (double)freq.QuadPart;
            ms[n++] = d, secs += d;
            bin[d < 0 ? 0 : d * 20 < BINS - 1 ? (unsigned)(d * 20) : BINS - 1]++;
            if (d > worst_all) worst_all = d;
        }
        last = now - 1;   // the frame in progress ends after this look: counted next time
        if (n < 2) continue;   // a loading screen or a pause
        frames += (unsigned)n, total += secs;
        qsort(ms, (size_t)n, sizeof *ms, by_size);
        double p99 = ms[n * 99 / 100];
        unsigned fps = (unsigned)(n * 10000.0 / secs + 0.5), low = (unsigned)(p99 > 0 ? 10000.0 / p99 + 0.5 : 0), worst = (unsigned)(ms[n - 1] * 100 + 0.5);
        line(f, "%d,%u.%u,%u.%u,%u.%02u\n", sec, fps / 10, fps % 10, low / 10, low % 10, worst / 100, worst % 100);
    }
    if (frames > 1) {
        unsigned seen = 0, i = 0;
        while (i < BINS - 1 && (seen += bin[i]) * 100ull < frames * 99ull) i++;   // the bin that holds the 99th percentile
        unsigned secs = (unsigned)(total / 100 + 0.5), fps = (unsigned)(frames * 10000.0 / total + 0.5), low = 200000 / (i + 1), worst = (unsigned)(worst_all * 10 + 0.5);
        line(f, "# summary: %u frames in %u.%u s, average %u.%u fps, 1%% low %u.%u fps, worst frame %u.%u ms\n", frames, secs / 10, secs % 10, fps / 10,
             fps % 10, low / 10, low % 10, worst / 10, worst % 10);
    }
    CloseHandle(f);
    return 0;
}

// dir: the game folder (fps_on.txt is looked for there once, now)
int frame_install(const wchar_t *dir) {
    static wchar_t folder[MAX_PATH];
    uint8_t *at = site(&S_frame_call);
    if (!at) return 0;
    g_frame_fn = call_target(at + 0xF);
    wchar_t flag[MAX_PATH];
    _snwprintf(flag, MAX_PATH, L"%ls\\fps_on.txt", dir);
    wcsncpy(folder, dir, MAX_PATH - 1);
    int timed = GetFileAttributesW(flag) != INVALID_FILE_ATTRIBUTES && (g_stamps = VirtualAlloc(NULL, RING * sizeof *g_stamps, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (timed) CloseHandle(CreateThread(NULL, 64 << 10, fps_log, folder, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL));
    call_to(at + 0xF, frame_stub);
    say("frame hook ready (per-frame safety checks)%s", timed ? "; frame times to fps_log.csv (fps_on.txt found)" : "");
    return 1;
}
