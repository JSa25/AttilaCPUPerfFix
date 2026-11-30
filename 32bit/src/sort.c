// Two render-list sorts, and the soldiers' draw lists sorted on several threads.
//
// The game sorts each list of draw instances with std::sort, comparing through the pointers: an instance's two 32-bit
// keys are read again for every comparison, and every comparison is a branch the CPU cannot predict. Here the keys are
// read once (the reads prefetched 32 instances ahead) and the list is radix-sorted on them: ascending by key, instances
// with equal keys in the order they came in. That is the order every release of this fix has given. (The game's own
// sort is not stable: among equal keys it leaves whatever its swaps happened to leave, another sequence again in the
// Linux build. notes/sort.md has the algorithm and what following it exactly would cost.)
// In a battle one job merges, sorts and hands on the 23 lists of every soldier mesh while the main thread waits for it;
// with 8 logical processors or more those lists are sorted by that job's thread and up to three threads of ours.
//
// In the game: both sorts are std::sort over instance pointers, cdecl (first, last, ideal, pred), ascending by the
// unsigned 64-bit key at +0x68 (weighted instances) / +0x48 (rigid ones). Each has one caller outside itself, which is
// pointed at the functions below; the game's sort functions stay as they are and are no longer called.
//@ draw_call 0x17B9270 0x53    (list): merge; sort(list[0xC], +list[8]*4, list[8], list) at +0x27. Then the job's entry: call job at +0x4B
//@ draw_sort 0x17AD5D0 0x276   keys +0x6C, +0x68
//@ list_call 0x17B9170 0x75    the same for the rigid lists: sort at +0x27 (the stretch runs on into the next function: alone it is not unique)
//@ list_sort 0x17ACB50 0x276   keys +0x4C, +0x48
// The job, stdcall (node, ctx): merge(node); sort the node's meshes (count +8, pointers +0xC); for each of 23 passes,
// for each mesh: vtable +0xD8, then vtable +0x130 (pass). For a soldier mesh that slot is `stub`: list = mesh + 0x274 +
// pass * 0x20, jump to `append`, which calls draw_call (list) and pushes the list's instances onto the mesh's master
// list. merge, thiscall (list): the per-thread vectors go into the list's own (count +8, pointers +0xC), once.
//@ job    0x17B92D0 0xAB    merge at +0xD
//@ stub   0x186BDC0 0x19    jmp append at +0x14
//@ append 0x186BC80 0x5E    call draw_call at +0xC
//@ merge  0x178FD90 0x108
#include "base.h"
#include "sort.sites.h"

enum { DRAW_KEY = 0x68, LIST_KEY = 0x48, BY_HAND = 32 };
struct kp { uint64_t key; void *item; };
static __thread struct kp *t_copy;   // this thread's room for two copies of a list (and one pair more); sort_thread_exit frees it
static __thread unsigned t_room;     // items a copy

static struct kp *room(unsigned n) {
    if (n > t_room) {
        DWORD err = GetLastError();   // the game's sort leaves it alone
        unsigned want = n + n / 2;
        if (t_copy) HeapFree(GetProcessHeap(), 0, t_copy);
        t_copy = n < 1u << 26 ? HeapAlloc(GetProcessHeap(), 0, (want * 2 + 1) * sizeof *t_copy) : NULL;
        t_room = t_copy ? want : 0;
        SetLastError(err);
    }
    return n <= t_room ? (struct kp *)(((uintptr_t)t_copy + 15) & ~(uintptr_t)15) : NULL;   // on 16 bytes: no pair lies across two cache lines
}

void sort_thread_exit(void) {   // DLL_THREAD_DETACH
    if (t_copy) HeapFree(GetProcessHeap(), 0, t_copy);
    t_copy = NULL, t_room = 0;
}

static inline uint64_t key_of(const void *item, unsigned at) {   // the low word first: compared as (high, low), as the game does
    uint64_t k;
    memcpy(&k, (const char *)item + at, 8);
    return k;
}
#define BYTE(pair, d) (((const uint8_t *)&(pair).key)[d])   // byte d of the key, 0 the lowest

// Insertion sort in place: faster for short lists; a long one only comes here when there is no memory. Kept out of
// line: inlined, it costs the long lists' loops 3 % (measured; the compiler then runs short of registers there).
static __attribute__((noinline)) void by_hand(void **first, unsigned n, unsigned at) {
    for (unsigned i = 1; i < n; i++) {
        void *v = first[i];
        uint64_t k = key_of(v, at);
        unsigned j = i;
        for (; j && key_of(first[j - 1], at) > k; j--) first[j] = first[j - 1];
        first[j] = v;
    }
}

// Ascending by the key at item + at, equal keys in the order they came in.
static void sort_keys(void **first, void **last, unsigned at) {
    unsigned n = (unsigned)(last - first);
    struct kp *a = n > BY_HAND ? room(n) : NULL;
    if (!a) {
        by_hand(first, n, at);
        return;
    }
    struct kp *b = a + n;
    uint64_t any = 0, all = ~0ull;   // OR and AND of the keys
    for (unsigned i = 0; i < n; i++) {
        if (i + 32 < n) __builtin_prefetch((const char *)first[i + 32] + at);
        a[i].key = key_of(first[i], at), a[i].item = first[i];
        any |= a[i].key, all &= a[i].key;
    }
    // One pass a key byte, the lowest first, each keeping the order of the one before. Lists have few bytes that
    // differ between keys, and those take few values: a byte that is the same in every key is skipped, and the table
    // is only cleared and summed over lo..hi (every key's byte lies between the AND's and the OR's).
    unsigned h[256];
    for (unsigned d = 0; d < 8; d++) {
        unsigned lo = (uint8_t)(all >> (8 * d)), hi = (uint8_t)(any >> (8 * d)), sum = 0;
        if (lo == hi) continue;
        memset(h + lo, 0, (hi - lo + 1) * sizeof *h);
        for (unsigned i = 0; i < n; i++) h[BYTE(a[i], d)]++;
        for (unsigned v = lo; v <= hi; v++) {
            unsigned c = h[v];
            h[v] = sum, sum += c;
        }
        for (unsigned i = 0; i < n; i++) b[h[BYTE(a[i], d)]++] = a[i];
        struct kp *t = a;
        a = b, b = t;
    }
    for (unsigned i = 0; i < n; i++) first[i] = a[i].item;
}

// Set on the job's thread while the game's job function runs after its lists were sorted here: its own sort calls
// then have nothing to do.
static __thread char t_sorted;

static void __cdecl draw_sort(void **first, void **last, int ideal, void *pred) {
    (void)ideal, (void)pred;
    if (!t_sorted) sort_keys(first, last, DRAW_KEY);
}
static void __cdecl list_sort(void **first, void **last, int ideal, void *pred) {
    (void)ideal, (void)pred;
    sort_keys(first, last, LIST_KEY);
}

static int redirect(struct site *caller, struct site *sort, void *to, const char *name) {
    uint8_t *call = site(caller), *fn = site(sort);
    if (!call || !fn) return 0;
    if (call_target(call + 0x27) != fn) return say("%s: the call does not lead to the known sort - not replaced", name), 0;
    call_to(call + 0x27, to);
    say("%s replaced (key extraction + radix sort, prefetched)", name);
    return 1;
}

// 1: both sorts; 2: one of them (each is right alone); 0: none
static int g_draw_in;
int sort_install(void) {
    g_draw_in = redirect(&S_draw_call, &S_draw_sort, draw_sort, "battle draw-list sort");
    int n = g_draw_in + redirect(&S_list_call, &S_list_sort, list_sort, "render-list sort (+0x4C/+0x48)");
    return n == 2 ? 1 : n ? 2 : 0;
}

// ---- the soldiers' draw lists on several threads. Before the game's job function runs, its thread merges every list
// (the game's own merge, on the thread that would have called it), then it and the helpers sort them, then the game's
// function runs as it is: its merges find nothing to do, its sort calls return at once, and it hands the lists on in
// its own order. A list after merge and sort depends on that list alone, so nothing else changes. The helpers run
// sort_keys and nothing else: no game code, no allocator of the game, nothing shared but the list they hold.
enum { PASSES = 23, MIN_ITEMS = 8192 };   // fewer instances than that in the job: not worth waking anyone
struct task { void **first; unsigned n; };
static struct task *volatile g_task;   // this job's lists; written only by the thread that holds g_busy, between jobs
static unsigned g_tasks;
static volatile LONG g_next, g_open, g_left, g_looking, g_busy;
static HANDLE g_wake;
static int g_helpers, g_running;
static void(__thiscall *g_merge)(void *list);
static void(__stdcall *g_job)(uint8_t *node, void *ctx);
static void *g_stub;

// A list is taken with a compare-and-swap on the next index, so a thread that read an old index can only take one
// that is still free; and no thread is in here when the next job's lists are handed out (g_looking), so none checks
// an index against one job's count and takes it in the next.
static void take_lists(void) {
    for (LONG i; (i = g_next) < g_open;)
        if (InterlockedCompareExchange(&g_next, i + 1, i) == i) {
            struct task t = g_task[i];
            sort_keys(t.first, t.first + t.n, DRAW_KEY);
            InterlockedDecrement(&g_left);
        }
}

static DWORD WINAPI helper(LPVOID unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(g_wake, INFINITE);
        InterlockedIncrement(&g_looking);
        take_lists();
        InterlockedDecrement(&g_looking);
    }
}

// 1: every list of this job is merged and sorted. 0: the game's function does it all, as before (another kind of mesh
// in the job, a small job, another soldier job has the helpers, no memory).
static int sort_lists(uint8_t *node) {
    g_merge(node);
    unsigned meshes = *(unsigned *)(node + 8), lists = 0, items = 0;
    uint8_t **mesh = *(uint8_t ***)(node + 0xC);
    for (unsigned m = 0; m < meshes; m++)
        if ((*(void ***)mesh[m])[0x130 / 4] != g_stub) return 0;
    if (!meshes || InterlockedCompareExchange(&g_busy, 1, 0)) return 0;
    DWORD err = GetLastError();
    while (g_looking) YieldProcessor();   // a helper that woke late is still looking at the last job's numbers
    if (meshes * PASSES > g_tasks) {
        if (g_task) HeapFree(GetProcessHeap(), 0, g_task);
        g_tasks = (g_task = HeapAlloc(GetProcessHeap(), 0, meshes * PASSES * 2 * sizeof *g_task)) ? meshes * PASSES * 2 : 0;
    }
    for (unsigned m = 0; g_tasks && m < meshes; m++)
        for (unsigned pass = 0; pass < PASSES; pass++) {
            uint8_t *list = mesh[m] + 0x274 + pass * 0x20;
            g_merge(list);
            unsigned n = *(unsigned *)(list + 8);
            items += n;
            if (n > 1) g_task[lists++] = (struct task){*(void ***)(list + 0xC), n};
        }
    int sorted = 0;
    if (lists > 1 && items >= MIN_ITEMS) {
        if (!g_wake) g_wake = CreateSemaphoreW(NULL, 0, 64, NULL);
        while (g_wake && g_running < g_helpers) {
            // 256 KB of address space each, not the exe's default stack: the 32-bit game has none to spare
            HANDLE h = CreateThread(NULL, 256 << 10, helper, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
            if (!h) break;
            // the job, and the main thread behind it, waits for a helper that holds a list: one step above normal, so
            // it is not parked in the middle of one when every core is busy
            SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);
            CloseHandle(h);
            g_running++;
        }
        if (g_running) {
            g_next = 0, g_left = (LONG)lists;
            InterlockedExchange(&g_open, (LONG)lists);
            ReleaseSemaphore(g_wake, g_running, NULL);
            take_lists();
            for (unsigned spin = 0; g_left; spin++)   // a helper is finishing the list it took
                if (spin < 4000) YieldProcessor(); else SwitchToThread();
            InterlockedExchange(&g_open, 0);
            sorted = 1;
        }
    }
    SetLastError(err);
    InterlockedExchange(&g_busy, 0);
    return sorted;
}

static void __stdcall list_job(uint8_t *node, void *ctx) {
    t_sorted = (char)sort_lists(node);
    g_job(node, ctx);
    t_sorted = 0;
}

// Needs the draw-list sort above (sort_install first).
int parsort_install(void) {
    static const char what[] = "soldier draw lists on several threads";
    if (!g_draw_in) return say("%s: not installed (it needs the draw-list sort)", what), 0;
    uint8_t *call = site(&S_draw_call), *job = site(&S_job), *stub = site(&S_stub), *append = site(&S_append), *merge = site(&S_merge);
    if (!call || !job || !stub || !append || !merge) return 0;
    if (call_target(call + 0x4B) != job || call_target(job + 0xD) != merge || call_target(call + 5) != merge || call_target(stub + 0x14) != append ||
        call_target(append + 0xC) != call)
        return say("%s: the job's functions do not call each other as known - not installed", what), 0;
    SYSTEM_INFO si;
    GetSystemInfo(&si);   // the game's own threads keep theirs: one helper from 8 logical processors, three from 16
    g_helpers = si.dwNumberOfProcessors >= 16 ? 3 : si.dwNumberOfProcessors >= 12 ? 2 : si.dwNumberOfProcessors >= 8;
    if (!g_helpers) return say("%s: not installed (fewer than 8 logical processors)", what), 0;
    g_job = (void *)job, g_merge = (void *)merge, g_stub = stub;
    call_to(call + 0x4B, list_job);
    say("soldier draw lists sorted on %d threads (the list job + %d helpers)", g_helpers + 1, g_helpers);
    return 1;
}
