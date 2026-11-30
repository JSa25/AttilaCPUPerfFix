// The game's memory on mimalloc (on by default: the owner, 2026-11-29). Under Sol's loader every allocation of the game
// is one call into the C runtime heap of attila64.exe; here they are mimalloc's, which keeps a heap per thread.
//
// In the game: it allocates and frees through seven imported functions, each slot read by its PLT entry only: malloc,
// free, realloc, operator new / new[] / new(nothrow) and operator delete(nothrow). It has no calloc and no aligned or
// block-size function (CA::malloc_aligned is CA::custom_malloc and its own rounding). Its operator delete(void *) is its
// own (CA::custom_free: free); delete[] goes through libstdc++ to that operator delete, and so does every delete inside
// libstdc++ when the loader resolves libstdc++'s references to it to the game's (loader 1.3.20: the game's symbols come
// first). That is checked here on the running process; the part stays off when it is not so. The loader fills malloc,
// free and realloc with its shims over attila64.exe's C runtime heap before plugins load (shim_libc.c; 1.3.33 the same:
// tools/heap_loader.py); the operator new forms are libstdc++'s, which take the same heap.
// So all seven come here, and a block mimalloc did not make (the loader's, libstdc++'s, one made before this went in)
// goes back to the function its slot had: to the heap that made it.
//@ malloc_plt  0x409380 0x6    jmp [rip+slot]: malloc (also CA::custom_malloc's)
//@ free_plt    0x409CF0 0x6    free (also CA::custom_free's)
//@ realloc_plt 0x408930 0x6    realloc
//@ new_plt     0x409CE0 0x6    operator new(size_t)
//@ newa_plt    0x409E40 0x6    operator new[](size_t)
//@ newnt_plt   0x409AD0 0x6    operator new(size_t, nothrow_t const&)
//@ delnt_plt   0x40A2F0 0x6    operator delete(void *, nothrow_t const&): libstdc++'s is a jmp to free (its own slot)
//@ dela_plt    0x4096A0 0x6    operator delete[](void *): only read, to find where libstdc++'s operator delete goes
//@ opdelete    0x3587A40 0x29  the game's operator delete(void *): CA::custom_free(p)
//@ custom_free 0x525FD0 0x27   CA::custom_free: free@plt, then the game's own allocation callback if one is set
#include "parts.h"
#include "heap.sites.h"

void *mi_malloc(size_t n);   // mimalloc 3.5.3 (C:/Tools/mimalloc-3.5.3, src/static.c)
void *mi_realloc(void *p, size_t n);
void mi_free(void *p);
_Bool mi_is_in_heap_region(const void *p);
void mi_process_init(void);

enum { FREE, DELNT, REALLOC, NEW, NEWA, NEWNT, MALLOC, N };   // the order they are written in: the frees first
typedef GAME_CALL void *(*alloc_fn)(size_t);
typedef GAME_CALL void (*free_fn)(void *);
typedef GAME_CALL void *(*realloc_fn)(void *, size_t);
typedef GAME_CALL void *(*newnt_fn)(size_t, const void *);
static void *g_was[N];   // what each slot had

// mimalloc out of memory: the heap the game had (libstdc++'s operator new then throws std::bad_alloc, as before)
GAME_CALL static void *h_malloc(size_t n) { void *p = mi_malloc(n); return p ? p : ((alloc_fn)g_was[MALLOC])(n); }
GAME_CALL static void *h_new(size_t n) { void *p = mi_malloc(n); return p ? p : ((alloc_fn)g_was[NEW])(n); }
GAME_CALL static void *h_newa(size_t n) { void *p = mi_malloc(n); return p ? p : ((alloc_fn)g_was[NEWA])(n); }
GAME_CALL static void *h_newnt(size_t n, const void *tag) { void *p = mi_malloc(n); return p ? p : ((newnt_fn)g_was[NEWNT])(n, tag); }
GAME_CALL static void h_free(void *p) {   // also operator delete(nothrow): its second argument is not looked at
    if (mi_is_in_heap_region(p)) mi_free(p);
    else if (p) ((free_fn)g_was[FREE])(p);
}
GAME_CALL static void *h_realloc(void *p, size_t n) {
    if (!p) return h_malloc(n);
    if (!mi_is_in_heap_region(p)) return ((realloc_fn)g_was[REALLOC])(p, n);
    if (!n) return mi_free(p), NULL;   // as the C runtime and glibc do: freed, NULL
    return mi_realloc(p, n);
}

static void **slot_of(const uint8_t *jmp) {   // the slot a jmp [rip+disp32] reads
    int32_t d;
    memcpy(&d, jmp + 2, 4);
    return (void **)(jmp + 6 + d);
}

int heap_install(void) {
    static struct site *const plt[N] = {&S_free_plt, &S_delnt_plt, &S_realloc_plt, &S_new_plt, &S_newa_plt, &S_newnt_plt, &S_malloc_plt};
    static void *const to[N] = {(void *)h_free, (void *)h_free, (void *)h_realloc, (void *)h_new, (void *)h_newa, (void *)h_newnt, (void *)h_malloc};
    void **slot[N];
    uint8_t *dela = site(&S_dela_plt), *opdelete = site(&S_opdelete);
    if (!dela || !opdelete || !site(&S_custom_free)) return 0;
    for (int i = 0; i < N; i++) {
        uint8_t *e = site(plt[i]);
        if (!e) return 0;
        slot[i] = slot_of(e);
        if (!(g_was[i] = *slot[i]) || g_was[i] == e + 6) return say("memory allocator: the loader has not filled the game's slots - not installed"), 0;
    }
    // delete[] (and every delete inside libstdc++): libstdc++'s operator delete[] is a jmp to the PLT entry of operator
    // delete, whose slot must hold the game's operator delete (which frees through the free slot, so here)
    const uint8_t *libdel = *slot_of(dela), *pe = NULL;
    if (libdel && libdel != dela + 6 && libdel[0] == 0xE9) {
        int32_t d;
        memcpy(&d, libdel + 1, 4);
        pe = libdel + 5 + d;
    }
    if (!pe || pe[0] != 0xFF || pe[1] != 0x25 || *slot_of(pe) != opdelete)
        return say("memory allocator: libstdc++'s operator delete does not go to the game's - not installed (the game keeps the loader's heap)"), 0;
    mi_process_init();
    for (int i = 0; i < N; i++) poke(slot[i], &to[i], sizeof to[i]);   // malloc last: the frees know both heaps first
    say("memory allocator: the game's malloc, free, realloc, operator new and delete go to mimalloc (blocks of the loader's heap go back to it)");
    return 1;
}
