// Three of the battle's render-list sorts, done with each key read once: decal dirt, cloth and campaign vegetation.
//
// The game sorts each list of draw instances with std::sort (libstdc++: __introsort_loop, then __final_insertion_sort
// over the same range), comparing through the pointers: an instance's key is read again for every comparison, and
// every comparison is a branch the CPU cannot predict. Here the keys are read once (the reads prefetched 32 instances
// ahead) and the list is radix-sorted on them: ascending by key, instances with equal keys in the order they came in.
// That is the order of the old 64-bit fix, of the 32-bit fix and of the loader's own fast sort. (std::sort leaves equal
// keys in whatever order its swaps left.) The other two lists, soldiers and rigid parts, are the loader's: its fast
// sort (sort_fast.inc), which its parallel list preparation needs; they are not touched here.
//
// In the game (notes/sort.md; build/sort/facts.py, same.py, xref.py): each list's prepare_instances(mesh, view) takes
// list = mesh + 358h + view * 30h, merges the per-thread lists into it (+28h byte, +0Ch count, +10h item pointers) and
// with count != 0 calls the two sort functions on [items, items + count); they are called from nowhere else. Both
// compare the unsigned 64-bit key at instance + 50h, ascending. The three callers are one code but for their call
// targets, as are the three introsorts and the three final passes. The caller's call to the introsort (+4Dh) is pointed
// at sort_list below and its call to the final pass (+58h) becomes a NOP; the game's sort functions are not changed.
//@ dirt_call   0x3514290 0x66    RIGID_MESH_V5<RIGID_DECAL_DIRT_INSTANCE>::prepare_instances: introsort +4Dh, final +58h
//@ dirt_loop   0x3527230 0x34B   std::__introsort_loop<RIGID_DECAL_DIRT_INSTANCE**, INSTANCE_LIST_SORTER>: key +50h, unsigned
//@ dirt_final  0x3527580 0x18A   std::__final_insertion_sort<RIGID_DECAL_DIRT_INSTANCE**, ...>: the same compare
//@ cloth_call  0x350E820 0x66    RIGID_MESH_V5<RIGID_VERTEX_CLOTH_INSTANCE_V2>::prepare_instances
//@ cloth_loop  0x3529270 0x34B
//@ cloth_final 0x35295C0 0x18A
//@ veg_call    0x351A930 0x66    RIGID_MESH_V5<RIGID_CAMPAIGN_VEGETATION_INSTANCE>::prepare_instances
//@ veg_loop    0x3520A70 0x34B
//@ veg_final   0x3520DC0 0x18A
// The loader's two: the first three instructions of the soldiers' and rigid parts' introsort, where its hook_entry
// writes a jmp rel32 (interface.inc:103-122); only read, for the log.
//@ w_entry     0x353E120 0x6     std::__introsort_loop<WEIGHTED_INSTANCE**, ...>: push r15; push r14; push r13
//@ r_entry     0x3392D90 0x6     std::__introsort_loop<RIGID_INSTANCE_V2**, ...>
#include "base.h"
#include "sort.sites.h"

enum { KEY = 0x50, BY_HAND = 32 };
struct kp { uint64_t key; void *item; };
static __thread struct kp *t_copy;   // this thread's room for two copies of a list (HeapAlloc: on 16 bytes)
static __thread size_t t_room;       // items a copy
static DWORD g_fls = FLS_OUT_OF_INDEXES;   // holds t_copy too: Windows frees it when the thread ends (no DllMain call here)

static void WINAPI copy_free(void *p) { HeapFree(GetProcessHeap(), 0, p); }

static struct kp *room(size_t n) {
    if (n > t_room) {
        size_t want = n + n / 2;
        if (t_copy) HeapFree(GetProcessHeap(), 0, t_copy);
        t_copy = HeapAlloc(GetProcessHeap(), 0, want * 2 * sizeof *t_copy);
        t_room = t_copy ? want : 0;
        if (g_fls != FLS_OUT_OF_INDEXES) FlsSetValue(g_fls, t_copy);
    }
    return n <= t_room ? t_copy : NULL;
}

static inline uint64_t key_of(const void *item) {
    uint64_t k;
    memcpy(&k, (const char *)item + KEY, 8);
    return k;
}
#define BYTE(pair, d) (((const uint8_t *)&(pair).key)[d])   // byte d of the key, 0 the lowest

// Insertion sort in place: faster for short lists; a long one only comes here when there is no memory. Out of line:
// inlined, it cost the long lists' loops 3 % on 32-bit (the compiler then runs short of registers there).
static __attribute__((noinline)) void by_hand(void **first, size_t n) {
    for (size_t i = 1; i < n; i++) {
        void *v = first[i];
        uint64_t k = key_of(v);
        size_t j = i;
        for (; j && key_of(first[j - 1]) > k; j--) first[j] = first[j - 1];
        first[j] = v;
    }
}

// In place of __introsort_loop(first, last, depth): the whole range, ascending by key, equal keys in the order they
// came in (the final pass the game would run next is a NOP now).
GAME_CALL static void sort_list(void **first, void **last) {
    size_t n = (size_t)(last - first);
    struct kp *a = n > BY_HAND ? room(n) : NULL;
    if (!a) {
        by_hand(first, n);
        return;
    }
    struct kp *b = a + n;
    uint64_t any = 0, all = ~0ull;   // OR and AND of the keys
    for (size_t i = 0; i < n; i++) {
        if (i + 32 < n) __builtin_prefetch((const char *)first[i + 32] + KEY);
        a[i].key = key_of(first[i]), a[i].item = first[i];
        any |= a[i].key, all &= a[i].key;
    }
    // One pass a key byte, the lowest first, each keeping the order of the one before. A byte that is the same in every
    // key is skipped, and the table is only cleared and summed over lo..hi (every key's byte lies between the AND's and
    // the OR's).
    unsigned h[256];
    for (unsigned d = 0; d < 8; d++) {
        unsigned lo = (uint8_t)(all >> (8 * d)), hi = (uint8_t)(any >> (8 * d)), sum = 0;
        if (lo == hi) continue;
        memset(h + lo, 0, (hi - lo + 1) * sizeof *h);
        for (size_t i = 0; i < n; i++) h[BYTE(a[i], d)]++;
        for (unsigned v = lo; v <= hi; v++) {
            unsigned c = h[v];
            h[v] = sum, sum += c;
        }
        for (size_t i = 0; i < n; i++) b[h[BYTE(a[i], d)]++] = a[i];
        struct kp *t = a;
        a = b, b = t;
    }
    for (size_t i = 0; i < n; i++) first[i] = a[i].item;
}

static const struct { struct site *call, *loop, *final; } SORT[3] = {
    {&S_dirt_call, &S_dirt_loop, &S_dirt_final}, {&S_cloth_call, &S_cloth_loop, &S_cloth_final}, {&S_veg_call, &S_veg_loop, &S_veg_final}};

// 1 the loader's hook is there (a jmp where the game has push r15), 0 the game's own sort, -1 neither (site() said so)
static int loaders(struct site *s) { return *(const uint8_t *)s->at == 0xE9 ? 1 : site(s) ? 0 : -1; }

// 1: our three in and the loader's two; 2: some of it; 0: none of ours
int sort_install(void) {
    static const uint8_t nop5[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};
    if (g_fls == FLS_OUT_OF_INDEXES) g_fls = FlsAlloc(copy_free);
    const char *now[3];
    int in = 0;
    for (int i = 0; i < 3; i++) {
        uint8_t *c = site(SORT[i].call);
        now[i] = "the game's (its code differs, see above)";
        if (!c || !site(SORT[i].loop) || !site(SORT[i].final)) continue;
        call_to(c + 0x4D, (void *)sort_list);   // first: alone, the game's final pass finds the range in order
        poke(c + 0x58, nop5, 5);
        now[i] = "replaced", in++;
    }
    int w = loaders(&S_w_entry), r = loaders(&S_r_entry);
    static const char *const by[3] = {"neither the game's nor the loader's code", "the game's own sort (the loader's fast sort is off)",
                                      "the loader's own fast sort"};
    say("render-list sorts (key extraction + radix sort): decal dirt %s, cloth %s, campaign vegetation %s; soldiers: %s; rigid parts: %s",
        now[0], now[1], now[2], by[w + 1], by[r + 1]);
    return in == 3 && w == 1 && r == 1 ? 1 : in ? 2 : 0;
}
