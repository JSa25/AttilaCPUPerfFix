// The in-game panel: Culling and What's new for everyone, the upscaling page when the add-on is there (F8, or the
// add-on's key), the pop-ups (newer version, What's new, an add-on note), the FPS counter and the main-menu label.
// Each part is a small picture drawn on the CPU only when it changes (shapes by signed distance here, text by GDI),
// put on the frame as one triangle with premultiplied alpha. Nothing is held while nothing shows.
//
// The 64-bit plugin's copy of the 32-bit panel (rewrite/enginefix32/src/panel.c): the drawing is that file's, line for
// line; what differs is the What's new text, the host (the frame point, the back buffer's changes, the mouse, the
// label) and nothing else (notes/panel.md section 2).
//
// On 64-bit Attila (notes/panel.md section 1):
// - The panel draws from a wrapper of the loader's swap chain's Present (gfx.h), on its back buffer, before DXGI's
//   Present. The loader keeps its device when the display settings change: a new size is the same swap chain resized
//   (or a new one), so the panel reads the back buffer's size at each new screen (gfx_screen_no), not only per device.
// - The game takes its mouse from SDL's events, in one loop (run_thread): every mouse event (400h..403h) goes to
//   on_mouse_event from one call, and nothing else calls it. That call is redirected: while the cursor is on the open
//   panel, a button pressed there, the release of that button (wherever) and the wheel are not passed on (as the
//   loader's own Discord button takes its clicks). Movement passes.
// - The main-menu label shows while UIDLL::FRONT_END_UI::s_ui is set: the object's constructor stores it, its
//   destructor clears it (the only two writers but the static start-up's).
//@ panel_mouse_call 0x4E3D79 0x16   run_thread: add eax,-400h; cmp eax,3; ja (not a mouse event); mov rdi,rbx (the event); call on_mouse_event at +0x11
//@ panel_on_mouse   0x4E3A20 0x1E5  on_mouse_event(SDL_Event const&): type 400h..403h (motion, button down, up, wheel); button +10h, x +14h, y +18h
//@ panel_ui_set     0x29A3BA0 0x7   UIDLL::FRONT_END_UI::FRONT_END_UI: mov [rip+s_ui], r12 (operand +3)
//@ panel_ui_clear   0x29A44C4 0xB   UIDLL::FRONT_END_UI::~FRONT_END_UI: mov qword ptr [rip+s_ui], 0 (operand +3)
#include "panel.h"
#include "gfx.h"
#include "panel.sites.h"
#include "../../32bit/src/panel.bc.h"   // the 32-bit panel's shaders, built there (bytecode is the same for both)
#include "version.h"
#include <emmintrin.h>
#include <stdio.h>

// ---- What's new in this version: the owner's public text, replaced at every release. The What's new page lists all
// of it, the pop-up on the version's first start the first WN_POPUP lines.
#define WN_POPUP 3
static const wchar_t *const WHATS_NEW[] = {
    L"Fixed a crash at start for some players.",
    L"Small fixes.",
};
#define WN_N (int)(sizeof WHATS_NEW / sizeof WHATS_NEW[0])

void culling_pick(int choice);                               // main.c: applied now and saved
void partcull_counts(unsigned *parts, unsigned *skipped);    // cull.c
unsigned partcull_forced(void);
const float g_panel_cull_px[4] = {0, 16, 22, 28};
int (*g_fgp_menu_label)(void);
static void *volatile *g_s_ui;        // the game's UIDLL::FRONT_END_UI::s_ui
static int menus_up(void) { return *g_s_ui != NULL; }

enum { KEEP_MS = 2000 };   // a picture not shown for this long is let go, and with the last one everything else
enum { R_SR, R_FG, R_MOTION, R_CAP, R_PRESET, R_SHARP, R_VSYNC = 7, R_FPS, R_UPSCALER, R_FGTECH,   // the upscaling page's rows
       R_DEFAULTS = 20, R_CULL, R_TO_CULLING, R_BACK, R_TO_NEW };
enum { COUNTER, LABEL, POPUP, PANEL, PICTURES };   // in drawing order
enum { TITLE, NAME, SMALL, TINY, COUNT, MENU, FONTS };
#define RGBC(r, g, b) ((unsigned)(r) << 16 | (unsigned)(g) << 8 | (unsigned)(b))
enum { C_TOP = RGBC(27, 25, 22), C_BOTTOM = RGBC(17, 16, 15), C_TRACK = RGBC(33, 31, 28), C_HOVER = RGBC(52, 48, 42), C_BRONZE = RGBC(186, 146, 84),
       C_TEXT = RGBC(232, 225, 212), C_DIM = RGBC(158, 149, 134), C_ON_BRONZE = RGBC(26, 19, 9), C_OFF = RGBC(92, 87, 80), C_RULE = RGBC(66, 56, 42),
       C_POPUP = RGBC(24, 22, 20), C_WHITE = RGBC(255, 255, 255) };

static const struct panel_addon *A;   // the upscaling add-on; NULL: none, the key opens Culling
static struct panel_state S;          // its rows
static int p_cull, p_cull_ok;         // the Culling row
static int p_open, p_page = 1, p_back, p_drop = -1, p_hover = -1;   // page: 0 upscaling, 1 Culling, 2 What's new; drop: the row whose list is open
static int p_key = VK_F8;
static wchar_t p_keyname[16] = L"F8";
static const wchar_t *p_note;
static double p_game_fps, p_shown_fps;
static unsigned p_hz;                 // the screen's refresh rate, for the recommendation
static int p_update, t_queue, t_kind, t_show;   // pop-ups waiting (bits): 1 a note, 2 a newer version, 4 What's new; the one on screen
static DWORD t_start;
static int c_have, c_skip, c_forced;  // the Culling page's "right now" line, in percent
static volatile int p_block;          // the game's mouse buttons are hidden (panel open, cursor on the card)
static int p_drawn;                   // panel_draw() did this frame: the game's present leaves it alone
static volatile uint8_t p_held;       // mouse buttons pressed on the panel (bit = SDL's button number): their release is ours too

static struct picture { HDC dc; HBITMAP bmp; uint8_t *bits; int w, h, dirty; DWORD shown; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; } P[PICTURES], *T;
static HFONT F[FONTS];
static ID3D11VertexShader *d_vs;      // set: something of the panel is held
static ID3D11PixelShader *d_ps;
static ID3D11BlendState *d_blend;
static ID3D11RasterizerState *d_raster;
static ID3D11DepthStencilState *d_depth;
static ID3D11Device *D, *p_dev;       // this frame's device and context (the game's, not held); the device last seen
static unsigned p_screen;             // gfx_screen_no() of the back buffer last seen
static ID3D11DeviceContext *C;
static int p_ok, p_first = 1;
static DWORD p_now;                   // this frame's GetTickCount
static unsigned BW, BH, bb_w, bb_h;   // the frame the panel is laid out for; the game's back buffer
static DXGI_FORMAT bb_format;
static float U;                       // 1 at 1080 lines
static float cx0, cy0, cx1, cy1;      // the card inside the panel's picture; around it its shadow
static int p_x, p_y, p_w, p_h;        // the panel's picture on the frame
static struct btn { int x0, y0, x1, y1, row, value, on; } p_btn[64];   // what the last drawing of the panel made clickable
static int p_nbtn;

void panel_update(int state) { p_update = state, t_queue |= state ? 2 : 0, P[PANEL].dirty = 1; }
void panel_whatsnew(void) { t_queue |= 4; }
void panel_culling(int choice, int available) { p_cull = choice >= 0 && choice < 4 ? choice : 0, p_cull_ok = available, P[PANEL].dirty = 1; }
void panel_addon(const struct panel_addon *a) { A = a, p_page = !a, p_drop = -1, P[PANEL].dirty = 1; }
void panel_state(const struct panel_state *s) {
    S = *s;
    if (A && S.fg > (int)A->fg_max()) S.fg = (int)A->fg_max();   // never a choice this GPU does not allow as the current one
    if (S.fps_corner < 0 || S.fps_corner > 4) S.fps_corner = 0;
    P[PANEL].dirty = P[COUNTER].dirty = 1;
}
void panel_fps(double game, double shown) {
    if (game != p_game_fps || shown != p_shown_fps) p_game_fps = game, p_shown_fps = shown, P[PANEL].dirty = P[COUNTER].dirty = 1;
}
void panel_note(const wchar_t *text) {
    if (text && text != p_note) t_queue |= 1;   // something new broke: the pop-up says so
    p_note = text, P[PANEL].dirty = P[POPUP].dirty = 1;
}
void panel_key(int vk, const wchar_t *name) {
    p_key = vk, _snwprintf(p_keyname, 15, L"%ls", name), P[PANEL].dirty = P[POPUP].dirty = 1;
}

// ---- the pictures and what they are drawn with; all of it made when something shows, on the device of that frame
#define LET_GO(x) ((x) ? (void)((x)->lpVtbl->Release(x), (x) = NULL) : (void)0)
static void picture_free(struct picture *p) {
    LET_GO(p->srv);
    LET_GO(p->tex);
    if (p->dc) DeleteDC(p->dc), p->dc = NULL;
    if (p->bmp) DeleteObject(p->bmp), p->bmp = NULL;
}
static void drop(void) {   // everything let go: the device goes, the frame's size changed, or nothing has shown for a while
    for (int i = 0; i < PICTURES; i++) picture_free(&P[i]);
    for (int i = 0; i < FONTS; i++)
        if (F[i]) DeleteObject(F[i]), F[i] = NULL;
    LET_GO(d_vs), LET_GO(d_ps), LET_GO(d_blend), LET_GO(d_raster), LET_GO(d_depth);
}
static void device_gone(void) { drop(), p_dev = NULL; }
static int tools(void) {
    static const struct { int px, weight; const wchar_t *face; } font[FONTS] = {
        {27, FW_BOLD, L"Palatino Linotype"}, {17, FW_BOLD, L"Palatino Linotype"}, {15, FW_NORMAL, L"Segoe UI"}, {13, FW_NORMAL, L"Segoe UI"},
        {13, FW_BOLD, L"Segoe UI"}, {13, FW_SEMIBOLD, L"Segoe UI"}};
    static const D3D11_BLEND_DESC blend = {.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,   // premultiplied; the frame's alpha stays
                                                               D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL}};
    static const D3D11_RASTERIZER_DESC raster = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
    static const D3D11_DEPTH_STENCIL_DESC depth = {.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO, .DepthFunc = D3D11_COMPARISON_ALWAYS};
    if (d_vs) return 1;
    for (int i = 0; i < FONTS; i++)
        F[i] = CreateFontW(-(int)(font[i].px * U), 0, 0, 0, font[i].weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, font[i].face);
    return SUCCEEDED(ID3D11Device_CreatePixelShader(D, panel_ps, sizeof panel_ps, NULL, &d_ps)) && SUCCEEDED(ID3D11Device_CreateBlendState(D, &blend, &d_blend)) &&
           SUCCEEDED(ID3D11Device_CreateRasterizerState(D, &raster, &d_raster)) && SUCCEEDED(ID3D11Device_CreateDepthStencilState(D, &depth, &d_depth)) &&
           SUCCEEDED(ID3D11Device_CreateVertexShader(D, panel_vs, sizeof panel_vs, NULL, &d_vs));
}
static int picture(int which, int w, int h) {   // T = that picture, w x h (made anew when it is not): 32-bit top-down, and its texture
    T = &P[which];
    T->shown = p_now;
    if (T->srv && T->w == w && T->h == h) return 1;
    picture_free(T);
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0}, {{0, 0, 0, 0}}};
    D3D11_TEXTURE2D_DESC td = {(UINT)w, (UINT)h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    T->w = w, T->h = h, T->dirty = 1;
    return tools() && (T->dc = CreateCompatibleDC(NULL)) && (T->bmp = CreateDIBSection(T->dc, &bi, DIB_RGB_COLORS, (void **)&T->bits, NULL, 0)) &&
           SelectObject(T->dc, T->bmp) && SetBkMode(T->dc, TRANSPARENT) && SUCCEEDED(ID3D11Device_CreateTexture2D(D, &td, NULL, &T->tex)) &&
           SUCCEEDED(ID3D11Device_CreateShaderResourceView(D, (ID3D11Resource *)T->tex, NULL, &T->srv));
}
static void upload(const uint8_t *rgba) { ID3D11DeviceContext_UpdateSubresource(C, (ID3D11Resource *)T->tex, 0, NULL, rgba, (UINT)T->w * 4, 0); }

// ---- drawing into T: rounded rectangles with their edge's coverage from the signed distance, one-line text by GDI
static int floori(float x) { int i = (int)x; return i - (i > x); }
static int ceili(float x) { int i = (int)x; return i + (i < x); }
static float rr_dist(float px, float py, float x0, float y0, float x1, float y1, float r) {   // < 0 inside
    float cx = px < x0 + r ? x0 + r : px > x1 - r ? x1 - r : px;
    float cy = py < y0 + r ? y0 + r : py > y1 - r ? y1 - r : py;
    float dx = px - cx, dy = py - cy;
    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(dx * dx + dy * dy))) - r;
}
// A pixel of the panel by its distance to the card's edge (d) and to the card 6u lower (ds, the shadow's), as bytes:
// the card's coverage at 96 %, the bronze hairline 0.75u inside the edge at 55 %, the alpha with the shadow (35 % at
// most, fading over 20u, squared).
static void shade(float d, float ds, unsigned *card, unsigned *edge, unsigned *alpha) {
    float u = U, cov = 0.5f - d, sh = 1 - ds / (20 * u), e = 1 - __builtin_fabsf(d + 0.75f * u) / (0.75f * u);
    cov = cov < 0 ? 0 : cov > 1 ? 1 : cov;
    sh = ds <= 0 ? 1 : sh < 0 ? 0 : sh * sh;
    float ac = cov * 0.96f, a = ac + sh * 0.35f * (1 - ac);
    *card = (uint8_t)(ac * 255 + 0.5f), *edge = (uint8_t)((e > 0 ? e * 0.55f : 0) * 255 + 0.5f), *alpha = (uint8_t)(a * 255 + 0.5f);
}
static void fill(float x0, float y0, float x1, float y1, float r, unsigned c) {
    int ix0 = floori(x0) - 1, iy0 = floori(y0) - 1, ix1 = ceili(x1) + 1, iy1 = ceili(y1) + 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > T->w) ix1 = T->w;
    if (iy1 > T->h) iy1 = T->h;
    float cr = (float)(c >> 16 & 255), cg = (float)(c >> 8 & 255), cb = (float)(c & 255);
    for (int y = iy0; y < iy1; y++)
        for (int x = ix0; x < ix1; x++) {
            float a = 0.5f - rr_dist(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r);
            if (a <= 0) continue;
            if (a > 1) a = 1;
            uint8_t *p = T->bits + ((size_t)y * T->w + x) * 4;
            p[0] = (uint8_t)(p[0] + (cb - p[0]) * a + 0.5f);
            p[1] = (uint8_t)(p[1] + (cg - p[1]) * a + 0.5f);
            p[2] = (uint8_t)(p[2] + (cr - p[2]) * a + 0.5f);
        }
}
static void text(const wchar_t *s, int font, unsigned c, int x0, int y0, int x1, int y1, UINT align) {
    RECT r = {x0, y0, x1, y1};
    SelectObject(T->dc, F[font]);
    SetTextColor(T->dc, RGB(c >> 16 & 255, c >> 8 & 255, c & 255));
    DrawTextW(T->dc, s, -1, &r, align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}
// White text with a soft dark outline 2 pixels wide, nothing behind it (the counter, the menu label): readable on sky
// and smoke. white: the text's brightness of 255.
static void outlined(int white) {
    int w = T->w, h = T->h;
    uint8_t *o = HeapAlloc(GetProcessHeap(), 0, (size_t)w * h * 4);
    if (!o) return;
    GdiFlush();
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float t = T->bits[((size_t)y * w + x) * 4 + 1] / 255.0f, ol = 0;
            for (int yy = y < 2 ? 0 : y - 2; yy <= y + 2 && yy < h; yy++)
                for (int xx = x < 2 ? 0 : x - 2; xx <= x + 2 && xx < w; xx++) {
                    float v = T->bits[((size_t)yy * w + xx) * 4 + 1] / 255.0f;
                    if (v > ol) ol = v;
                }
            float a = t > ol * 0.8f ? t : ol * 0.8f;
            uint8_t *q = o + ((size_t)y * w + x) * 4;
            q[0] = q[1] = q[2] = (uint8_t)(t * white + 0.5f), q[3] = (uint8_t)(a * 255 + 0.5f);
        }
    upload(o);
    HeapFree(GetProcessHeap(), 0, o);
}

// ---- the panel's controls
static void add_btn(float x0, float y0, float x1, float y1, int row, int value, int on) {
    if (p_nbtn < 64) p_btn[p_nbtn++] = (struct btn){(int)x0, (int)y0, (int)x1, (int)y1, row, value, on};
}
static void button(const wchar_t *label, float x0, float y0, float x1, float y1, int row) {
    int hot = p_nbtn == p_hover;
    fill(x0, y0, x1, y1, 3 * U, hot ? C_HOVER : C_TRACK);
    text(label, SMALL, hot ? C_TEXT : C_DIM, (int)x0, (int)y0, (int)x1, (int)y1, DT_CENTER);
    add_btn(x0, y0, x1, y1, row, 0, 1);
}
// One row of choices: a dark strip, thin dividers, the current one in bronze; those past the first `on` are grey and take no click.
static void choices(int row, float x0, float y0, float x1, float y1, const wchar_t *const *names, int n, int chosen, int on) {
    float u = U, r = 3 * u, sw = (x1 - x0) / n;
    fill(x0, y0, x1, y1, r, C_TRACK);
    for (int k = 0; k < n; k++) {
        float sx0 = x0 + k * sw, sx1 = sx0 + sw;
        int hot = k < on && p_nbtn == p_hover, sel = k < on && k == chosen;
        if (sel || hot) fill(sx0 + 2 * u, y0 + 2 * u, sx1 - 2 * u, y1 - 2 * u, r, sel ? C_BRONZE : C_HOVER);
        if (k && k != chosen && k != chosen + 1) fill(sx0 - 0.5f * u, y0 + 9 * u, sx0 + 0.5f * u, y1 - 9 * u, 0, C_RULE);
        text(names[k], SMALL, k >= on ? C_OFF : sel ? C_ON_BRONZE : hot ? C_TEXT : C_DIM, (int)sx0, (int)y0, (int)sx1, (int)y1, DT_CENTER);
        add_btn(sx0, y0, sx1, y1, row, k, k < on);
    }
}
// A drop-down: the box shows the pick (value -1 opens and closes it). Its list is drawn after every row, so it lies
// over the rows below and takes the clicks there (the hover search goes from the last button back).
static struct { int row, n, chosen, allowed; float x0, y0, x1; const wchar_t *const *names; } p_list;
static void dropdown(int row, float x0, float y0, float x1, float y1, const wchar_t *const *names, int n, int chosen, int allowed) {
    float u = U;
    int hot = p_nbtn == p_hover, open = p_drop == row;
    fill(x0, y0, x1, y1, 3 * u, open || hot ? C_HOVER : C_TRACK);
    text(names[chosen], SMALL, C_TEXT, (int)(x0 + 12 * u), (int)y0, (int)(x1 - 30 * u), (int)y1, DT_LEFT);
    text(open ? L"\x25B4" : L"\x25BE", SMALL, C_BRONZE, (int)(x1 - 28 * u), (int)y0, (int)(x1 - 8 * u), (int)y1, DT_CENTER);
    add_btn(x0, y0, x1, y1, row, -1, 1);
    if (open) p_list.row = row, p_list.n = n, p_list.chosen = chosen, p_list.allowed = allowed, p_list.names = names, p_list.x0 = x0, p_list.y0 = y1 + 2 * u, p_list.x1 = x1;
}
static void drop_list(void) {
    if (p_drop < 0 || p_list.row != p_drop) return;
    float u = U, ih = 34 * u, y = p_list.y0;
    fill(p_list.x0 - 1 * u, y - 1 * u, p_list.x1 + 1 * u, y + ih * p_list.n + 1 * u, 3 * u, C_RULE);
    for (int k = 0; k < p_list.n; k++, y += ih) {
        int on = p_list.allowed >> k & 1, hot = on && p_nbtn == p_hover, sel = k == p_list.chosen;
        fill(p_list.x0, y, p_list.x1, y + ih, 2 * u, sel ? C_BRONZE : hot ? C_HOVER : C_TRACK);
        text(p_list.names[k], SMALL, sel ? C_ON_BRONZE : !on ? C_OFF : C_TEXT, (int)(p_list.x0 + 12 * u), (int)y, (int)p_list.x1, (int)(y + ih), DT_LEFT);
        add_btn(p_list.x0, y, p_list.x1, y + ih, p_list.row, k, on);
    }
}

// ---- the upscaling page's words
static const wchar_t *const sr_names[6] = {L"Off", L"DLAA", L"Quality", L"Balanced", L"Performance", L"Ultra Perf."};
static const wchar_t *const sr_names_fsr[6] = {L"Off", L"Native AA", L"Quality", L"Balanced", L"Performance", L"Ultra Perf."};
static const wchar_t *const fg_names[4] = {L"Off", L"2x", L"3x", L"4x"};
static const wchar_t *const mv_names[2] = {L"Full", L"Fast"};   // shown Full first, so the slot is 1 - motion
static const wchar_t *const cap_names[5] = {L"Off", L"Auto", L"60", L"90", L"120"};
static const wchar_t *const preset_names[5] = {L"Default", L"J", L"K", L"L", L"M"};
static const wchar_t *const sharp_names[4] = {L"Off", L"Low", L"Medium", L"High"};
static const wchar_t *const vsync_names[2] = {L"Off", L"On"};
static const wchar_t *const fps_names[5] = {L"Off", L"Top left", L"Top right", L"Bottom left", L"Bottom right"};
static const wchar_t *const tsr_names[2] = {L"NVIDIA DLSS", L"AMD FSR"};
static const wchar_t *const tfg_names[2] = {L"NVIDIA DLSS Frame Generation", L"AMD FSR Frame Generation"};
static const wchar_t *const cull_names[4] = {L"Off", L"Light", L"Normal", L"Strong"};
static const wchar_t nvidia_pick[] = L"-KKKML";   // NVIDIA's documented preset per mode: DLAA / Quality / Balanced K, Performance M, Ultra Performance L

// What this PC should use (always shown; Defaults sets it), from the GPU's name and the frame's height: NVIDIA's parts
// where the GPU has them, AMD FSR for the rest; a strong GPU gets the best image (the game is mostly limited by the
// CPU), a weaker one more upscaling; frame generation 2x, never more.
struct rec { int sr_amd, fg_amd, sr; };
static struct rec recommended(void) {
    const wchar_t *g = A->gpu_name(), *r = wcsstr(g, L"RTX "), *a = wcsstr(g, L"RX ");
    int dsr, dfg, c = 1;   // 2 strong, 1 middle, 0 entry: "RTX 5090", "RX 7900 XTX", "RX 9070"
    if (r) {
        unsigned n = wcstoul(r + 4, NULL, 10), series = n / 100, tier = n % 100;
        c = tier >= 80 || (tier >= 70 && series >= 40) ? 2 : tier >= 60 ? 1 : 0;
    } else if (a) {
        unsigned n = wcstoul(a + 3, NULL, 10), t = n % 1000;
        if (t < 100) t *= 10;   // 9070: tier 70
        c = t >= 800 || (t >= 700 && n >= 9000) ? 2 : t >= 600 ? 1 : 0;
    }
    A->gpu_caps(&dsr, &dfg);
    return (struct rec){!dsr, !(dsr && dfg), BH >= 2000 ? 4 - c : BH >= 1300 ? (c == 2 ? 1 : 3 - c) : (c ? 1 : 2)};   // 4K: Quality / Balanced / Performance
}

// The card for the page that shows: where it is in the panel's picture, the picture's size and its place on the frame.
// The picture is the card, 20u around it for the shadow, and below it as far as the shadow reaches (26u).
static void place(void) {
    float u = U, m = 20 * u, full = m + 766 * u;   // the upscaling page: 10 rows
    cx0 = cy0 = m, cx1 = m + 790 * u;
    cy1 = p_page == 1 ? cy0 + 290 * u : p_page == 2 ? cy0 + (150 + WN_N * 26 + (p_update ? 30 : 0)) * u : full - (A->sr_backend() == 2 ? 58 * u : 0);   // AMD FSR: no preset row
    p_w = ceili(cx1 + m), p_h = ceili(cy1 + 26 * u) < ceili(full + m) ? ceili(cy1 + 26 * u) : ceili(full + m);
    p_x = (int)(BW * 0.03f - m), p_y = (int)(BH * 0.08f - m);
    if (p_x < 0) p_x = 0;
    if (p_y < 0) p_y = 0;
}

static void draw_panel(void) {
    float u = U;
    int sr_amd = A && A->sr_backend() == 2, fg_amd = A && A->fg_backend() == 2;   // AMD FSR runs: AMD's names, no DLSS-only row
    for (int y = 0; y < T->h; y++) {   // the card: darker towards the bottom
        float t = (y - cy0) / (cy1 - cy0);
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        unsigned c = 0;
        for (int sh = 16; sh >= 0; sh -= 8) c = c << 8 | (unsigned)((C_TOP >> sh & 255) + ((int)(C_BOTTOM >> sh & 255) - (int)(C_TOP >> sh & 255)) * t);
        for (int x = 0; x < T->w; x++) ((uint32_t *)T->bits)[(size_t)y * T->w + x] = c;
    }
    p_nbtn = 0, p_list.row = -1;
    float x0 = cx0 + 26 * u, x1 = cx1 - 26 * u, y = cy0 + 16 * u, lab = x0 + 196 * u, rh = 38 * u;
    wchar_t s[200], s2[200];
    // heading, how to close it, the buttons
    text(p_page == 1 ? L"Culling" : p_page == 2 ? L"What's new" : sr_amd ? L"AMD FSR" : fg_amd ? L"DLSS + AMD FSR" : L"DLSS", TITLE, C_TEXT, (int)x0, (int)y,
         (int)(x0 + (fg_amd ? 300 : 200) * u), (int)(y + 36 * u), DT_LEFT);
    _snwprintf(s, 200, L"%ls to close", p_keyname);
    text(s, TINY, C_DIM, (int)(x1 - 98 * u), (int)y, (int)x1, (int)(y + 36 * u), DT_RIGHT);
    if (p_page < 2) {
        button(L"What's new", x1 - 210 * u - 100 * u, y + 5 * u, x1 - 210 * u, y + 31 * u, R_TO_NEW);
        if (!p_page) button(L"Culling", x1 - 320 * u - 100 * u, y + 5 * u, x1 - 320 * u, y + 31 * u, R_TO_CULLING);
        button(L"Defaults", x1 - 200 * u, y + 5 * u, x1 - 100 * u, y + 31 * u, R_DEFAULTS);   // page 0: the recommendation below; Culling: Off
    }
    y += 44 * u;
    fill(x0, y, x1, y + 1 * u, 0, C_RULE);
    y += 18 * u;
    if (p_page == 2) {   // ---- What's new
        if (p_update) {
            text(p_update == 1 ? L"A newer version is installed: you can keep playing, restart the game to use it."
                               : L"Steam has a newer version that could not be installed: run install.bat in its Workshop folder.",
                 SMALL, C_BRONZE, (int)x0, (int)y, (int)x1, (int)(y + 22 * u), DT_LEFT | DT_END_ELLIPSIS);
            y += 30 * u;
        }
        text(L"Attila Engine Performance Fix " MOD_VERSION_STR, NAME, C_TEXT, (int)x0, (int)y, (int)x1, (int)(y + 24 * u), DT_LEFT);
        y += 32 * u;
        for (int i = 0; i < WN_N; i++, y += 26 * u) {
            text(L"\x2022", SMALL, C_BRONZE, (int)x0, (int)y, (int)(x0 + 14 * u), (int)(y + 22 * u), DT_LEFT);
            text(WHATS_NEW[i], TINY, C_TEXT, (int)(x0 + 16 * u), (int)y, (int)x1, (int)(y + 22 * u), DT_LEFT | DT_END_ELLIPSIS);
        }
        y += 10 * u;
        button(L"Back", x0, y, x0 + 120 * u, y + 28 * u, R_BACK);
    } else if (p_page) {   // ---- Culling
        float c0 = lab + (x1 - lab) * 0.30f;   // as the upscaling page's shorter rows: room for the caption
        text(L"Culling", NAME, C_TEXT, (int)x0, (int)(y - 3 * u), (int)c0, (int)(y + rh * 0.55f), DT_LEFT);
        if (!p_cull_ok) wcscpy(s, L"Not available on this game version");
        else if (!p_cull) wcscpy(s, L"Every part of every soldier is drawn");
        else _snwprintf(s, 200, L"Parts under %d px tall are not drawn", (int)g_panel_cull_px[p_cull]);
        text(s, TINY, C_DIM, (int)x0, (int)(y + rh * 0.5f), (int)(c0 - 10 * u), (int)(y + rh + 3 * u), DT_LEFT | DT_END_ELLIPSIS);
        choices(R_CULL, c0, y, x1, y + rh, cull_names, 4, p_cull, p_cull_ok ? 4 : 0);
        y += rh + 14 * u;
        static const wchar_t *const why[3] = {L"Small pieces of a distant soldier - belts, quivers, gauntlets, bridles - cost as much to draw as the soldier himself.",
                                              L"This leaves them out once they are only a few pixels across.",
                                              L"Helmets, heads and anything with real bulk are kept at every distance."};
        for (int i = 0; i < 3; i++, y += 22 * u) text(why[i], TINY, C_DIM, (int)x0, (int)y, (int)x1, (int)(y + 20 * u), DT_LEFT | DT_END_ELLIPSIS);
        y += 4 * u;
        if (p_cull_ok && c_have) {
            _snwprintf(s, 200, L"Skipping %d %% of soldier parts right now; %d %% placed by the engine, left alone", c_skip, c_forced);
            text(s, TINY, C_BRONZE, (int)x0, (int)y, (int)x1, (int)(y + 18 * u), DT_LEFT);
        }
        y += 26 * u;
        if (A) button(L"Back", x0, y, x0 + 120 * u, y + 28 * u, R_BACK);   // to the upscaling page (none without the add-on)
    } else {   // ---- the upscaling page: each row's name and what it does now on the left, its choices on the right
        unsigned fgmax = A->fg_max();   // NVIDIA's rules for this GPU: frame generation on RTX 40 / 50, 3x and 4x on RTX 50
        int dsr, dfg;
        A->gpu_caps(&dsr, &dfg);
        const wchar_t *helper = p_note ? L"The add-on is not running" : L"Update the DLSS add-on for this";   // a note: it did not start or is off
        wchar_t cap[11][64];
        _snwprintf(cap[R_SR], 64, sr_amd ? L"AMD FSR, render %u \x00d7 %u" : L"Render %u \x00d7 %u", A->render_w(), A->render_h());
        if (S.fg && !fg_amd && fgmax) _snwprintf(cap[R_FG], 64, L"%d generated per rendered frame", S.fg);
        else wcscpy(cap[R_FG], !fgmax ? L"Needs an RTX 40 or 50 series GPU" : fg_amd ? (S.fg ? L"AMD FSR, 1 generated per rendered frame" : L"AMD FSR Frame Generation, 2x")
                                      : fgmax == 1 ? L"3x and 4x need an RTX 50 series GPU" : L"Every frame rendered");
        wcscpy(cap[R_MOTION], S.motion == -2 ? L"Needs frame generation" : S.motion < 0 ? L"Not available this session"
                              : S.motion ? L"Soldiers, horses, trees and grass" : L"Camera only: for weak CPUs");
        if (S.cap_fps) _snwprintf(cap[R_CAP], 64, L"%u rendered, %u shown fps", S.cap_fps, S.cap_fps * (S.fg + 1));
        else wcscpy(cap[R_CAP], S.cap == 1 ? L"Screen rate with frame generation" : L"No cap");
        static const wchar_t *const preset_caps[5] = {L"", L"Less ghosting, more flicker", L"Best image for DLAA / Quality", L"Sharpest, the slowest", L"Sharp, faster than L"};
        if (!S.presets_ok) wcscpy(cap[R_PRESET], helper);
        else if (!S.sr) wcscpy(cap[R_PRESET], L"Needs Super Resolution or DLAA");
        else if (!S.preset) _snwprintf(cap[R_PRESET], 64, L"NVIDIA's pick here: %.1ls", nvidia_pick + (S.sr < 6 ? S.sr : 0));
        else wcscpy(cap[R_PRESET], preset_caps[S.preset]);
        wcscpy(cap[R_SHARP], sr_amd ? (!S.sr ? L"Needs upscaling or Native AA" : S.sharp ? L"Crisper FSR output" : L"FSR output as it is")
                                    : (!S.sr ? L"Needs Super Resolution or DLAA" : S.sharp ? L"Crisper DLSS output" : L"DLSS output as it is"));
        wcscpy(cap[R_VSYNC], S.vsync_driver == 2 ? L"Forced On in NVIDIA's settings" : S.vsync_driver == 3 ? L"Forced Off in NVIDIA's settings"
                             : S.vsync_driver == 4 ? L"Fast Sync in NVIDIA's settings" : !S.vsync_ok ? helper
                             : S.vsync ? L"No tearing, up to the screen's rate" : L"No cap, the picture may tear");
        wcscpy(cap[R_FPS], S.fps_corner ? L"Rendered / shown frames per second" : L"Hidden");
        wcscpy(cap[R_UPSCALER], S.sr_amd != sr_amd ? L"From the next game start" : dsr ? L"Running now" : L"DLSS needs an NVIDIA RTX GPU");
        wcscpy(cap[R_FGTECH], S.fg_amd != fg_amd ? L"From the next game start" : dfg ? L"Running now" : L"DLSS needs an RTX 40 or 50 series GPU");
        const struct { const wchar_t *name; const wchar_t *const *names; int n, chosen, on; } row[11] = {
            [R_SR] = {sr_amd ? L"Upscaling" : L"Super Resolution", sr_amd ? sr_names_fsr : sr_names, 6, S.sr, 6},
            [R_FG] = {L"Frame Generation", fg_names, 4, S.fg, (int)fgmax + 1},
            [R_MOTION] = {L"Motion Vectors", mv_names, 2, 1 - S.motion, S.motion >= 0 ? 2 : 0},
            [R_CAP] = {L"Frame Cap", cap_names, 5, S.cap, 5},
            [R_PRESET] = {L"DLSS Preset", preset_names, 5, S.preset, S.sr && S.presets_ok ? 5 : 0},
            [R_SHARP] = {L"Sharpness", sharp_names, 4, S.sharp, S.sr ? 4 : 0},
            [R_VSYNC] = {L"V-Sync", vsync_names, 2, S.vsync, S.vsync_ok && S.vsync_driver < 2 ? 2 : 0},
            [R_FPS] = {L"FPS Counter", fps_names, 5, S.fps_corner, 5},
            [R_UPSCALER] = {L"Upscaler", tsr_names, 2, S.sr_amd, (dsr ? 1 : 0) | 2},
            [R_FGTECH] = {L"Frame Gen Tech", tfg_names, 2, S.fg_amd, (dsr && dfg && !S.sr_amd ? 1 : 0) | 2}};
        static const uint8_t order[10] = {R_UPSCALER, R_FGTECH, R_SR, R_PRESET, R_SHARP, R_FG, R_MOTION, R_CAP, R_VSYNC, R_FPS};
        for (int i = 0; i < 10; i++) {
            int r = order[i];
            if (r == R_PRESET && sr_amd) continue;
            float c0 = r && r != R_CAP && r != R_FPS && r < R_UPSCALER ? lab + (x1 - lab) * 0.30f : lab;   // the shorter rows leave their caption more room
            text(row[r].name, NAME, C_TEXT, (int)x0, (int)(y - 3 * u), (int)c0, (int)(y + rh * 0.55f), DT_LEFT);
            text(cap[r], TINY, C_DIM, (int)x0, (int)(y + rh * 0.5f), (int)(c0 - 10 * u), (int)(y + rh + 3 * u), DT_LEFT | DT_END_ELLIPSIS);
            if (r >= R_UPSCALER) dropdown(r, c0 + 40 * u, y, x1, y + rh, row[r].names, 2, row[r].chosen, row[r].on);
            else choices(r, c0, y, x1, y + rh, row[r].names, row[r].n, row[r].chosen, row[r].on);
            if (r == R_MOTION) {   // what per-object motion costs, under its row
                y += rh + 8 * u;
                text(L"Full tracks what moves on its own: no ghosting on soldiers and swaying trees. Fast helps weaker CPUs in very big battles.", TINY, C_DIM, (int)x0,
                     (int)y, (int)x1, (int)(y + 18 * u), DT_LEFT | DT_END_ELLIPSIS);
                y += 18 * u - rh - 8 * u;
            }
            y += rh + 20 * u;
        }
        // the recommendation for this PC, then the settings that go with the technology picked in the two lists
        struct rec r = recommended();
        const wchar_t *g = A->gpu_name(), *gs = wcsstr(g, L"RTX ");
        if (!gs) gs = wcsstr(g, L"RX ");
        if (!gs) gs = wcsstr(g, L"Arc ");
        if (S.sr_amd != sr_amd || S.fg_amd != fg_amd)   // a pick waiting for the restart: said instead, louder
            _snwprintf(s, 200, L"Restart the game to switch to %ls upscaling with %ls frame generation", S.sr_amd ? L"AMD FSR" : L"NVIDIA DLSS", S.fg_amd ? L"AMD FSR" : L"NVIDIA DLSS");
        else {
            wchar_t hz[16] = L"";
            if (p_hz > 1) _snwprintf(hz, 16, L", %u Hz", p_hz);
            _snwprintf(s, 200, L"Recommended for %ls at %u \x00d7 %u%ls: %ls %ls, %ls Frame Generation 2x", gs ? gs : g, BW, BH, hz, r.sr_amd ? L"AMD FSR" : L"NVIDIA DLSS",
                       (r.sr_amd ? sr_names_fsr : sr_names)[r.sr], r.fg_amd ? L"AMD FSR" : L"DLSS");
        }
        if (S.sr_amd) wcscpy(s2, L"With AMD FSR: motion vectors Full, sharpness High, V-Sync On");
        else _snwprintf(s2, 200, L"With NVIDIA DLSS%ls: preset Default (%.1ls), motion vectors Full, sharpness Medium, V-Sync On", S.fg_amd ? L" and AMD FSR Frame Generation" : L"",
                        nvidia_pick + (S.sr > 0 && S.sr < 6 ? S.sr : 2));
        text(s, TINY, C_BRONZE, (int)x0, (int)(y - 8 * u), (int)x1, (int)(y + 14 * u), DT_LEFT | DT_END_ELLIPSIS);
        y += 22 * u;
        text(s2, TINY, C_BRONZE, (int)x0, (int)(y - 8 * u), (int)x1, (int)(y + 14 * u), DT_LEFT | DT_END_ELLIPSIS);
        y += 22 * u;
        y -= 4 * u;
        fill(x0, y, x1, y + 1 * u, 0, C_RULE);
        y += 10 * u;
        // the readout: the game's frame rate and the shown one (with generated frames); a note takes its place
        if (p_note) text(p_note, SMALL, C_BRONZE, (int)x0, (int)y, (int)x1, (int)(y + 26 * u), DT_LEFT | DT_END_ELLIPSIS);
        else {
            _snwprintf(s, 200, L"Game %u fps    Shown %u fps", (unsigned)(p_game_fps + 0.5), (unsigned)(p_shown_fps + 0.5));
            text(s, SMALL, C_TEXT, (int)x0, (int)y, (int)(x0 + 300 * u), (int)(y + 26 * u), DT_LEFT);
            if (fgmax && !fg_amd) text(L"Frame generation needs the game window in focus", TINY, C_DIM, (int)(x0 + 300 * u), (int)y, (int)x1, (int)(y + 26 * u), DT_RIGHT | DT_END_ELLIPSIS);
        }
        drop_list();   // over the rows below it
    }
    GdiFlush();
    // The colours become premultiplied RGBA in place: the card 96 % opaque with a bronze hairline 0.75u inside its
    // edge, a shadow 6u below it fading over 20u. Away from the card's edge (its corners' radius in, the shadow's 6u
    // at the top) every pixel has the same three numbers: worked out once, the colour then by table.
    float r = 3 * u;
    unsigned card, edge, alpha;
    uint8_t in[256];
    shade(-r, -r, &card, &edge, &alpha);   // the hairline is 0 there (it lies 0.75u inside the edge)
    for (unsigned c = 0; c < 256; c++) in[c] = (uint8_t)((c * card + 127) / 255);
    for (int yy = 0; yy < T->h; yy++)
        for (int xx = 0; xx < T->w; xx++) {
            float px = xx + 0.5f, py = yy + 0.5f;
            uint8_t *p = T->bits + ((size_t)yy * T->w + xx) * 4, b = p[0];
            if (px >= cx0 + r && px <= cx1 - r && py - 6 * u >= cy0 + r && py <= cy1 - r) {
                p[0] = in[p[2]], p[1] = in[p[1]], p[2] = in[b], p[3] = (uint8_t)alpha;
                continue;
            }
            unsigned k, e, a;
            shade(rr_dist(px, py, cx0, cy0, cx1, cy1, r), rr_dist(px, py - 6 * u, cx0, cy0, cx1, cy1, r), &k, &e, &a);
            p[0] = (uint8_t)(((p[2] * (255 - e) + (C_BRONZE >> 16 & 255) * e) / 255 * k + 127) / 255);
            p[1] = (uint8_t)(((p[1] * (255 - e) + (C_BRONZE >> 8 & 255) * e) / 255 * k + 127) / 255);
            p[2] = (uint8_t)(((b * (255 - e) + (C_BRONZE & 255) * e) / 255 * k + 127) / 255);
            p[3] = (uint8_t)a;
        }
    upload(T->bits);
}

static void draw_popup(int lines) {   // a dark card with a bronze edge on the left: a heading, the body, the key
    float u = U;
    wchar_t head[200];
    const wchar_t *body[WN_POPUP + 1], *hint = L"%ls opens the panel";
    if (t_kind == 2) {
        wcscpy(head, p_update == 1 ? L"Outdated version: a newer Attila Engine Performance Fix is installed" : L"Outdated version: Steam has a newer Attila Engine Performance Fix");
        body[0] = p_update == 1 ? L"You can keep playing with no issues. Restart the game to apply the update."
                                : L"It could not be installed by itself: close the game and run install.bat in the mod's Workshop folder.";
    } else if (t_kind == 4) {
        wcscpy(head, L"Attila Engine Performance Fix " MOD_VERSION_STR " - What's new");
        memcpy(body, WHATS_NEW, lines * sizeof *body);
        hint = L"%ls, then What's new: everything in this version";
    } else {   // the note, without "Choices made here are saved", which is about the panel
        _snwprintf(head, 200, L"%ls", p_note ? p_note : L""), head[199] = 0;
        wchar_t *cut = wcsstr(head, L" Choices made here");
        if (cut) *cut = 0;
        hint = L"%ls opens the upscaling panel";
    }
    int edge = (int)(4 * u + 0.5f), x0 = (int)(18 * u), y0 = (int)(10 * u), y1 = y0 + (int)(26 * u);
    for (int i = 0; i < T->w * T->h; i++) ((uint32_t *)T->bits)[i] = i % T->w < edge ? C_BRONZE : C_POPUP;
    text(head, SMALL, C_TEXT, x0, y0, T->w - x0, y1, DT_LEFT | DT_END_ELLIPSIS);
    for (int i = 0; i < lines; i++) y0 = y1, y1 += (int)(21 * u), text(body[i], TINY, C_DIM, x0, y0, T->w - x0, y1, DT_LEFT | DT_END_ELLIPSIS);
    _snwprintf(head, 200, hint, p_keyname);
    text(head, TINY, C_BRONZE, x0, y1, T->w - x0, y1 + (int)(24 * u), DT_LEFT | DT_END_ELLIPSIS);
    GdiFlush();
    for (uint8_t *p = T->bits, *end = p + (size_t)T->w * T->h * 4; p < end; p += 4) {   // slightly see-through, premultiplied as the panel
        uint8_t b = p[0];
        p[0] = (uint8_t)(p[2] * 235 / 255), p[1] = (uint8_t)(p[1] * 235 / 255), p[2] = (uint8_t)(b * 235 / 255), p[3] = 235;
    }
    upload(T->bits);
}

// ---- onto the frame: one triangle per picture with the viewport as the picture's rectangle. Everything this changes
// in D3D's context is read first and put back exactly: the game's context object keeps its own record of what is bound
// and skips a D3D call that record says is not needed (its shader setters compare with +0Ch / +10h first), so D3D must
// be left as that record says. The game binds shaders without class instances (every setter passes NULL, 0).
struct quad { ID3D11ShaderResourceView *srv; int x, y, w, h; };
static void blit(ID3D11RenderTargetView *target, const struct quad *q, int n) {
    ID3D11DeviceContext *c = C;
    struct { ID3D11RenderTargetView *rt[8]; ID3D11UnorderedAccessView *ua[8]; ID3D11DepthStencilView *ds; ID3D11BlendState *blend; ID3D11RasterizerState *raster;
             ID3D11DepthStencilState *depth; ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11GeometryShader *gs; ID3D11HullShader *hs; ID3D11DomainShader *dsh;
             ID3D11InputLayout *layout; ID3D11ShaderResourceView *srv; } was;
    static const UINT keep[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};   // the UAVs' counters stay as they are
    FLOAT factor[4];
    UINT mask, ref, nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE, nrt = 0, any_ua = 0;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    D3D11_PRIMITIVE_TOPOLOGY topology;
    memset(&was, 0, sizeof was);
    ID3D11DeviceContext_OMGetRenderTargets(c, 8, was.rt, &was.ds);
    for (UINT i = 0; i < 8; i++)
        if (was.rt[i]) nrt = i + 1;
    ID3D11DeviceContext_OMGetRenderTargetsAndUnorderedAccessViews(c, 0, NULL, NULL, nrt, 8 - nrt, was.ua + nrt);   // UAV slots start after the targets
    ID3D11DeviceContext_OMGetBlendState(c, &was.blend, factor, &mask);
    ID3D11DeviceContext_RSGetViewports(c, &nvp, vp);
    ID3D11DeviceContext_RSGetState(c, &was.raster);
    ID3D11DeviceContext_OMGetDepthStencilState(c, &was.depth, &ref);
    ID3D11DeviceContext_VSGetShader(c, &was.vs, NULL, NULL);
    ID3D11DeviceContext_PSGetShader(c, &was.ps, NULL, NULL);
    ID3D11DeviceContext_GSGetShader(c, &was.gs, NULL, NULL);
    ID3D11DeviceContext_HSGetShader(c, &was.hs, NULL, NULL);
    ID3D11DeviceContext_DSGetShader(c, &was.dsh, NULL, NULL);
    ID3D11DeviceContext_IAGetInputLayout(c, &was.layout);
    ID3D11DeviceContext_IAGetPrimitiveTopology(c, &topology);
    ID3D11DeviceContext_PSGetShaderResources(c, 0, 1, &was.srv);

    ID3D11DeviceContext_OMSetRenderTargets(c, 1, &target, NULL);
    ID3D11DeviceContext_OMSetBlendState(c, d_blend, NULL, ~0u);
    ID3D11DeviceContext_RSSetState(c, d_raster);
    ID3D11DeviceContext_OMSetDepthStencilState(c, d_depth, 0);
    ID3D11DeviceContext_VSSetShader(c, d_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(c, d_ps, NULL, 0);
    ID3D11DeviceContext_GSSetShader(c, NULL, NULL, 0);
    ID3D11DeviceContext_HSSetShader(c, NULL, NULL, 0);
    ID3D11DeviceContext_DSSetShader(c, NULL, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(c, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (; n--; q++) {
        D3D11_VIEWPORT v = {(FLOAT)q->x, (FLOAT)q->y, (FLOAT)q->w, (FLOAT)q->h, 0, 1};
        ID3D11DeviceContext_RSSetViewports(c, 1, &v);
        ID3D11DeviceContext_PSSetShaderResources(c, 0, 1, &q->srv);
        ID3D11DeviceContext_Draw(c, 3, 0);
    }

    for (UINT i = nrt; i < 8; i++) any_ua |= was.ua[i] != NULL;
    if (any_ua) ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews(c, nrt, was.rt, was.ds, nrt, 8 - nrt, was.ua + nrt, keep);
    else ID3D11DeviceContext_OMSetRenderTargets(c, nrt, was.rt, was.ds);
    ID3D11DeviceContext_OMSetBlendState(c, was.blend, factor, mask);
    ID3D11DeviceContext_RSSetViewports(c, nvp, vp);
    ID3D11DeviceContext_RSSetState(c, was.raster);
    ID3D11DeviceContext_OMSetDepthStencilState(c, was.depth, ref);
    ID3D11DeviceContext_VSSetShader(c, was.vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(c, was.ps, NULL, 0);
    ID3D11DeviceContext_GSSetShader(c, was.gs, NULL, 0);
    ID3D11DeviceContext_HSSetShader(c, was.hs, NULL, 0);
    ID3D11DeviceContext_DSSetShader(c, was.dsh, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(c, was.layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, topology);
    ID3D11DeviceContext_PSSetShaderResources(c, 0, 1, &was.srv);
    for (UINT i = 0; i < 8; i++) LET_GO(was.rt[i]), LET_GO(was.ua[i]);
    LET_GO(was.ds), LET_GO(was.blend), LET_GO(was.raster), LET_GO(was.depth), LET_GO(was.vs), LET_GO(was.ps), LET_GO(was.gs), LET_GO(was.hs), LET_GO(was.dsh), LET_GO(was.layout), LET_GO(was.srv);
}

// ---- a frame: the key and the mouse, then every part that shows
static void pick(int *shown, int value, void (*apply)(int)) {
    if (*shown != value) *shown = value, apply(value);
}
static int down(int vk, HWND wnd) { return (GetAsyncKeyState(vk) & 0x8000) && GetForegroundWindow() == wnd; }   // only while the game's window is in front

static void frame(ID3D11RenderTargetView *target, unsigned w, unsigned h) {
    static int key_was, lb_was;
    DWORD now = p_now = GetTickCount();
    HWND wnd = gfx_window();
    if (!(D = gfx_device())) return;
    C = gfx_context();
    if (D != p_dev || gfx_screen_no() != p_screen) {   // the first frame on this device or back buffer (a new size or window): its size and format
        ID3D11Texture2D *bb = NULL;
        D3D11_TEXTURE2D_DESC d = {0};
        IDXGISwapChain *sc = gfx_swapchain();
        if (sc && SUCCEEDED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb))) ID3D11Texture2D_GetDesc(bb, &d), ID3D11Texture2D_Release(bb);
        int same = D == p_dev;
        p_dev = D, p_screen = gfx_screen_no(), bb_w = d.Width, bb_h = d.Height, bb_format = d.Format, p_ok = 1;
        static int devices;   // the display changes step by step in the log, as the old panel wrote them ("Run in Window" crashed in 7.4)
        if (devices++ < 20) say("game swapchain %d: %ux%u", devices, bb_w, bb_h);
        const char *state = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? NULL : "NOT available (back buffer format or GPU objects)";
        if (p_first) say("F8 panel (Culling, What's new) %s over the game's frames", state ? state : "ready");
        else say("F8 panel: %s (display settings changed, %ux%u) - panel moved to it%s", same ? "the game's screen changed" : "the game made a new D3D11 device", bb_w,
                 bb_h, state ? ", NOT available there" : "");
        p_first = 0;
    }
    if (!target) w = bb_w, h = bb_h;
    if (!p_ok || (!target && bb_format != DXGI_FORMAT_R8G8B8A8_UNORM) || !w || !h) return;
    if (w != BW || h != BH) drop(), BW = w, BH = h, U = h / 1080.0f, p_nbtn = 0;   // every size is in u: the panel follows the frame's size

    int key = down(p_key, wnd), lb = p_open && down(VK_LBUTTON, wnd), over = 0, hover = -1;
    if (key && !key_was) p_open = !p_open, lb = p_open && down(VK_LBUTTON, wnd), lb_was = lb, P[PANEL].dirty = 1;   // a button held while it opens is no click
    key_was = key;
    if (p_open) {
        POINT m;
        RECT cr;
        int mx = 0, my = 0, click = lb && !lb_was;
        place();
        if (GetCursorPos(&m) && ScreenToClient(wnd, &m) && GetClientRect(wnd, &cr) && cr.right > 0 && cr.bottom > 0) {
            mx = m.x * (int)BW / cr.right - p_x, my = m.y * (int)BH / cr.bottom - p_y;   // in the panel's picture
            over = mx >= cx0 && my >= cy0 && mx < cx1 && my < cy1;
        }
        for (int i = p_nbtn - 1; over && i >= 0 && hover < 0; i--)
            if (p_btn[i].on && mx >= p_btn[i].x0 && mx < p_btn[i].x1 && my >= p_btn[i].y0 && my < p_btn[i].y1) hover = i;
        if (click && p_drop >= 0 && (hover < 0 || p_btn[hover].row != p_drop)) p_drop = -1, P[PANEL].dirty = 1;   // a click anywhere else closes the list
        if (click && hover >= 0) {
            int row = p_btn[hover].row, v = p_btn[hover].value;
            if (row >= R_UPSCALER && row <= R_FGTECH && v < 0) p_drop = p_drop == row ? -1 : row;
            else if (row >= R_UPSCALER && row <= R_FGTECH) {   // a pick from the list: DLSS frame generation needs DLSS upscaling
                int sr = row == R_UPSCALER ? v : S.sr_amd, fg = sr || (row == R_FGTECH ? v : S.fg_amd);
                p_drop = -1;
                if (sr != S.sr_amd || fg != S.fg_amd) S.sr_amd = sr, S.fg_amd = fg, A->tech(sr, fg);
            } else if (row == R_DEFAULTS && p_page) pick(&p_cull, 0, culling_pick);
            else if (row == R_DEFAULTS) {   // every choice to the recommendation, as if clicked; the FPS counter stays
                struct rec r = recommended();
                pick(&S.sr, r.sr, A->sr), pick(&S.fg, A->fg_max() ? 1 : 0, A->fg);
                if (S.motion >= 0) pick(&S.motion, 1, A->motion);   // Full for everyone
                pick(&S.cap, 1, A->cap), pick(&S.preset, 0, A->preset), pick(&S.sharp, r.sr_amd ? 3 : 2, A->sharp);   // sharpness High with AMD FSR, Medium with DLSS
                if (S.vsync_ok) pick(&S.vsync, 1, A->vsync);
                if (r.sr_amd != S.sr_amd || r.fg_amd != S.fg_amd) S.sr_amd = r.sr_amd, S.fg_amd = r.fg_amd, A->tech(r.sr_amd, r.fg_amd);
                p_drop = -1;
            } else if (row == R_TO_CULLING) p_page = 1, p_drop = -1;
            else if (row == R_TO_NEW) p_back = p_page, p_page = 2, p_drop = -1;
            else if (row == R_BACK) p_page = p_page == 2 ? p_back : 0, p_drop = -1;
            else if (row == R_CULL) pick(&p_cull, v, culling_pick);
            else if (row == R_MOTION) pick(&S.motion, 1 - v, A->motion);
            else {
                int *const shown[] = {[R_SR] = &S.sr, [R_FG] = &S.fg, [R_CAP] = &S.cap, [R_PRESET] = &S.preset, [R_SHARP] = &S.sharp, [R_VSYNC] = &S.vsync, [R_FPS] = &S.fps_corner};
                void (*const apply[])(int) = {[R_SR] = A->sr, [R_FG] = A->fg, [R_CAP] = A->cap, [R_PRESET] = A->preset, [R_SHARP] = A->sharp, [R_VSYNC] = A->vsync, [R_FPS] = A->fps};
                pick(shown[row], v, apply[row]);
            }
            P[PANEL].dirty = P[COUNTER].dirty = 1;
            place();   // the page may be another now
        }
    }
    if (hover != p_hover) p_hover = hover, P[PANEL].dirty = 1;
    lb_was = lb, p_block = p_open && over;

    int counter = A && S.fps_corner && p_shown_fps > 0, label = g_fgp_menu_label && g_fgp_menu_label(), ok = 1, n = 0;
    if (p_open) t_queue = 0;   // the panel says all of it
    if (!t_show && t_queue) t_kind = t_queue & 2 ? 2 : t_queue & 4 ? 4 : 1, t_queue &= ~t_kind, t_show = P[POPUP].dirty = 1, t_start = now;   // a newer version first, then What's new, then a note
    if (t_show && (p_open || now - t_start >= 20000)) t_show = 0;   // 20 s of wall clock
    if (!(p_open | counter | label | t_show) && !d_vs) return;      // nothing shows and nothing is held: the usual frame ends here

    struct quad q[PICTURES];
    int cw = (int)(130 * U), ch = (int)(24 * U), mg = (int)(12 * U), lw = (int)(220 * U), lh = (int)(40 * U);
    if (counter && (ok = picture(COUNTER, cw, ch))) {   // "G / S fps" in its corner, once frame generation shows more than the game renders
        if (T->dirty) {
            wchar_t s[48];
            memset(T->bits, 0, (size_t)cw * ch * 4);
            _snwprintf(s, 48, p_shown_fps > p_game_fps * 1.2 ? L"%u / %u fps" : L"%u fps", (unsigned)(p_game_fps + 0.5), (unsigned)(p_shown_fps + 0.5));
            text(s, COUNT, C_WHITE, (int)(4 * U), 0, cw - (int)(4 * U), ch, S.fps_corner & 1 ? DT_LEFT : DT_RIGHT);
            outlined(255), T->dirty = 0;
        }
        q[n++] = (struct quad){T->srv, S.fps_corner & 1 ? mg : (int)BW - cw - mg, S.fps_corner <= 2 ? mg : (int)BH - ch - mg, cw, ch};
    }
    if (ok && label && (ok = picture(LABEL, lw, lh))) {   // top right, under both lines of the game's own version text (and under a counter there)
        if (T->dirty) {
            memset(T->bits, 0, (size_t)lw * lh * 4);
            text(L"Engine Fix " MOD_VERSION_STR, MENU, C_WHITE, 0, 0, lw - (int)(2 * U), lh / 2, DT_RIGHT);
            text(L"by JGdaCaesar", MENU, C_WHITE, 0, lh / 2, lw - (int)(2 * U), lh, DT_RIGHT);
            outlined(230), T->dirty = 0;   // a little under white, as the game's text
        }
        // 70: 46 cleared the game's two version lines (4K, 2026-11-22); one line more (24) for a mod's line under them (1212, 2026-11-30)
        q[n++] = (struct quad){T->srv, (int)BW - lw - (int)(10 * U), (int)(70 * U) + (counter && S.fps_corner == 2 ? ch + (int)(2 * U) : 0), lw, lh};
    }
    int lines = t_kind == 2 ? 1 : t_kind == 4 ? (WN_N < WN_POPUP ? WN_N : WN_POPUP) : 0;
    if (ok && t_show && (ok = picture(POPUP, (int)(760 * U), (int)((10 + 26 + lines * 21 + 24 + 8) * U)))) {   // top middle
        if (T->dirty) draw_popup(lines), T->dirty = 0;
        q[n++] = (struct quad){T->srv, ((int)BW - T->w) / 2, (int)(BH * 0.06f), T->w, T->h};
    }
    if (ok && p_open) {
        static unsigned parts0, skipped0, forced0;
        static DWORD t0;
        if (p_page == 1 && p_cull_ok && now - t0 >= 500) {   // what the cull does right now: the share of the last half second
            unsigned parts, skipped, forced = partcull_forced();
            partcull_counts(&parts, &skipped);
            if (!t0 || now - t0 >= KEEP_MS) {   // the page was closed: a number from then is not "right now"
                if (c_have) c_have = 0, P[PANEL].dirty = 1;
            } else if (parts > parts0) {        // no part drawn in that time (campaign map): the last number stays, as in the old panel
                int skip = (int)(100.0f * (skipped - skipped0) / (parts - parts0) + 0.5f), f = (int)(100.0f * (forced - forced0) / (parts - parts0) + 0.5f);
                if (!c_have || skip != c_skip || f != c_forced) c_have = 1, c_skip = skip, c_forced = f, P[PANEL].dirty = 1;
            }
            parts0 = parts, skipped0 = skipped, forced0 = forced, t0 = now;
        }
        if (!p_page && !p_hz) {   // the screen's refresh rate, once, for the recommendation
            MONITORINFOEXW mi = {.cbSize = sizeof mi};
            DEVMODEW dm = {.dmSize = sizeof dm};
            p_hz = GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                   dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 1;
        }
        if ((ok = picture(PANEL, p_w, p_h))) {
            if (T->dirty) draw_panel(), T->dirty = 0;
            q[n++] = (struct quad){T->srv, p_x, p_y, p_w, p_h};
        }
    }
    if (!ok) {   // a picture could not be made: said once, and nothing more on this device
        p_ok = 0, drop();
        say("F8 panel (Culling, What's new) NOT available (back buffer format or GPU objects) over the game's frames");
        return;
    }
    if (n) {
        ID3D11Texture2D *bb = NULL;   // the back buffer and its view for this frame only: neither is kept, so nothing of the panel keeps the swap chain
        D3D11_RENDER_TARGET_VIEW_DESC d = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM};
        if (target) ID3D11RenderTargetView_AddRef(target), ID3D11RenderTargetView_GetDesc(target, &d);
        else if (gfx_swapchain() && SUCCEEDED(IDXGISwapChain_GetBuffer(gfx_swapchain(), 0, &IID_ID3D11Texture2D, (void **)&bb))) {
            ID3D11Device_CreateRenderTargetView(D, (ID3D11Resource *)bb, NULL, &target);
            ID3D11Texture2D_Release(bb);
        }
        if (target && d.Format == DXGI_FORMAT_R8G8B8A8_UNORM) blit(target, q, n);
        if (target) ID3D11RenderTargetView_Release(target);
    }
    int held = 0;   // what has not shown for a while is let go; with the last picture everything
    for (int i = 0; i < PICTURES; i++) {
        if (P[i].srv && now - P[i].shown >= KEEP_MS) picture_free(&P[i]);
        held |= P[i].srv != NULL;
    }
    if (!held) drop();
}

void panel_draw(struct ID3D11RenderTargetView *target, unsigned width, unsigned height) { p_drawn = 1, frame(target, width, height); }

// The loader's Present. A present inside a present (another program's message pump under DXGI's call) is passed on
// undrawn; so is the one after panel_draw().
static HRESULT(STDMETHODCALLTYPE *game_present)(IDXGISwapChain *, UINT, UINT);
static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain *sc, UINT sync, UINT flags) {
    static int inside;
    if (!inside++ && !p_drawn) frame(NULL, 0, 0);
    p_drawn = 0;
    HRESULT hr = game_present(sc, sync, flags);
    inside--;
    return hr;
}

// The game's mouse events (SDL_Event: type +0, button +10h): as they are, but on the open panel a button pressed
// there, its release and the wheel do not reach the game.
static GAME_CALL void (*game_mouse)(const uint8_t *event);
GAME_CALL static void on_mouse(const uint8_t *e) {
    uint32_t type = *(const uint32_t *)e;
    uint8_t bit = (uint8_t)(1u << (e[0x10] & 7));
    if (type == 0x401 && p_block) p_held |= bit;                           // pressed on the panel
    else if (type == 0x402 && (p_held & bit)) p_held &= (uint8_t)~bit;     // its release
    else if (type != 0x403 || !p_block) game_mouse(e);                     // the wheel on the panel is ours too
}

static void *volatile *s_ui(const uint8_t *mov, unsigned len) { return (void *volatile *)(mov + len + *(const int32_t *)(mov + 3)); }   // a mov's rip-relative operand
int panel_install(void) {
    if (!gfx_on_device_gone(device_gone) || !(game_present = gfx_wrap_sc(GFX_SC(Present), (void *)present))) return say("F8 panel: not available (no frame point)"), 0;
    uint8_t *set = site(&S_panel_ui_set), *clear = site(&S_panel_ui_clear);
    if (set && clear && s_ui(set, 7) == s_ui(clear, 11)) g_s_ui = s_ui(set, 7), g_fgp_menu_label = menus_up;
    uint8_t *call = site(&S_panel_mouse_call), *mouse = site(&S_panel_on_mouse);
    if (!call || !mouse || call_target(call + 0x11) != mouse) return say("F8 panel: clicks on the open panel reach the game too (the game's mouse events are not the known code)"), 2;
    game_mouse = (GAME_CALL void (*)(const uint8_t *))(void *)mouse;
    call_to(call + 0x11, (void *)on_mouse);
    return 1;
}
