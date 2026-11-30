// The battle's unit cards are drawn from a cache. The game walks its whole UI tree every frame and builds every element
// again; the cards (the component cards_panel under battle_orders) are most of that. Here the game draws them into
// textures about 15 times a second and whenever mouse buttons or keys are used or the cursor is over them, and in the
// frames between two draws put the textures over the scene (0.83 ms a frame less in a 110 fps battle, measured in game).
//
// How the picture stays the game's. A draw of the cards leaves "what was there x k + a" on the target, cut off at 1
// (the cards' three blend states: over, multiply, additive); so do any number of them one after the other: the least of
// (target x K + A) and a limit C. While the game draws the panel its target is a half-float texture cleared to black, and
// every draw is made twice more, with the game's own states: into a half-float one cleared to white, and into one of
// the target's own kind cleared to white. The first two never cut off: they end as A and K + A. The third does what the
// game's target does, step for step: it ends as what the game leaves on white, which is the limit where there is one.
// Showing them is target x (white - black) + black, then the least of that and the third: the game's own result for
// whatever is behind, colour and alpha, but for the rounding (the game rounds to 8 bits after every draw).
// A draw that is not of that kind (blending that reads the target or is not a sum, a depth or stencil test, a scissor
// rectangle, a target or viewport of its own, a draw past the game's draw methods) ends it on the spot: what was drawn so far
// is put on the game's target, the rest is drawn the game's way, and so is the panel from then on.
//
// In the game (both builds; notes/uicache.md has how each was read):
// - TWUI::Component::Draw (thiscall: DrawDetails *, time, bool, bool; ret 10h; al = 1) is the one draw function of every
//   UI component, in the vtable slot 1 of its two classes, called through that slot only. Its first instruction (sub
//   esp, 0CCh: 6 bytes, no relative operand) is the jump to draw_stub, which passes every component but the cards on
//   untouched. A component: name +7Ch (the game's string: length, capacity, text), parent +88h, position +A0h (the
//   root's units), visible +F1h; Width() / Height() are the game's.
// - DrawDetails +0 is the sprite batch the component draws with. The batch gathers quads and sends them to D3D only
//   when the next quad has another state (its "set technique", vtable slot 8, calls the flush on itself). So at the
//   panel's two edges the batch is flushed with the game's own function: before, or the quads of the component before
//   it land in the cache; after, or the panel's last quads land on the screen.
// - The flush draws through the game's device context object (the renderer global's method A0h gives it; D3D's context
//   at +8) with two calls of its DrawIndexed method (its table +88h). Other code inside the cards draws through that
//   table too (in game, 2026-11-28: one draw more than the batch's in the first frame). While the panel is redrawn the four
//   entries are this file's (the_draws), before and after they are what they were (the game's, or another wrapper's):
//   every draw of the panel comes here. Nothing of d3d11.dll or of D3D's context is changed: other mods' hooks there
//   keep working whenever they are put on (the 4K UI mod asks for d3d11's untouched first bytes). The context object
//   counts its draws (+1260h, in each of its four draw methods), and also its copies (CopyResource, CopySubresourceRegion:
//   two methods the game calls directly, never through the table) and its clear (table +A4h); nothing else of the back
//   end changes that count, and nothing calls the four draw methods but through the table (both: scans of the file). The
//   copies come here too (a jump at their start, passed on at once unless a panel is redrawn): one into the game's
//   target cannot be cached, another (a texture the cards draw with, filled: in game, 2026-11-29) is the game's to make.
//   So a count of the panel that did not come here is a clear.
// - Component::Draw keeps its clip rectangles in globals without a lock, and the batch its quads: the UI is drawn by
//   one thread at a time, which is all the state below needs.
//@ uic_draw       0x13A2670 0x862   Component::Draw, whole: clip rectangle +0x5E (x, y, w, h; the root's Draw sets 0, 0, its size), clip stack count +0x2D9, stack +0x2E0
//@ uic_width      0x13BBD60 0x26    thiscall () -> float in st0: [[this+B4h]+28h]
//@ uic_height     0x13A6EC0 0x26    the same, +2Ch
//@ uic_technique  0x174D1E0 0x30    the batch's vtable slot 8, thiscall (technique): cmp edi,[esi+40h]; je; mov ecx,esi; call flush at +0x19
//@ uic_flush      0x17684D0 0x1DF   thiscall (): mov ecx,[renderer] +0x30; call [eax+A0h]; ...; mov ecx,ebp; call [edx+88h] at +0x179 and +0x1C8 (6 bytes each, edx = the context object's vtable)
//@ uic_ctx_draw   0x179AEB0 0x84    the context object's four draw methods, each: D3D's call on [this+8], then inc [this+1260h]
//@ uic_ctx_drawi  0x179AF70 0x88    DrawIndexed: thiscall (indices, start, base vertex, vertices), ret 10h
//@ uic_ctx_drawii 0x179B030 0x93
//@ uic_ctx_drawn  0x179B100 0x83
//@ uic_ctx_clear  0x179E890 0xB5    the context object's clear (table +A4h): what tells the D3D11 context object from the game's other renderer's
//@ uic_ctx_copy   0x179AC00 0x2F    its CopyResource: thiscall (D3D's dst, src), ret 8; push esi; mov esi,ecx; mov ecx,imm32 (8 bytes), then D3D's call on [this+8] and inc [this+1260h]
//@ uic_ctx_copyr  0x179AC70 0x47    its CopySubresourceRegion: thiscall (D3D's 8 arguments), ret 20h; the same first 8 bytes
#define COBJMACROS
#include "base.h"
#include "uicache.sites.h"
#include "uicache.bc.h"
#include <d3d11.h>
#include <stddef.h>

// shortcut: MARGIN is all the room the cards get outside the panel's own rectangle (they reach 7 units out in the
// battle's layout, measured in game); what is drawn further out is cut off - take the children's rectangles if it shows
enum { C_NAME = 0x7C, C_PARENT = 0x88, C_POS = 0xA0, C_VISIBLE = 0xF1, DETAILS = 0x3C, CTX_D3D = 8, CTX_DRAWS = 0x1260,
       INTERVAL = 66, MARGIN = 48 };
#define REL(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)
#define SLOT(m) (offsetof(ID3D11DeviceContextVtbl, m) / sizeof(void *))
#define DRAWS(ctx) (*(unsigned *)((uint8_t *)(ctx) + CTX_DRAWS))

typedef struct { int len, cap; const char *text; } name_t;   // the game's string
typedef unsigned(__thiscall *draw_fn)(void *self, uint8_t *details, unsigned time, unsigned top, unsigned focus);
typedef void(STDMETHODCALLTYPE *set_rt_fn)(ID3D11DeviceContext *, UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
typedef void(STDMETHODCALLTYPE *set_vp_fn)(ID3D11DeviceContext *, UINT, const D3D11_VIEWPORT *);
typedef void(STDMETHODCALLTYPE *get_vp_fn)(ID3D11DeviceContext *, UINT *, D3D11_VIEWPORT *);
typedef struct { ID3D11RenderTargetView *rt; ID3D11DepthStencilView *ds; D3D11_VIEWPORT vp[16]; UINT nvp; } bound_t;
typedef struct { uint8_t details[DETAILS]; unsigned top, focus; float rect[4], root[2]; D3D11_VIEWPORT vp; } key_t;

// The DLSS add-on (the old D3D code in this DLL, heapfix/fgb_motion_api.h) keeps hooks in the context's vtable and
// remembers the target and the viewports the game set through them. This gives d3d11's own function behind such a hook
// (NULL: the slot is not the add-on's): what the cache sets for itself and puts back goes there, so the add-on sees the
// game's calls only.
void *__cdecl fgb_d3d11_original(unsigned slot);

__attribute__((used)) static draw_fn g_draw;    // the game's Component::Draw (its first instruction, then the rest)
__attribute__((used)) static void *g_panel;     // the battle's cards_panel as last seen
__attribute__((used)) static int g_red;         // the game is drawing the panel into the textures
static void(__thiscall *g_flush)(void *batch);
static float(__thiscall *g_width)(void *component), (__thiscall *g_height)(void *component);
static void *g_technique, *g_ctx_clear;         // what a sprite batch has in vtable slot 8, the D3D11 context object at +A4h
static void ***g_renderer;                      // the game's renderer (the global that holds it)
static const float *g_clip, *const *g_clip_stack;
static const unsigned *g_clips;

static struct {
    ID3D11DeviceContext *ctx;                   // D3D's context the objects below were made for (they hold its device)
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps, *ps_limit;
    ID3D11BlendState *blend, *least;
    ID3D11DepthStencilState *depth;
    ID3D11RasterizerState *raster;
    ID3D11Texture2D *tex[3];                    // the panel drawn over black, over white (half floats), over white (the target's kind)
    ID3D11RenderTargetView *rtv[3];
    ID3D11ShaderResourceView *srv[3];
    unsigned tw, th;                            // the textures' size
    DXGI_FORMAT kind;                           // the third one's format
    int x, y;                                   // where their corner is on the target
    set_rt_fn set_rt;                           // d3d11's own, behind the add-on's hooks
    set_vp_fn set_vp;
    get_vp_fn get_vp;
    key_t key;                                  // what the textures were drawn for
    int valid, off;                             // off: the cards are drawn the game's way from now on
    DWORD drawn, used;                          // GetTickCount of the last redraw, of the last frame the cards came here
} g;
static struct {                                 // while the game draws the panel into the textures
    ID3D11DeviceContext *c;
    void *ctx;                                  // the game's context object
    bound_t was;                                // the game's target and viewports
    D3D11_VIEWPORT mine;                        // its viewport moved by the textures' corner
    unsigned draws, n;                          // the context object's count at the start, the draws that came through here
    void **table, *next[4];                     // its four draw entries (+84h..+90h) and what they held before
    ID3D11Resource *target;                     // the game's target's texture (held by the game: compared, not used)
} R;
typedef void(__thiscall *copy_fn)(void *ctx, ID3D11Resource *dst, ID3D11Resource *src);
typedef void(__thiscall *copyr_fn)(void *ctx, ID3D11Resource *dst, UINT sub, UINT x, UINT y, UINT z, ID3D11Resource *src, UINT src_sub, const D3D11_BOX *box);
static copy_fn g_copy;                          // the game's two copy methods (their first 8 bytes, then the rest)
static copyr_fn g_copyr;
static void *const the_draws[4];                // what those entries hold while the panel is redrawn
static const uint8_t *g_batch_draws[2];         // where the flush's two draws return to: what is not the sprite batch's is logged

static void drop(void) {   // everything made on the device is let go
    for (int i = 0; i < 3; i++) { REL(g.srv[i]); REL(g.rtv[i]); REL(g.tex[i]); }
    REL(g.vs); REL(g.ps); REL(g.ps_limit); REL(g.blend); REL(g.least); REL(g.depth); REL(g.raster);
    g.ctx = NULL;
    g.tw = g.th = g.valid = 0;
}

static void *own(ID3D11DeviceContext *c, unsigned slot) {
    void *f = fgb_d3d11_original(slot);
    return f ? f : (*(void ***)c)[slot];
}

// The cache's own shaders and states on the game's device. 0: they cannot be made, nothing is cached.
static int ready(ID3D11DeviceContext *c) {
    if (g.ctx == c) return 1;
    drop();   // another device
    ID3D11Device *d = NULL;
    D3D11_BLEND_DESC b = {0}, m = {0};   // target x keep + add; the least of target and limit: colour and alpha
    b.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){TRUE, D3D11_BLEND_ONE, D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_SRC1_ALPHA,
                                                         D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
    m.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN,
                                                         D3D11_COLOR_WRITE_ENABLE_ALL};
    D3D11_DEPTH_STENCIL_DESC z = {0};
    D3D11_RASTERIZER_DESC r = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
    ID3D11DeviceContext_GetDevice(c, &d);
    if (d && SUCCEEDED(ID3D11Device_CreateVertexShader(d, uic_vs, sizeof uic_vs, NULL, &g.vs)) &&
        SUCCEEDED(ID3D11Device_CreatePixelShader(d, uic_ps, sizeof uic_ps, NULL, &g.ps)) &&
        SUCCEEDED(ID3D11Device_CreatePixelShader(d, uic_limit, sizeof uic_limit, NULL, &g.ps_limit)) && SUCCEEDED(ID3D11Device_CreateBlendState(d, &b, &g.blend)) &&
        SUCCEEDED(ID3D11Device_CreateBlendState(d, &m, &g.least)) && SUCCEEDED(ID3D11Device_CreateDepthStencilState(d, &z, &g.depth)) &&
        SUCCEEDED(ID3D11Device_CreateRasterizerState(d, &r, &g.raster))) {
        g.ctx = c;
        g.get_vp = (get_vp_fn)own(c, SLOT(RSGetViewports));
    } else {
        drop();
        g.off = 1;
        say("ui cache: its shaders and states cannot be made on this device - the unit cards are drawn the game's way");
    }
    REL(d);
    return g.ctx == c;
}

// The three textures, at least w x h: grown in steps of 64 and never shrunk. Two are half floats whatever the target
// is (nothing is cut off or rounded in them), the third is of the target's own kind (it rounds and cuts off as that does).
static int textures(ID3D11DeviceContext *c, unsigned w, unsigned h, DXGI_FORMAT kind) {
    if (g.tex[0] && g.tw >= w && g.th >= h && g.kind == kind) return 1;
    w = (w + 63) & ~63u, h = (h + 63) & ~63u;
    if (w < g.tw) w = g.tw;
    if (h < g.th) h = g.th;
    D3D11_TEXTURE2D_DESC t = {w, h, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ID3D11Device *d = NULL;
    int ok = 1;
    ID3D11DeviceContext_GetDevice(c, &d);
    for (int i = 0; i < 3; i++) {
        REL(g.srv[i]); REL(g.rtv[i]); REL(g.tex[i]);
        if (i == 2) t.Format = kind;
        ok = ok && SUCCEEDED(ID3D11Device_CreateTexture2D(d, &t, NULL, &g.tex[i])) &&
             SUCCEEDED(ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)g.tex[i], NULL, &g.rtv[i])) &&
             SUCCEEDED(ID3D11Device_CreateShaderResourceView(d, (ID3D11Resource *)g.tex[i], NULL, &g.srv[i]));
    }
    ID3D11Device_Release(d);
    g.valid = 0;
    g.tw = w, g.th = h, g.kind = kind;
    if (ok) say("ui cache: cards_panel gets two %ux%u half-float textures and one of the target's kind (%u MB)", w, h, (w * h * 5 + 131072) / 262144);
    else {
        drop();
        g.off = 1;
        say("ui cache: no video memory for three %ux%u textures - the unit cards are drawn the game's way", w, h);
    }
    return ok;
}

// What the game draws to now. 0: not one plain target with a viewport (the draw that shows the textures needs that).
static int bound(ID3D11DeviceContext *c, bound_t *b) {
    ID3D11RenderTargetView *rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {0};
    int one = 1;
    b->ds = NULL;
    b->nvp = 16;
    ID3D11DeviceContext_OMGetRenderTargets(c, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &b->ds);
    g.get_vp(c, &b->nvp, b->vp);
    for (int i = 1; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
        if (rt[i]) one = 0, ID3D11RenderTargetView_Release(rt[i]);
    b->rt = rt[0];
    return one && b->rt && b->nvp;
}

// The textures over the scene, on the target and at the place the game drew them for. Everything set for it is put
// back: the game keeps its own record of what is bound.
static void composite(ID3D11DeviceContext *c) {
    static const FLOAT one[4] = {1, 1, 1, 1};
    ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL; ID3D11GeometryShader *gs = NULL; ID3D11HullShader *hs = NULL; ID3D11DomainShader *ds = NULL;
    ID3D11InputLayout *il = NULL; ID3D11ShaderResourceView *tex[2] = {NULL, NULL}; ID3D11BlendState *bs = NULL;
    ID3D11DepthStencilState *zs = NULL; ID3D11RasterizerState *rs = NULL;
    D3D11_PRIMITIVE_TOPOLOGY topology; FLOAT factor[4]; UINT mask, ref, n = 16;
    D3D11_VIEWPORT vp[16], mine = {(FLOAT)g.x, (FLOAT)g.y, (FLOAT)g.tw, (FLOAT)g.th, 0, 1};
    ID3D11DeviceContext_VSGetShader(c, &vs, NULL, NULL);
    ID3D11DeviceContext_PSGetShader(c, &ps, NULL, NULL);
    ID3D11DeviceContext_GSGetShader(c, &gs, NULL, NULL);
    ID3D11DeviceContext_HSGetShader(c, &hs, NULL, NULL);
    ID3D11DeviceContext_DSGetShader(c, &ds, NULL, NULL);
    ID3D11DeviceContext_IAGetInputLayout(c, &il);
    ID3D11DeviceContext_IAGetPrimitiveTopology(c, &topology);
    ID3D11DeviceContext_PSGetShaderResources(c, 0, 2, tex);
    ID3D11DeviceContext_OMGetBlendState(c, &bs, factor, &mask);
    ID3D11DeviceContext_OMGetDepthStencilState(c, &zs, &ref);
    ID3D11DeviceContext_RSGetState(c, &rs);
    g.get_vp(c, &n, vp);

    ID3D11DeviceContext_IASetInputLayout(c, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(c, g.vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(c, g.ps, NULL, 0);
    if (gs) ID3D11DeviceContext_GSSetShader(c, NULL, NULL, 0);   // left over from the scene when no UI draw came before
    if (hs) ID3D11DeviceContext_HSSetShader(c, NULL, NULL, 0);
    if (ds) ID3D11DeviceContext_DSSetShader(c, NULL, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(c, 0, 2, g.srv);
    ID3D11DeviceContext_OMSetBlendState(c, g.blend, one, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(c, g.depth, 0);
    ID3D11DeviceContext_RSSetState(c, g.raster);
    g.set_vp(c, 1, &mine);
    ID3D11DeviceContext_Draw(c, 3, 0);
    ID3D11DeviceContext_PSSetShader(c, g.ps_limit, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(c, 0, 1, &g.srv[2]);
    ID3D11DeviceContext_OMSetBlendState(c, g.least, one, 0xFFFFFFFF);
    ID3D11DeviceContext_Draw(c, 3, 0);

    ID3D11DeviceContext_IASetInputLayout(c, il);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, topology);
    ID3D11DeviceContext_VSSetShader(c, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(c, ps, NULL, 0);
    if (gs) ID3D11DeviceContext_GSSetShader(c, gs, NULL, 0);
    if (hs) ID3D11DeviceContext_HSSetShader(c, hs, NULL, 0);
    if (ds) ID3D11DeviceContext_DSSetShader(c, ds, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(c, 0, 2, tex);
    ID3D11DeviceContext_OMSetBlendState(c, bs, factor, mask);
    ID3D11DeviceContext_OMSetDepthStencilState(c, zs, ref);
    ID3D11DeviceContext_RSSetState(c, rs);
    g.set_vp(c, n, vp);
    REL(vs); REL(ps); REL(gs); REL(hs); REL(ds); REL(il); REL(tex[0]); REL(tex[1]); REL(bs); REL(zs); REL(rs);
}

// The targets the limit holds for: they keep 0..1 and cut every draw's result off at 1. Others (a float target of an HDR
// mod) were never run through the cache: on them the game draws the panel.
static int keeps_0_to_1(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_UNORM;
}

// From here the game's draws go into the textures. Takes over what `was` holds. 0: not possible, it is drawn the game's way.
static int begin(ID3D11DeviceContext *c, void *ctx, const bound_t *was, const key_t *k) {
    static const FLOAT black[4] = {0, 0, 0, 0}, white[4] = {1, 1, 1, 1};
    ID3D11Resource *res = NULL;
    D3D11_RESOURCE_DIMENSION dim;
    D3D11_TEXTURE2D_DESC t = {0};
    D3D11_RENDER_TARGET_VIEW_DESC view;
    ID3D11RenderTargetView_GetDesc(was->rt, &view);
    ID3D11RenderTargetView_GetResource(was->rt, &res);
    ID3D11Resource_GetType(res, &dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) ID3D11Texture2D_GetDesc((ID3D11Texture2D *)res, &t);
    ID3D11Resource_Release(res);
    if (!keeps_0_to_1(view.Format) || t.SampleDesc.Count != 1) {
        g.off = 1;
        say("ui cache: the UI's target (format %u, %u samples) is not one the cards are cached for - they are drawn the game's way", view.Format, t.SampleDesc.Count);
        return 0;
    }
    // the panel's rectangle in the target's pixels (the root fills the viewport), MARGIN around it, cut to the target
    const D3D11_VIEWPORT *v = was->vp;
    float sx = v->Width / k->root[0], sy = v->Height / k->root[1];
    float x0 = v->TopLeftX + (k->rect[0] - MARGIN) * sx, y0 = v->TopLeftY + (k->rect[1] - MARGIN) * sy;
    float x1 = v->TopLeftX + (k->rect[0] + k->rect[2] + MARGIN) * sx, y1 = v->TopLeftY + (k->rect[1] + k->rect[3] + MARGIN) * sy;
    int x = x0 > 0 ? (int)x0 : 0, y = y0 > 0 ? (int)y0 : 0, xe = x1 < (float)t.Width ? (int)x1 + 1 : (int)t.Width, ye = y1 < (float)t.Height ? (int)y1 + 1 : (int)t.Height;
    if (!(k->root[0] > 0) || !(k->root[1] > 0) || xe <= x || ye <= y || !textures(c, (unsigned)(xe - x), (unsigned)(ye - y), view.Format)) return 0;
    g.set_rt = (set_rt_fn)own(c, SLOT(OMSetRenderTargets));
    g.set_vp = (set_vp_fn)own(c, SLOT(RSSetViewports));
    g.get_vp = (get_vp_fn)own(c, SLOT(RSGetViewports));
    g.x = x, g.y = y;
    R.c = c, R.ctx = ctx, R.was = *was, R.draws = DRAWS(ctx), R.n = 0;
    R.mine = *v;
    R.mine.TopLeftX -= (FLOAT)x, R.mine.TopLeftY -= (FLOAT)y;
    ID3D11DeviceContext_ClearRenderTargetView(c, g.rtv[0], black);
    ID3D11DeviceContext_ClearRenderTargetView(c, g.rtv[1], white);
    ID3D11DeviceContext_ClearRenderTargetView(c, g.rtv[2], white);
    g.set_rt(c, 1, &g.rtv[0], NULL);   // no depth buffer: it is another size, and a draw that tests depth is not cached
    g.set_vp(c, 1, &R.mine);
    ID3D11View_GetResource((ID3D11View *)was->rt, &R.target);
    ID3D11Resource_Release(R.target);
    R.table = *(void ***)ctx + 0x84 / 4;
    memcpy(R.next, R.table, sizeof R.next);
    poke(R.table, the_draws, sizeof the_draws);
    g_red = 1;
    return 1;
}

// The device gets the game's target and viewports again, the context object its draw entries.
static void end(void) {
    poke(R.table, R.next, sizeof R.next);
    g.set_rt(R.c, 1, &R.was.rt, R.was.ds);
    g.set_vp(R.c, R.was.nvp, R.was.vp);
    REL(R.was.rt); REL(R.was.ds);
    g_red = 0;
}

// The panel cannot be cached. What it has drawn so far goes on the game's target, where the game would have drawn it;
// what the game set for itself meanwhile stays; the rest of the panel, and the panel from now on, is drawn the game's way.
static void leave(const char *why) {
    ID3D11DeviceContext *c = R.c;
    ID3D11RenderTargetView *rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {0};
    ID3D11DepthStencilView *ds = NULL;
    D3D11_VIEWPORT vp[16];
    UINT n = 16;
    ID3D11DeviceContext_OMGetRenderTargets(c, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &ds);
    g.get_vp(c, &n, vp);
    end();
    composite(c);
    if (rt[0] != g.rtv[0]) g.set_rt(c, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, ds);
    if (n != 1 || memcmp(vp, &R.mine, sizeof *vp)) g.set_vp(c, n, vp);
    for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) REL(rt[i]);
    REL(ds);
    g.off = 1, g.valid = 0;
    say("ui cache: cards_panel is drawn the game's way from now on (%s)", why);
}

// 1 if what a draw with this blend state leaves is "what was there x k + a" (k and a not below 0), colour and alpha
// each from its own: a sum, whose factors do not read the target's alpha for the colour and do not square the target.
static int affine(const D3D11_RENDER_TARGET_BLEND_DESC *b) {
#define DA(f) ((f) == D3D11_BLEND_DEST_ALPHA || (f) == D3D11_BLEND_INV_DEST_ALPHA)
    return !b->BlendEnable ||
           (b->BlendOp == D3D11_BLEND_OP_ADD && b->BlendOpAlpha == D3D11_BLEND_OP_ADD && !DA(b->SrcBlend) && b->SrcBlend != D3D11_BLEND_SRC_ALPHA_SAT &&
            !DA(b->DestBlend) && b->DestBlend != D3D11_BLEND_SRC_ALPHA_SAT && b->DestBlend != D3D11_BLEND_DEST_COLOR && b->DestBlend != D3D11_BLEND_INV_DEST_COLOR &&
            !DA(b->DestBlendAlpha));
#undef DA
}

// Why the textures are no longer what the game draws to; NULL: they are.
static const char *moved(ID3D11DeviceContext *c) {
    ID3D11RenderTargetView *rt = NULL;
    D3D11_VIEWPORT v;
    UINT n = 1;
    ID3D11DeviceContext_OMGetRenderTargets(c, 1, &rt, NULL);
    g.get_vp(c, &n, &v);
    if (rt) ID3D11RenderTargetView_Release(rt);
    return rt != g.rtv[0] ? "a render target of its own" : n != 1 || memcmp(&v, &R.mine, sizeof v) ? "a viewport of its own" : NULL;
}

// Why the draw the game is about to make cannot go into the textures; NULL: it can.
static const char *unfit(ID3D11DeviceContext *c) {
    ID3D11BlendState *b = NULL; ID3D11DepthStencilState *z = NULL; ID3D11RasterizerState *r = NULL;
    D3D11_BLEND_DESC blend = {0};   // without a state object D3D's defaults hold: no blending, a depth test, no scissor
    D3D11_DEPTH_STENCIL_DESC depth = {.DepthEnable = TRUE};
    D3D11_RASTERIZER_DESC raster = {0};
    FLOAT factor[4];
    UINT m;
    const char *why = moved(c);
    if (why) return why;
    ID3D11DeviceContext_OMGetBlendState(c, &b, factor, &m);
    ID3D11DeviceContext_OMGetDepthStencilState(c, &z, &m);
    ID3D11DeviceContext_RSGetState(c, &r);
    if (b) ID3D11BlendState_GetDesc(b, &blend);
    if (z) ID3D11DepthStencilState_GetDesc(z, &depth);
    if (r) ID3D11RasterizerState_GetDesc(r, &raster);
    REL(b); REL(z); REL(r);
    return !affine(&blend.RenderTarget[0]) ? "blending that reads the target" : depth.DepthEnable || depth.StencilEnable ? "a depth or stencil test" :
           raster.ScissorEnable ? "a scissor rectangle" : NULL;
}

// A draw of the panel that is not the sprite batch's: which code made it, in the log once (up to 8 places).
static void note(const void *from, int m) {
    static const void *seen[8];
    static const char *const name[] = {"Draw", "DrawIndexed", "DrawIndexedInstanced", "DrawInstanced", "CopyResource", "CopySubresourceRegion"};
    unsigned i = 0;
    HMODULE mod = NULL;
    while (i < 8 && seen[i] && seen[i] != from) i++;
    if (i == 8 || seen[i]) return;
    seen[i] = from;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, from, &mod);
    if (mod == (HMODULE)g_game) say("ui cache: cards_panel has a %s that is not the sprite batch's, from the game's code at +0x%X", name[m], (unsigned)((const uint8_t *)from - g_game));
    else say("ui cache: cards_panel has a %s that is not the sprite batch's, from %p (not the game's code)", name[m], from);
}

// 1: the draw about to be made is the panel's and goes into the textures; else it goes on as the game's.
static int in_panel(void *ctx, int m, const void *from) {
    if (!g_red || ctx != R.ctx) return 0;
    if (from != g_batch_draws[0] && from != g_batch_draws[1]) note(from, m);
    const char *why = unfit(R.c);
    if (why) leave(why);
    return g_red;
}

static void again(int m, const unsigned *a) {   // the draw just made into the black texture, into the two white ones
    for (int i = 1; i < 3; i++) {
        g.set_rt(R.c, 1, &g.rtv[i], NULL);
        if (m == 0) ID3D11DeviceContext_Draw(R.c, a[0], a[1]);
        else if (m == 1) ID3D11DeviceContext_DrawIndexed(R.c, a[0], a[1], (INT)a[2]);
        else if (m == 2) ID3D11DeviceContext_DrawIndexedInstanced(R.c, a[0], a[1], a[2], (INT)a[3], 0);
        else ID3D11DeviceContext_DrawInstanced(R.c, a[0], a[1], a[2], a[3]);
    }
    g.set_rt(R.c, 1, &g.rtv[0], NULL);
}

// The context object's four draw methods while the panel is redrawn (arguments: gfx.h): each draw is checked first,
// then made by what the entry held before (the game's method, or another wrapper), then made twice more by D3D.
#define PANEL_DRAW(fn, m, params, args, ...)                                                               \
    static void __thiscall fn params {                                                                     \
        DWORD err = GetLastError();                                                                         \
        int mine = in_panel(ctx, m, __builtin_return_address(0));                                           \
        unsigned before = DRAWS(ctx), a[] = {__VA_ARGS__};                                                  \
        SetLastError(err);                                                                                  \
        ((void(__thiscall *) params)R.next[m]) args;                                                        \
        if (mine && g_red && DRAWS(ctx) != before) /* not counted: the game's own switch, nothing was drawn */ \
            err = GetLastError(), R.n++, again(m, a), SetLastError(err);                                    \
    }
PANEL_DRAW(panel_draw, 0, (void *ctx, unsigned v, unsigned s), (ctx, v, s), v, s)
PANEL_DRAW(panel_drawi, 1, (void *ctx, unsigned n, unsigned s, int b, unsigned v), (ctx, n, s, b, v), n, s, (unsigned)b)
PANEL_DRAW(panel_drawii, 2, (void *ctx, unsigned n, unsigned k, unsigned s, int b, unsigned v), (ctx, n, k, s, b, v), n, k, s, (unsigned)b)
PANEL_DRAW(panel_drawn, 3, (void *ctx, unsigned v, unsigned k, unsigned s, unsigned i), (ctx, v, k, s, i), v, k, s, i)
static void *const the_draws[4] = {(void *)panel_draw, (void *)panel_drawi, (void *)panel_drawii, (void *)panel_drawn};

// The game's two copy methods: passed on at once unless a panel is redrawn. Then a copy into the game's target ends the
// cache (it would land on the screen, not in the textures); any other is made as the game makes it and counted.
static int copy_in(void *ctx, ID3D11Resource *dst, int m, const void *from) {
    if (ctx != R.ctx) return 0;
    note(from, m);
    if (dst == R.target) leave("a copy into the target");
    return g_red;
}
static void __thiscall panel_copy(void *ctx, ID3D11Resource *dst, ID3D11Resource *src) {
    if (!g_red) { g_copy(ctx, dst, src); return; }
    DWORD err = GetLastError();
    int mine = copy_in(ctx, dst, 4, __builtin_return_address(0));
    unsigned before = DRAWS(ctx);
    SetLastError(err);
    g_copy(ctx, dst, src);
    if (mine && g_red && DRAWS(ctx) != before) R.n++;
}
static void __thiscall panel_copyr(void *ctx, ID3D11Resource *dst, UINT sub, UINT x, UINT y, UINT z, ID3D11Resource *src, UINT src_sub, const D3D11_BOX *box) {
    if (!g_red) { g_copyr(ctx, dst, sub, x, y, z, src, src_sub, box); return; }
    DWORD err = GetLastError();
    int mine = copy_in(ctx, dst, 5, __builtin_return_address(0));
    unsigned before = DRAWS(ctx);
    SetLastError(err);
    g_copyr(ctx, dst, sub, x, y, z, src, src_sub, box);
    if (mine && g_red && DRAWS(ctx) != before) R.n++;
}

// For 250 ms after a mouse button or a key that can change the cards goes down or comes up. Held, it does not count
// (a button held to turn the camera kept the cards redrawn: 620 of 877 frames in game), nor do the camera's keys (W A S
// D Q E Z X, the arrows, the number pad), the modifiers alone, the mouse moving or its wheel. The keys are only looked
// at when Windows has seen input: none goes down or up without.
static int input(DWORD now) {
    static const uint8_t keys[] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2, VK_BACK, VK_TAB, VK_RETURN, VK_ESCAPE, VK_SPACE,
                                   VK_PRIOR, VK_NEXT, VK_END, VK_HOME, VK_INSERT, VK_DELETE, '0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
                                   'B', 'C', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'R', 'T', 'U', 'V', 'Y',
                                   VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12};
    static uint8_t was[sizeof keys], live;
    static DWORD seen, at;
    LASTINPUTINFO li = {sizeof li, 0};
    GetLastInputInfo(&li);
    if (li.dwTime != seen)
        for (unsigned i = 0; i < sizeof keys; i++) {
            uint8_t down = GetAsyncKeyState(keys[i]) < 0;
            if (down != was[i]) was[i] = down, live = 1, at = now;
        }
    seen = li.dwTime;
    if (now - at >= 250) live = 0;
    return live;
}

// The cursor over the panel (its rectangle in the root's units, the window taken as the whole root), 16 px around.
static int hover(const key_t *k) {
    POINT p;
    RECT r;
    HWND w = GetForegroundWindow();
    if (!w || !GetCursorPos(&p) || !GetClientRect(w, &r) || r.right <= 0 || r.bottom <= 0 || !ScreenToClient(w, &p)) return 0;
    float x = (float)p.x * k->root[0] / (float)r.right, y = (float)p.y * k->root[1] / (float)r.bottom, m = 16 * k->root[0] / (float)r.right;
    return x >= k->rect[0] - m && y >= k->rect[1] - m && x <= k->rect[0] + k->rect[2] + m && y <= k->rect[1] + k->rect[3] + m;
}

static int named(const uint8_t *component, const char *name, int len) {
    const name_t *n = (const name_t *)(component + C_NAME);
    return n->len == len && !memcmp(n->text, name, (size_t)len);
}
static int is_cards(const uint8_t *p) {   // the battle's: the campaign's unit cards are another layout, never run through the cache
    if (!named(p, "cards_panel", 11)) return 0;
    for (int i = 0; i < 12 && (p = *(const uint8_t *const *)(p + C_PARENT)) != NULL; i++)
        if (named(p, "battle_orders", 13)) return 1;
    return 0;
}

// The game's context object when it is the D3D11 one (the game has a second renderer class), else NULL. Told by its
// clear method: the draw methods' entries of that table are wrapped by other parts of this DLL (gfx.c), the clear's not.
static void *context(void) {
    void **renderer = *g_renderer;
    void *ctx = renderer ? ((void *(__thiscall *)(void *))(*(void ***)renderer)[0xA0 / 4])(renderer) : NULL;
    return ctx && (*(void ***)ctx)[0xA4 / 4] == g_ctx_clear ? ctx : NULL;
}

// Component::Draw of the cards, of a root, or of a component whose name is as long as the cards' (from draw_stub).
__attribute__((used)) static unsigned __thiscall on_draw(void *self, uint8_t *details, unsigned time, unsigned top, unsigned focus) __asm__("uic_on_draw");
static unsigned __thiscall on_draw(void *self, uint8_t *details, unsigned time, unsigned top, unsigned focus) {
    uint8_t *p = self;
    void *batch = *(void **)details, *ctx;
    if (!is_cards(p)) {
        if (self == g_panel) g_panel = NULL;   // its memory is another component's now
        // a root, once a frame: no cards for a second (the battle is over, or they are hidden) - nothing is kept
        if (!*(void **)(p + C_PARENT) && g.ctx && GetTickCount() - g.used > 1000) drop();
        return g_draw(self, details, time, top, focus);
    }
    if (self != g_panel) g_panel = self, g.valid = 0;
    DWORD err = GetLastError(), now = GetTickCount();   // the game's last error stays the game's around everything done here
    ID3D11DeviceContext *c;
    if (g.off || !p[C_VISIBLE] || (*(void ***)batch)[8] != g_technique || !(ctx = context()) || !ready(c = *(ID3D11DeviceContext **)((uint8_t *)ctx + CTX_D3D))) {
        g.valid = 0;   // hidden, or not the game's D3D11 drawing: when it comes back it is drawn anew
        SetLastError(err);
        return g_draw(self, details, time, top, focus);
    }
    bound_t was;
    key_t k = {.top = top & 0xFF, .focus = focus & 0xFF};
    unsigned r = 1;
    g.used = now;
    int fit = bound(c, &was), keys = input(now), redraw = 0;
    memcpy(k.details, details, DETAILS);
    memset(k.details + 0x11, 0, 3), memset(k.details + 0x2E, 0, 2);   // not the struct's fields: whatever the stack held
    memcpy(k.rect, p + C_POS, 2 * sizeof(float));
    k.rect[2] = g_width(self), k.rect[3] = g_height(self);
    memcpy(k.root, (*g_clips ? *g_clip_stack : g_clip) + 2, sizeof k.root);   // the first rectangle clipped to is the root's
    k.vp = was.vp[0];
    g_flush(batch);   // the quads gathered before the panel: drawn now, where they belong
    if (fit && g.valid && !memcmp(&k, &g.key, sizeof k) && !keys && !hover(&k) && now - g.drawn < INTERVAL) composite(c);
    else {
        if (fit && (redraw = begin(c, ctx, &was, &k))) g.key = k, g.drawn = now;
        g.valid = 0;
        SetLastError(err);
        r = g_draw(self, details, time, top, focus);
        err = GetLastError();
        if (g_red) g_flush(batch);   // the panel's last quads: into the textures
        if (g_red) {
            const char *why = DRAWS(ctx) - R.draws != R.n ? "a clear, or another change of the game's draw count" : moved(c);
            if (why) leave(why);
            else end(), g.valid = 1, composite(c);
        }
    }
    if (!redraw) { REL(was.rt); REL(was.ds); }
    SetLastError(err);
    return r;
}
__attribute__((naked)) static void draw_stub(void) {   // at the start of Component::Draw: nothing is touched on the way to the game's
    __asm__("cmpl _g_panel, %ecx\n je uic_on_draw\n cmpl $11, 0x7c(%ecx)\n je uic_on_draw\n cmpl $0, 0x88(%ecx)\n je uic_on_draw\n jmp *_g_draw\n");
}

int uicache_install(void) {
    uint8_t *draw = site(&S_uic_draw), *flush = site(&S_uic_flush), *technique = site(&S_uic_technique), *width = site(&S_uic_width), *height = site(&S_uic_height);
    uint8_t *method[5] = {site(&S_uic_ctx_draw), site(&S_uic_ctx_drawi), site(&S_uic_ctx_drawii), site(&S_uic_ctx_drawn), site(&S_uic_ctx_clear)};
    uint8_t *copy = site(&S_uic_ctx_copy), *copyr = site(&S_uic_ctx_copyr), *first = stub(NULL, 11);
    if (!draw || !flush || !technique || !width || !height || !method[0] || !method[1] || !method[2] || !method[3] || !method[4] || !copy || !copyr || !first ||
        call_target(technique + 0x19) != flush) {
        say("battle UI cache NOT installed: the game's UI drawing is not the known code");
        return 0;
    }
    g_flush = (void *)flush, g_width = (void *)width, g_height = (void *)height, g_technique = technique, g_ctx_clear = method[4];
    g_clip = *(const float **)(draw + 0x5E), g_clips = *(const unsigned **)(draw + 0x2D9), g_clip_stack = *(const float *const **)(draw + 0x2E0);
    g_renderer = *(void ****)(flush + 0x30);
    memcpy(first, draw, 6);   // sub esp, 0CCh, then on into the game's function
    first[6] = 0xE9;
    int32_t rel = (int32_t)(draw + 6 - (first + 11));
    memcpy(first + 7, &rel, 4);
    g_draw = (draw_fn)(void *)first;
    g_batch_draws[0] = flush + 0x179 + 6, g_batch_draws[1] = flush + 0x1C8 + 6;
    if (!(g_copy = detour(copy, panel_copy, 8)) || !(g_copyr = detour(copyr, panel_copyr, 8))) {   // push esi; mov esi,ecx; mov ecx,imm32
        say("battle UI cache NOT installed: no room for its hooks");
        return 0;
    }
    jump(draw, draw_stub, 6);
    say("battle UI cache installed: the unit cards (cards_panel) are shown from a cache, redrawn about 15 times a second and on input");
    return 1;
}
