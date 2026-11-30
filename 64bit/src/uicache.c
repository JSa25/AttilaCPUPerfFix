// The battle's unit cards are drawn from a cache. The game walks its whole UI tree every frame and builds every element
// again; the cards (the component cards_panel under battle_orders) are most of that. Here the game draws them into
// textures about 15 times a second and whenever mouse buttons or keys are used or the cursor is over them, and in the
// frames between two draws the textures are put over the scene. The 32-bit rebuild's design
// (rewrite/enginefix32/src/uicache.c), on the 64-bit game and Sol's DirectX 11 back end.
//
// How the picture stays the game's. A draw of the cards leaves "what was there x k + a" on the target, cut off at 1;
// so does any number of them: the least of (target x K + A) and a limit C. While the game draws the panel its target is
// a half-float texture cleared to black, and every draw is made twice more with the game's own state: into a half-float
// one cleared to white, and into one of the target's own kind cleared to white. The first two never cut off: they end as
// A and K + A; the third does what the game's target does, step for step. Shown: target x (white - black) + black, then
// the least of that and the third: the game's result for whatever is behind, colour and alpha, but for the rounding.
// Viewports and scissor rectangles the game sets meanwhile are moved with the textures (they are in the target's pixels).
// Anything else (blending that reads the target or is not a sum, a depth or stencil test, a target of its own, a clear,
// a copy into or out of the target) ends it on the spot: what was drawn so far goes on the game's target, the rest is
// drawn the game's way, and so is the panel from then on.
//
// In the game (Feral's Linux build under Sol's loader; notes/uicache.md has how each was read):
// - TWUI::Component::Draw (rdi this, rsi DrawDetails, edx time, cl and r8b two bools; al = 1) is the one draw function of
//   every UI component: vtable slot 2 of its two classes, called through that slot only. Its first 5 bytes (push rbp;
//   push r15; push r14: no relative operand) go to a stub; draw_stub passes every component but the cards on untouched.
//   A component: name (CA::String: length +F8h, text +100h), parent +108h, position +128h (the root's units), visible
//   +199h; Width() / Height() are the game's. The panel's units are the root component's (TWUI::Component::m_Root, the
//   one IsShowing walks up to): its Width() x Height() fill the viewport. Not the UI's size the root's Draw clips to
//   ([UI] vtable +1E0h, index 0): with loader 1.3.39's interface zoom (4K laid out as 1080p) that one is the screen's
//   while the layout is half of it (the loader answers the laid-out size to other callers and forces
//   WS_ENGINE_IMP::get_ui_screen_scale, which divides the two, to 1); taken from it, the cards drew outside the textures.
// - DrawDetails (48h bytes) +0 is the sprite batch, a WS_SPRITE_IMP (its vtable +48h is fx_set, which flushes it with
//   pr_draw). The batch gathers quads and draws them only when the next quad has another effect: at the panel's two edges
//   it is flushed with the game's pr_draw. pr_draw draws at once, through the game's DEVICE_CONTEXT, whose table is Sol's
//   back end: each of its calls is a D3D call on the loader's context, which is gfx's object (gfx.h).
// - What that back end calls on its context (attila64.exe 1.3.33, every call site): of what can change the picture of
//   the panel's target, the four draws, OMSetRenderTargets, RSSetViewports, RSSetScissorRects, the copies (CopyResource,
//   CopySubresourceRegion, UpdateSubresource, ResolveSubresource) and OMGetRenderTargets, the first step of its one clear
//   function (whose ClearView goes to ID3D11DeviceContext1, past any wrapper): these twelve are wrapped here. The rest set
//   state or fill buffers and textures: the three draws of each draw share them. The cache's own calls go to the real
//   context: no wrapper sees them, so a part that wraps after this one (Flag Wave, the add-on) sees the game's only.
// - Component::Draw keeps its clip rectangles in globals without a lock, the batch its quads: the UI is drawn by one
//   thread at a time. The wrappers act only on the thread that draws the panel into the textures.
//@ uic_draw   0x2918F90 0x10A7  TWUI::Component::Draw, whole
//@ uic_root   0x2914B70 0x7     TWUI::Component::IsShowing: mov rcx, [rip + m_Root]
//@ uic_width  0x2916BD0 0x15    TWUI::Component::Width() -> xmm0: [[this+140h]+40h], 0 without a state
//@ uic_height 0x2916BF0 0x15    TWUI::Component::Height(): +44h
//@ uic_flush  0x30964D0 0x3CA   WARSCAPE::WS_SPRITE_IMP::pr_draw(), whole: the waiting quads to D3D now (DEVICE_CONTEXT +110h)
//@ uic_fx     0x3096ED0 0x98    WS_SPRITE_IMP::fx_set (the batch's vtable +48h): pr_draw on itself (+2Eh) when the effect changes
#include "gfx.h"
#include "uicache.sites.h"
#include "../../32bit/src/uicache.bc.h"   // the 32-bit cache's shaders, built there (bytecode is the same for both)

// shortcut: MARGIN is all the room the cards get outside the panel's own rectangle (they reach 7 units out in the
// battle's layout, measured in the 32-bit game); what is drawn further out is cut off - take the children's rectangles if it shows
enum { C_NAME = 0xF8, C_PARENT = 0x108, C_POS = 0x128, C_VISIBLE = 0x199, DETAILS = 0x48, FX_SLOT = 0x48 / 8, INTERVAL = 66, MARGIN = 48, NV = 16 };
#define REL(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)
#define FN(m) __typeof__(((ID3D11DeviceContextVtbl *)0)->m)

typedef GAME_CALL unsigned (*draw_fn)(void *self, uint8_t *details, unsigned time, unsigned b1, unsigned b2);
typedef GAME_CALL unsigned char (*flush_fn)(void *batch);
typedef GAME_CALL float (*size_fn)(void *component);
typedef struct { uint8_t details[DETAILS]; unsigned b1, b2; float rect[4], root[2]; D3D11_VIEWPORT vp; D3D11_RECT sc; } key_t;

__attribute__((used)) static draw_fn g_draw __asm__("uic_next");   // the game's Draw: its first 5 bytes, then the rest
__attribute__((used)) static void *g_panel __asm__("uic_panel");    // the battle's cards_panel as last seen
static flush_fn g_flush;
static size_fn g_width, g_height;
static void *g_fx;
static uint8_t *const *g_top;   // TWUI::Component::m_Root

static struct {
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps, *ps_limit;
    ID3D11BlendState *blend, *least;
    ID3D11DepthStencilState *depth;
    ID3D11RasterizerState *raster;
    ID3D11Texture2D *tex[3];   // the panel drawn over black, over white (half floats), over white (the target's kind)
    ID3D11RenderTargetView *rtv[3];
    ID3D11ShaderResourceView *srv[3];
    unsigned tw, th;           // the textures' size
    DXGI_FORMAT kind;          // the third one's format
    int x, y;                  // where their corner is on the target
    key_t key;                 // what the textures were drawn for
    int valid, off;            // off: the cards are drawn the game's way from now on
    DWORD drawn, used;         // GetTickCount of the last redraw, of the last time the cards came here
} g;
static struct {                // the game's target as it has it, read when the cards come here
    ID3D11DeviceContext *c;    // the real context: the cache's own calls
    ID3D11RenderTargetView *rt;
    ID3D11DepthStencilView *ds;
    D3D11_VIEWPORT vp[NV];     // its viewports and scissor rectangles, as the game set them (not moved)
    D3D11_RECT sc[NV];
    UINT nvp, nsc;
    ID3D11Resource *target;    // the target's texture (held by the game: compared, not used)
    DWORD tid;                 // the thread that draws the panel into the textures
} R;
static volatile int g_red;     // the game is drawing the panel into the textures

// One line a battle, after the cards' first 30 s: how many of their draws came from the cache (if the game's UI passes
// drew the cards twice a frame, every one would be a redraw and the cache slower than the game: not knowable offline)
static struct { DWORD since; unsigned shown, redrawn; int told; } S;
static void tally(DWORD now, int shown) {
    if (!S.since) S.since = now;
    shown ? S.shown++ : S.redrawn++;
    if (!S.told && now - S.since >= 30000)
        S.told = 1, say("ui cache: unit cards in their first 30 s: %u draws from the cache, %u redrawn", S.shown, S.redrawn);
}

static void drop(void) {   // everything made on the device is let go (also when the loader closes its device: gfx)
    for (int i = 0; i < 3; i++) { REL(g.srv[i]); REL(g.rtv[i]); REL(g.tex[i]); }
    REL(g.vs); REL(g.ps); REL(g.ps_limit); REL(g.blend); REL(g.least); REL(g.depth); REL(g.raster);
    g.tw = g.th = g.valid = 0;
    memset(&S, 0, sizeof S);   // the next battle gets its own line
}

// The cache's own shaders and states on the loader's device. 0: they cannot be made, nothing is cached.
static int ready(void) {
    if (g.vs) return 1;
    ID3D11Device *d = gfx_device();
    D3D11_BLEND_DESC b = {0}, m = {0};   // target x keep + add; the least of target and limit: colour and alpha
    b.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){TRUE, D3D11_BLEND_ONE, D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_SRC1_ALPHA,
                                                         D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
    m.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN,
                                                         D3D11_COLOR_WRITE_ENABLE_ALL};
    D3D11_DEPTH_STENCIL_DESC z = {0};
    D3D11_RASTERIZER_DESC r = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
    if (!d || FAILED(ID3D11Device_CreateVertexShader(d, uic_vs, sizeof uic_vs, NULL, &g.vs)) || FAILED(ID3D11Device_CreatePixelShader(d, uic_ps, sizeof uic_ps, NULL, &g.ps)) ||
        FAILED(ID3D11Device_CreatePixelShader(d, uic_limit, sizeof uic_limit, NULL, &g.ps_limit)) || FAILED(ID3D11Device_CreateBlendState(d, &b, &g.blend)) ||
        FAILED(ID3D11Device_CreateBlendState(d, &m, &g.least)) || FAILED(ID3D11Device_CreateDepthStencilState(d, &z, &g.depth)) ||
        FAILED(ID3D11Device_CreateRasterizerState(d, &r, &g.raster))) {
        drop();
        g.off = 1;
        say("ui cache: its shaders and states cannot be made on this device - the unit cards are drawn the game's way");
    }
    return g.vs != NULL;
}

// The three textures, at least w x h: grown in steps of 64 and never shrunk. Two are half floats whatever the target
// is (nothing is cut off or rounded in them), the third is of the target's own kind (it rounds and cuts off as that does).
static int textures(unsigned w, unsigned h, DXGI_FORMAT kind) {
    if (g.tex[0] && g.tw >= w && g.th >= h && g.kind == kind) return 1;
    w = (w + 63) & ~63u, h = (h + 63) & ~63u;
    if (w < g.tw) w = g.tw;
    if (h < g.th) h = g.th;
    D3D11_TEXTURE2D_DESC t = {w, h, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ID3D11Device *d = gfx_device();
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        REL(g.srv[i]); REL(g.rtv[i]); REL(g.tex[i]);
        if (i == 2) t.Format = kind;
        ok = ok && SUCCEEDED(ID3D11Device_CreateTexture2D(d, &t, NULL, &g.tex[i])) &&
             SUCCEEDED(ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)g.tex[i], NULL, &g.rtv[i])) &&
             SUCCEEDED(ID3D11Device_CreateShaderResourceView(d, (ID3D11Resource *)g.tex[i], NULL, &g.srv[i]));
    }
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

// What the game draws to now, into R. 0: not one plain target with a viewport (the draw that shows the textures needs that).
static int bound(void) {
    ID3D11RenderTargetView *rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {0};
    int one = 1;
    R.ds = NULL, R.nvp = R.nsc = NV;
    ID3D11DeviceContext_OMGetRenderTargets(R.c, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &R.ds);
    ID3D11DeviceContext_RSGetViewports(R.c, &R.nvp, R.vp);
    ID3D11DeviceContext_RSGetScissorRects(R.c, &R.nsc, R.sc);
    for (int i = 1; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
        if (rt[i]) one = 0, ID3D11RenderTargetView_Release(rt[i]);
    R.rt = rt[0];
    return one && R.rt && R.nvp;
}

// The textures over the scene, on the target and at the place the game drew them for. Everything set for it is put
// back: the game and the loader keep their own record of what is bound.
static void composite(void) {
    static const FLOAT one[4] = {1, 1, 1, 1};
    ID3D11DeviceContext *c = R.c;
    ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL; ID3D11GeometryShader *gs = NULL; ID3D11HullShader *hs = NULL; ID3D11DomainShader *ds = NULL;
    ID3D11InputLayout *il = NULL; ID3D11ShaderResourceView *tex[2] = {NULL, NULL}; ID3D11BlendState *bs = NULL;
    ID3D11DepthStencilState *zs = NULL; ID3D11RasterizerState *rs = NULL;
    D3D11_PRIMITIVE_TOPOLOGY topology; FLOAT factor[4]; UINT mask, ref, n = NV;
    D3D11_VIEWPORT vp[NV], mine = {(FLOAT)g.x, (FLOAT)g.y, (FLOAT)g.tw, (FLOAT)g.th, 0, 1};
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
    ID3D11DeviceContext_RSGetViewports(c, &n, vp);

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
    ID3D11DeviceContext_RSSetState(c, g.raster);   // no scissor test: the game's rectangles stay bound as they are
    ID3D11DeviceContext_RSSetViewports(c, 1, &mine);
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
    ID3D11DeviceContext_RSSetViewports(c, n, vp);
    REL(vs); REL(ps); REL(gs); REL(hs); REL(ds); REL(il); REL(tex[0]); REL(tex[1]); REL(bs); REL(zs); REL(rs);
}

// The targets the limit holds for: they keep 0..1 and cut every draw's result off at 1. Others (a float target of an HDR
// mod) were never run through the cache: on them the game draws the panel.
static int keeps_0_to_1(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_UNORM;
}

// The game's viewports and scissor rectangles as they must be while the textures stand for its target: moved by their corner.
static const D3D11_VIEWPORT *moved_vp(D3D11_VIEWPORT *out, const D3D11_VIEWPORT *v, UINT n) {
    for (UINT i = 0; i < n; i++) out[i] = v[i], out[i].TopLeftX -= (FLOAT)g.x, out[i].TopLeftY -= (FLOAT)g.y;
    return out;
}
static const D3D11_RECT *moved_sc(D3D11_RECT *out, const D3D11_RECT *r, UINT n) {
    for (UINT i = 0; i < n; i++) out[i] = (D3D11_RECT){r[i].left - g.x, r[i].top - g.y, r[i].right - g.x, r[i].bottom - g.y};
    return out;
}

// From here the game's draws go into the textures (R holds what the game has bound). 0: not possible, it is drawn the game's way.
static int begin(const key_t *k) {
    static const FLOAT black[4] = {0, 0, 0, 0}, white[4] = {1, 1, 1, 1};
    ID3D11DeviceContext *c = R.c;
    D3D11_RESOURCE_DIMENSION dim;
    D3D11_TEXTURE2D_DESC t = {0};
    D3D11_RENDER_TARGET_VIEW_DESC view;
    D3D11_VIEWPORT v[NV];
    D3D11_RECT s[NV];
    ID3D11RenderTargetView_GetDesc(R.rt, &view);
    ID3D11RenderTargetView_GetResource(R.rt, &R.target);
    ID3D11Resource_GetType(R.target, &dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) ID3D11Texture2D_GetDesc((ID3D11Texture2D *)R.target, &t);
    ID3D11Resource_Release(R.target);
    if (!keeps_0_to_1(view.Format) || t.SampleDesc.Count != 1) {
        g.off = 1;
        say("ui cache: the UI's target (format %u, %u samples) is not one the cards are cached for - they are drawn the game's way", view.Format, t.SampleDesc.Count);
        return 0;
    }
    // the panel's rectangle in the target's pixels (the root fills the viewport), MARGIN around it, cut to the target
    float sx = R.vp[0].Width / k->root[0], sy = R.vp[0].Height / k->root[1];
    float x0 = R.vp[0].TopLeftX + (k->rect[0] - MARGIN) * sx, y0 = R.vp[0].TopLeftY + (k->rect[1] - MARGIN) * sy;
    float x1 = R.vp[0].TopLeftX + (k->rect[0] + k->rect[2] + MARGIN) * sx, y1 = R.vp[0].TopLeftY + (k->rect[1] + k->rect[3] + MARGIN) * sy;
    int x = x0 > 0 ? (int)x0 : 0, y = y0 > 0 ? (int)y0 : 0, xe = x1 < (float)t.Width ? (int)x1 + 1 : (int)t.Width, ye = y1 < (float)t.Height ? (int)y1 + 1 : (int)t.Height;
    if (!(k->root[0] > 0) || !(k->root[1] > 0) || xe <= x || ye <= y || !textures((unsigned)(xe - x), (unsigned)(ye - y), view.Format)) return 0;
    g.x = x, g.y = y;
    R.tid = GetCurrentThreadId();
    ID3D11DeviceContext_ClearRenderTargetView(c, g.rtv[0], black);
    ID3D11DeviceContext_ClearRenderTargetView(c, g.rtv[1], white);
    ID3D11DeviceContext_ClearRenderTargetView(c, g.rtv[2], white);
    ID3D11DeviceContext_OMSetRenderTargets(c, 1, &g.rtv[0], NULL);   // no depth buffer: it is another size, and a draw that tests depth is not cached
    ID3D11DeviceContext_RSSetViewports(c, R.nvp, moved_vp(v, R.vp, R.nvp));
    ID3D11DeviceContext_RSSetScissorRects(c, R.nsc, moved_sc(s, R.sc, R.nsc));
    g_red = 1;
    return 1;
}

// The device gets the game's target, viewports and scissor rectangles again (the ones it set last).
static void end(void) {
    ID3D11DeviceContext_OMSetRenderTargets(R.c, 1, &R.rt, R.ds);
    ID3D11DeviceContext_RSSetViewports(R.c, R.nvp, R.vp);
    ID3D11DeviceContext_RSSetScissorRects(R.c, R.nsc, R.sc);
    REL(R.rt); REL(R.ds);
    g_red = 0;
}

// The panel cannot be cached: what it has drawn so far goes on the game's target, where the game would have drawn it,
// before the game's call that ended it goes on; the rest of the panel, and the panel from now on, is drawn the game's way.
static void leave(const char *why) {
    end();
    composite();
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

// Why the draw the game is about to make cannot go into the textures; NULL: it can.
static const char *unfit(void) {
    ID3D11BlendState *b = NULL;
    ID3D11DepthStencilState *z = NULL;
    D3D11_BLEND_DESC blend = {0};   // without a state object D3D's defaults hold: no blending, a depth test
    D3D11_DEPTH_STENCIL_DESC depth = {.DepthEnable = TRUE};
    FLOAT factor[4];
    UINT m;
    ID3D11DeviceContext_OMGetBlendState(R.c, &b, factor, &m);
    ID3D11DeviceContext_OMGetDepthStencilState(R.c, &z, &m);
    if (b) ID3D11BlendState_GetDesc(b, &blend);
    if (z) ID3D11DepthStencilState_GetDesc(z, &depth);
    REL(b); REL(z);
    return !affine(&blend.RenderTarget[0]) ? "blending that reads the target" : depth.DepthEnable || depth.StencilEnable ? "a depth or stencil test" : NULL;
}

// ---- the loader's context while the panel is drawn into the textures (gfx_wrap: every call of the loader's comes here;
// on any other thread, and outside a redraw, each goes on untouched)
static int mine(void) { return g_red && GetCurrentThreadId() == R.tid; }
static void set_rt(int i) { ID3D11DeviceContext_OMSetRenderTargets(R.c, 1, &g.rtv[i], NULL); }

// A draw: checked first, then made by what was there before (the next wrapper, or the real context), then made twice
// more on the real context, into the two white textures.
#define DRAW(m, params, ...)                                                                    \
    static FN(m) n_##m;                                                                         \
    static void STDMETHODCALLTYPE w_##m params {                                                \
        int in = mine();                                                                        \
        const char *why = in ? unfit() : NULL;                                                  \
        if (why) leave(why);                                                                    \
        n_##m(c, __VA_ARGS__);                                                                  \
        if (in && g_red) {                                                                      \
            for (int i = 1; i < 3; i++) set_rt(i), R.c->lpVtbl->m(R.c, __VA_ARGS__);            \
            set_rt(0);                                                                          \
        }                                                                                       \
    }
DRAW(Draw, (ID3D11DeviceContext *c, UINT n, UINT s), n, s)
DRAW(DrawIndexed, (ID3D11DeviceContext *c, UINT n, UINT s, INT b), n, s, b)
DRAW(DrawIndexedInstanced, (ID3D11DeviceContext *c, UINT n, UINT k, UINT s, INT b, UINT i), n, k, s, b, i)
DRAW(DrawInstanced, (ID3D11DeviceContext *c, UINT n, UINT k, UINT s, UINT i), n, k, s, i)

// A copy into or out of the game's target would reach the screen, or read it without the panel's draws so far.
#define COPY(m, params, dst, src, ...)                                                          \
    static FN(m) n_##m;                                                                         \
    static void STDMETHODCALLTYPE w_##m params {                                                \
        if (mine() && (dst == R.target || src == R.target)) leave("a copy into or out of the target"); \
        n_##m(c, __VA_ARGS__);                                                                  \
    }
COPY(CopyResource, (ID3D11DeviceContext *c, ID3D11Resource *d, ID3D11Resource *s), d, s, d, s)
COPY(CopySubresourceRegion, (ID3D11DeviceContext *c, ID3D11Resource *d, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource *s, UINT ss, const D3D11_BOX *b), d, s, d, ds, x, y,
     z, s, ss, b)
COPY(UpdateSubresource, (ID3D11DeviceContext *c, ID3D11Resource *d, UINT ds, const D3D11_BOX *b, const void *p, UINT rp, UINT dp), d, NULL, d, ds, b, p, rp, dp)
COPY(ResolveSubresource, (ID3D11DeviceContext *c, ID3D11Resource *d, UINT ds, ID3D11Resource *s, UINT ss, DXGI_FORMAT f), d, s, d, ds, s, ss, f)

// A target of its own, and the loader's clear (it asks for its targets first): the game's way from here.
static FN(OMSetRenderTargets) n_OMSetRenderTargets;
static void STDMETHODCALLTYPE w_OMSetRenderTargets(ID3D11DeviceContext *c, UINT n, ID3D11RenderTargetView *const *v, ID3D11DepthStencilView *d) {
    if (mine()) leave("a render target of its own");
    n_OMSetRenderTargets(c, n, v, d);
}
static FN(OMGetRenderTargets) n_OMGetRenderTargets;
static void STDMETHODCALLTYPE w_OMGetRenderTargets(ID3D11DeviceContext *c, UINT n, ID3D11RenderTargetView **v, ID3D11DepthStencilView **d) {
    if (mine()) leave("a clear");
    n_OMGetRenderTargets(c, n, v, d);
}

// Viewports and scissor rectangles: kept as the game sets them, and set moved (more than NV is not a valid call: as it is).
static FN(RSSetViewports) n_RSSetViewports;
static void STDMETHODCALLTYPE w_RSSetViewports(ID3D11DeviceContext *c, UINT n, const D3D11_VIEWPORT *v) {
    D3D11_VIEWPORT m[NV];
    if (!mine() || n > NV) { n_RSSetViewports(c, n, v); return; }
    for (UINT i = 0; i < n; i++) R.vp[i] = v[i];
    R.nvp = n;
    n_RSSetViewports(c, n, moved_vp(m, v, n));
}
static FN(RSSetScissorRects) n_RSSetScissorRects;
static void STDMETHODCALLTYPE w_RSSetScissorRects(ID3D11DeviceContext *c, UINT n, const D3D11_RECT *r) {
    D3D11_RECT m[NV];
    if (!mine() || n > NV) { n_RSSetScissorRects(c, n, r); return; }
    for (UINT i = 0; i < n; i++) R.sc[i] = r[i];
    R.nsc = n;
    n_RSSetScissorRects(c, n, moved_sc(m, r, n));
}

// For 250 ms after a mouse button or a key that can change the cards goes down or comes up. Held, it does not count
// (a button held to turn the camera kept the cards redrawn: 620 of 877 frames in the 32-bit game), nor do the camera's
// keys (W A S D Q E Z X, the arrows, the number pad), the modifiers alone, the mouse moving or its wheel. The keys are
// only looked at when Windows has seen input: none goes down or up without.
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

// The cursor over the panel (its rectangle in the root's units, the game's window taken as the whole root), 16 px around.
static int hover(const key_t *k) {
    POINT p;
    RECT r;
    HWND w = gfx_window();
    if (!w || !GetCursorPos(&p) || !GetClientRect(w, &r) || r.right <= 0 || r.bottom <= 0 || !ScreenToClient(w, &p)) return 0;
    float x = (float)p.x * k->root[0] / (float)r.right, y = (float)p.y * k->root[1] / (float)r.bottom, m = 16 * k->root[0] / (float)r.right;
    return x >= k->rect[0] - m && y >= k->rect[1] - m && x <= k->rect[0] + k->rect[2] + m && y <= k->rect[1] + k->rect[3] + m;
}

static int named(const uint8_t *component, const char *name, uint32_t len) {   // CA::String: length, then the text's pointer
    return *(const uint32_t *)(component + C_NAME) == len && !memcmp(*(const char *const *)(component + C_NAME + 8), name, len);
}
static int is_cards(const uint8_t *p) {   // the battle's: the campaign's unit cards are another layout, never run through the cache
    if (!named(p, "cards_panel", 11)) return 0;
    for (int i = 0; i < 12 && (p = *(const uint8_t *const *)(p + C_PARENT)) != NULL; i++)
        if (named(p, "battle_orders", 13)) return 1;
    return 0;
}

// Component::Draw of the cards, of a root, or of a component whose name is as long as the cards' (from draw_stub).
__attribute__((used)) GAME_CALL static unsigned on_draw(void *self, uint8_t *details, unsigned time, unsigned b1, unsigned b2) __asm__("uic_on_draw");
GAME_CALL static unsigned on_draw(void *self, uint8_t *details, unsigned time, unsigned b1, unsigned b2) {
    uint8_t *p = self;
    void *batch = *(void **)details;
    if (!is_cards(p)) {
        if (self == g_panel) g_panel = NULL;   // its memory is another component's now
        // a root, once a frame: no cards for a second (the battle is over, or they are hidden) - nothing is kept
        if (!*(void **)(p + C_PARENT) && g.vs && GetTickCount() - g.used > 1000) drop();
        return g_draw(self, details, time, b1, b2);
    }
    if (self != g_panel) g_panel = self, g.valid = 0;
    if (g.off || !p[C_VISIBLE] || !batch || (*(void ***)batch)[FX_SLOT] != g_fx || !*g_top || !(R.c = gfx_context()) || !ready()) {
        g.valid = 0;   // hidden, or not the sprite batch, or no D3D11 device: when it comes back it is drawn anew
        return g_draw(self, details, time, b1, b2);
    }
    DWORD now = GetTickCount();
    key_t k = {.b1 = b1 & 0xFF, .b2 = b2 & 0xFF};
    unsigned r = 1;
    g.used = now;
    int fit = bound(), keys = input(now), redraw = 0;
    memcpy(k.details, details, DETAILS);
    memset(k.details + 0x19, 0, 3), memset(k.details + 0x3A, 0, 2);   // not the struct's fields: whatever the stack held
    memcpy(k.rect, p + C_POS, 2 * sizeof(float));
    k.rect[2] = g_width(self), k.rect[3] = g_height(self);
    k.root[0] = g_width(*g_top), k.root[1] = g_height(*g_top);   // the units the panel's rectangle is in
    k.vp = R.vp[0];
    if (R.nsc) k.sc = R.sc[0];
    g_flush(batch);   // the quads gathered before the panel: drawn now, where they belong
    if (fit && g.valid && !memcmp(&k, &g.key, sizeof k) && !keys && !hover(&k) && now - g.drawn < INTERVAL) composite(), tally(now, 1);
    else {
        if (fit && (redraw = begin(&k))) g.key = k, g.drawn = now, tally(now, 0);
        g.valid = 0;
        r = g_draw(self, details, time, b1, b2);
        if (g_red) g_flush(batch);   // the panel's last quads: into the textures
        if (g_red) end(), g.valid = 1, composite();
    }
    if (!redraw) { REL(R.rt); REL(R.ds); }
    return r;
}
__attribute__((naked)) static void draw_stub(void) {   // at the start of Component::Draw: nothing is touched on the way to the game's
    __asm__("cmpq uic_panel(%rip), %rdi\n je uic_on_draw\n cmpl $11, 0xF8(%rdi)\n je uic_on_draw\n cmpq $0, 0x108(%rdi)\n je uic_on_draw\n"
            "jmpq *uic_next(%rip)\n");
}

#define WRAP(m) (n_##m = (FN(m))gfx_wrap(GFX_CTX(m), (const void *)w_##m))
int uicache_install(void) {
    uint8_t *draw = site(&S_uic_draw), *width = site(&S_uic_width), *height = site(&S_uic_height), *flush = site(&S_uic_flush), *fx = site(&S_uic_fx),
            *root = site(&S_uic_root);
    if (!draw || !width || !height || !flush || !fx || !root) {
        say("battle UI cache NOT installed: the game's UI drawing is not the known code");
        return 0;
    }
    g_width = (void *)width, g_height = (void *)height, g_flush = (void *)flush, g_fx = fx;
    g_top = (uint8_t *const *)(root + 7 + *(const int32_t *)(root + 3));
    if (!WRAP(Draw) || !WRAP(DrawIndexed) || !WRAP(DrawIndexedInstanced) || !WRAP(DrawInstanced) || !WRAP(CopyResource) || !WRAP(CopySubresourceRegion) ||
        !WRAP(UpdateSubresource) || !WRAP(ResolveSubresource) || !WRAP(OMSetRenderTargets) || !WRAP(OMGetRenderTargets) || !WRAP(RSSetViewports) ||
        !WRAP(RSSetScissorRects) || !gfx_on_device_gone(drop) || !(g_draw = (draw_fn)detour(draw, draw_stub, 5))) {
        say("battle UI cache NOT installed: no room for its hooks");
        return 0;
    }
    say("battle UI cache installed: the unit cards (cards_panel) are shown from a cache, redrawn about 15 times a second and on input");
    return 1;
}
