// The game's renderer for the D3D parts (see gfx.h).
//
// In the game (the same code in both builds; notes/renderer.md):
// - One global holds the renderer object. Its fields: ID3D11Device +10Ch, the game's IDXGISwapChain +110h, the context
//   object at +1A4h (D3D's context at its +8), the game window +1DDCh. They are 0 before the first device and after
//   the renderer's shutdown; every size or mode change is a shutdown and a new device.
// - The renderer's present method and the context object's four draw methods are referenced from their function
//   tables only (no direct call, jump or other pointer in the whole .text), so an entry of those tables carries every
//   call. The tables' addresses are taken from the two constructors that store them.
// - The renderer's shutdown is entered only through a 5-byte thunk (jmp shutdown), which is what the table holds and
//   what the renderer's own teardown calls.
//@ gfx_e_present 0x1768870 0xE1    the engine's present: mov ecx,[the renderer global] at +0xD; call [table+140h] at +0xB2
//@ gfx_r_table   0x1798AB2 0x28    the renderer's constructor: mov dword ptr [ebx], <its function table> at +0xD
//@ gfx_c_table   0x1798920 0x21    the context object's constructor: mov dword ptr [esi], <its function table> at +0xE
//@ gfx_r_present 0x17A6B00 0x1D3   the renderer's present (table +140h): Present of this+114h at +0x15A, of this+110h at +0x182
//@ gfx_r_gone    0x17A3410 0x49    the thunk jmp shutdown (table +7Ch and +90h), the padding and the helper behind it
//@ gfx_c_draw    0x179AEB0 0x84    the context object's draw methods (table +84h .. +90h), each: D3D's call on [this+8], then inc [this+1260h]
//@ gfx_c_drawi   0x179AF70 0x88
//@ gfx_c_drawii  0x179B030 0x93
//@ gfx_c_drawn   0x179B100 0x83
#include "gfx.h"
#include "gfx.sites.h"

static uint8_t **g_renderer;         // the game's global
static void **g_slot[GFX_METHODS];   // each method's entry in its table
static uint8_t *g_fn[GFX_METHODS];   // the game's own methods
static void (*g_gone[8])(void);
void *g_gfx_shutdown;                // the game's shutdown (not static: the stub's assembly names it)

uint8_t *gfx_renderer(void) {
    uint8_t *r = g_renderer ? *g_renderer : NULL;
    return r && *(void **)(r + 0x10C) ? r : NULL;
}
uint8_t *gfx_ctx(void) {
    uint8_t *r = gfx_renderer();
    return r ? r + 0x1A4 : NULL;
}
ID3D11Device *gfx_device(void) {
    uint8_t *r = gfx_renderer();
    return r ? *(ID3D11Device **)(r + 0x10C) : NULL;
}
ID3D11DeviceContext *gfx_context(void) {
    uint8_t *r = gfx_renderer();
    if (!r) return NULL;
    ID3D11DeviceContext *c = *(ID3D11DeviceContext **)(r + 0x1A4 + 8);
    // still empty when the game makes its swap chain, where the add-on starts (7.7 crashed there): D3D's own, the same object
    if (!c) ID3D11Device_GetImmediateContext(*(ID3D11Device **)(r + 0x10C), &c), ID3D11DeviceContext_Release(c);
    return c;
}
IDXGISwapChain *gfx_swapchain(void) {
    uint8_t *r = gfx_renderer();
    return r ? *(IDXGISwapChain **)(r + 0x110) : NULL;
}
HWND gfx_window(void) {
    uint8_t *r = gfx_renderer();
    return r ? *(HWND *)(r + 0x1DDC) : NULL;
}

uint8_t *gfx_method(enum gfx_method m) { return g_fn[m]; }

void *gfx_wrap(enum gfx_method m, const void *wrapper) {
    if (!g_slot[m]) return NULL;
    void *next = *g_slot[m];
    poke(g_slot[m], &wrapper, sizeof wrapper);
    return next;
}

int gfx_on_device_gone(void (*f)(void)) {
    for (int i = 0; g_gfx_shutdown && i < 8; i++)
        if (!g_gone[i]) return g_gone[i] = f, 1;
    return 0;
}
__attribute__((used)) static void gone(void) {
    for (int i = 0; i < 8 && g_gone[i]; i++) g_gone[i]();
}
// In place of the thunk's jump: the listeners first (every register and flag kept: ecx is the renderer), then the game's shutdown.
__attribute__((naked)) static void gone_stub(void) {
    __asm__("pushal\n pushfl\n call _gone\n popfl\n popal\n jmp *_g_gfx_shutdown\n");
}

int gfx_install(void) {
    static struct site *const fn[GFX_METHODS] = {&S_gfx_r_present, &S_gfx_c_draw, &S_gfx_c_drawi, &S_gfx_c_drawii, &S_gfx_c_drawn};
    static const uint16_t slot[GFX_METHODS] = {0x140, 0x84, 0x88, 0x8C, 0x90};
    uint8_t *present = site(&S_gfx_e_present), *rt = site(&S_gfx_r_table), *ct = site(&S_gfx_c_table), *thunk = site(&S_gfx_r_gone), *f[GFX_METHODS];
    for (int i = 0; i < GFX_METHODS; i++)
        if (!(f[i] = site(fn[i]))) present = NULL;   // every site is asked: each that differs gets its log line
    if (!present || !rt || !ct || !thunk) return 0;
    void **rtable = *(void ***)(rt + 0xF), **ctable = *(void ***)(ct + 0x10);
    for (int i = 0; i < GFX_METHODS; i++)
        if ((i ? ctable : rtable)[slot[i] / 4] != f[i]) return say("the renderer's function tables are not the known ones - the D3D parts stay off"), 0;
    if (rtable[0x7C / 4] != thunk || rtable[0x90 / 4] != thunk) return say("the renderer's shutdown is not where it is known to be - the D3D parts stay off"), 0;
    for (int i = 0; i < GFX_METHODS; i++) g_slot[i] = &(i ? ctable : rtable)[slot[i] / 4], g_fn[i] = f[i];
    g_renderer = *(uint8_t ***)(present + 0xF);
    g_gfx_shutdown = call_target(thunk);   // a jmp rel32 has its target where a call has it
    jump(thunk, gone_stub, 5);
    return 1;
}
