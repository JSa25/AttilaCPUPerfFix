// The address-space watch. The 32-bit game runs out of address space with big mods and does not check for it: a player's
// game crashed leaving battles at empire+0x104420, a read of address 0, because a pack file's view could not be mapped.
// A file map of the game that fails is now logged, the allocator gives its spare memory back to Windows (heap_trim) and
// the map is tried once more. A failed VirtualAlloc of the game is logged. And a thread writes a line each time the
// largest free block of address space falls under 512 / 256 / 128 / 64 MB, so a crash log shows how close the game was.
//
// In the game (both builds): the one use of its MapViewOfFile import is in FUN_100df470, which maps a stretch of a
// file: MapViewOfFileEx at an address it got from a reserve-only VirtualAlloc probe, and where that gives nothing,
// MapViewOfFile. The result goes into a {view, data} pair, {0, 0} when both failed. Its only caller (FUN_100f0f50) hands
// the pair on, and the pack-data reader (+0x164E150) gives pair.data to the page-touch function FUN_10104400 without
// looking at it: the crash above. A second try is the same call again, so every caller sees what it saw before, a view
// or nothing. The map is not made under a lock that heap_trim() takes: that takes the game's heap lock and the pools',
// which are held only inside the allocator, and the allocator calls nothing of the game.
// The game's VirtualAlloc import has seven uses, all without an address: the probe above (reserve only: failing is
// its normal answer, and the map that follows is what gets logged), the rest commit. Two of those are the game's
// dlmalloc getting memory with its lock held, so a failure there is logged and never answered with a trim.
//@ file_map 0x0DF470 0x105   thiscall (out pair; mapping, offset low, offset high, bytes): VirtualAlloc probe +0x7C, MapViewOfFileEx +0xAF, MapViewOfFile +0xD5
#include "base.h"
#include "memwatch.sites.h"

int g_memwatch_trim = 1;   // the loader sets 0 when the allocator fix is not in (heap_trim then frees nothing): a failed map is logged, not tried again
static LPVOID(WINAPI *real_map)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
static LPVOID(WINAPI *real_alloc)(LPVOID, SIZE_T, DWORD, DWORD);
static volatile LONG g_map_lines = 40, g_alloc_lines = 20;   // a failing loop must not fill the log

static LPVOID WINAPI my_map(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T n) {
    LPVOID p = real_map(h, access, hi, lo, n);
    if (p) return p;
    DWORD err = GetLastError();
    size_t all, big;
    if (g_memwatch_trim) heap_trim(), p = real_map(h, access, hi, lo, n);
    if (InterlockedDecrement(&g_map_lines) >= 0) {
        address_space(&all, &big);
        say("memory: game file map (MapViewOfFile) of %lu KB FAILED (error %lu; address space %u MB free, largest free block %u MB)%s", (DWORD)(n >> 10), err,
            (unsigned)(all >> 20), (unsigned)(big >> 20),
            !g_memwatch_trim ? "" : p ? " - freed the mod's spare memory and tried again: worked" : " - freed the mod's spare memory and tried again: failed too");
    }
    if (!p) SetLastError(err);
    return p;
}

static LPVOID WINAPI my_alloc(LPVOID a, SIZE_T n, DWORD type, DWORD protect) {
    LPVOID p = real_alloc(a, n, type, protect);
    if (p || !(type & MEM_COMMIT)) return p;
    DWORD err = GetLastError();
    size_t all, big;
    if (InterlockedDecrement(&g_alloc_lines) >= 0) {
        address_space(&all, &big);
        say("memory: game VirtualAlloc of %lu KB FAILED (error %lu; address space %u MB free, largest free block %u MB)", (DWORD)(n >> 10), err, (unsigned)(all >> 20),
            (unsigned)(big >> 20));
    }
    SetLastError(err);
    return p;
}

// One walk of the address space every 5 s, at the lowest priority. A walk costs about 0.35 us a region plus 5 ns a
// committed page (measured: 3 ms with 10,000 regions, 14 ms with 40,000), and while it runs another thread's VirtualAlloc
// takes 2.6 us longer: nothing a frame notices, so no rule for walking less often is needed (notes/memwatch.md).
static DWORD WINAPI low_water(LPVOID arg) {
    (void)arg;
    static const unsigned marks[4] = {512, 256, 128, 64};
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (unsigned next = 0, mb; next < 4;) {
        size_t all, big;
        Sleep(5000);
        address_space(&all, &big);
        if ((mb = (unsigned)(big >> 20)) >= marks[next]) continue;
        while (next < 4 && mb < marks[next]) next++;   // the marks passed at once: one line
        say("memory: address space getting low - largest free block %u MB, %u MB free in all%s", mb, (unsigned)(all >> 20),
            mb < 128 ? " (the game may crash when it next loads something big)" : "");
    }
    return 0;
}

// 1: both imports watched, 2: one of them, 0: none. Called only with [mod] crash_logging on.
int memwatch_install(void) {
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    size_t all, big;
    void *was;
    int n = 0;
    if (!site(&S_file_map)) g_memwatch_trim = 0;   // the mapping code is not the one read above: watch, change nothing
    real_map = (void *)GetProcAddress(k, "MapViewOfFile");   // before the hooks go in: another thread may call at once
    real_alloc = (void *)GetProcAddress(k, "VirtualAlloc");
    if ((was = import_hook("MapViewOfFile", my_map))) real_map = was, n++;
    if ((was = import_hook("VirtualAlloc", my_alloc))) real_alloc = was, n++;
    HANDLE t = CreateThread(NULL, 64 << 10, low_water, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);   // a small stack: address space is what the game lacks
    if (t) CloseHandle(t);
    address_space(&all, &big);
    say("memory watch: %d of 2 game imports watched (file maps, VirtualAlloc)%s; address space now %u MB free, largest free block %u MB", n,
        g_memwatch_trim ? ", spare memory freed and retried on a failure" : "", (unsigned)(all >> 20), (unsigned)(big >> 20));
    return n == 2 ? 1 : n ? 2 : 0;
}
