// The upscaling add-on's game side on 64-bit ("Upscaling and Framegen for Attila"): with <game>\FrameBridge\helper64.exe
// present and not switched off, the game's 3D scene is drawn at the render size the player picked with a sub-pixel shift
// each frame, handed to the helper where the UI starts (the HUD-less point), and the helper's DLSS / FSR picture and
// generated frames are what the player sees. Also FrameBridge\settings.txt and the F8 panel's upscaling page. The
// 32-bit add-on's design (rewrite/enginefix32/src/addon.c), on the 64-bit game and Sol's loader (notes/addon.md):
// - The game draws through Sol's DirectX 11 back end, which makes every D3D11 call through the device, context and swap
//   chain gfx.c hands it: the add-on's D3D hooks are wrappers of those (gfx.h), never Windows' own tables.
// - Every view of a frame is drawn by SCENE_VIEW::process (95 of the 111 view tables; every view the add-on tells apart
//   among them). The UI is drawn by the three views whose draw (table +178h) calls pr_render_sprites: the entry of the
//   first of them in a frame is the HUD-less point. The main view's camera comes through set_shared_camera, its matrix
//   from the game's own CAMERA::view_projection().
// - The loader's back end: one viewport and one sampler / constant buffer slot per call, constant buffers sent by
//   UpdateSubresource of the whole buffer, its own back buffer texture copied into the swap chain's buffer at present.
//@ ad_process   0x30CE1C0 0x94    SCENE_VIEW::process(view, ctx, viewport, target, face, bool, bool): detour over push rbp; push r15; push r14
//@ ad_camera    0x30C55C0 0x1F    DEFERRED_PIPELINE_STATE::set_shared_camera(this, CAMERA const&, shader, SCENE_VIEW*): the same 5 bytes; arguments rdi, rsi, rdx, rcx
//@ ad_spare     0x30C5359 0x5     begin_render's call of set_shared_camera for the scene's spare GBUFFER_VIEW (scene + 518h): its cameras are not the main view's
//@ ad_viewproj  0x7501A0 0x166    UTILITYLIB::CAMERA::view_projection() const: the matrix by hidden pointer (rdi), the camera rsi
//@ ad_ui_a      0x30DCE90 0x22    UI3D_ALPHA_OVERLAY_VIEW::draw: pr_render_sprites(ctx, 3)
//@ ad_ui_alt    0x30DBE90 0x36    UI_ALTERNATE_VIEW::draw: pr_render_sprites(ctx, 2)
//@ ad_ui        0x30DDF70 0x15D   UI_OVERLAY_VIEW::draw: pr_render_sprites(ctx, 0)
//@ ad_vt_main   0x3301C20 0x7     GBUFFER_VIEW's constructor: mov qword [rbx], its table
//@ ad_vt_pre1   0x3304619 0x7     GRASS_PREFILL_VIEW's constructor
//@ ad_vt_pre2   0x3304459 0x7     GRASS_VIEW's constructor
//@ ad_vt_pre3   0x30F6F1F 0x7     ZPREFILL_VIEW's constructor
//@ ad_vt_fx     0x30B3239 0x7     SCENE::deferred_alpha_view: DEFERRED_ALPHA_VIEW's table (the transparent effects)
//@ ad_vt_ovl    0x313A8D1 0x7     SEA::COLOUR_OVERLAY_VIEW's constructor: mov qword [r15], its table
#include "addon.h"
#include "parts.h"
#include "gfx.h"
#include "panel.h"
#include <stdio.h>
#include "addon.sites.h"
#include "../../32bit/src/addon.bc.h"

#define TYPE(itf, m) __typeof__(((itf##Vtbl *)0)->m)   // a method's type from d3d11.h / dxgi.h
#define NEXT(slot, fn) gfx_wrap(GFX_CTX(slot), (void *)(fn))

// ---------------------------------------------------------------------------------------------------------------- state
static int g_state;                  // 0 not started, 1 running, 2 off for the session (no way back: the player restarts)
static int g_failed;                 // the start failed: the panel says so over the game's own frames
static int g_motion, g_motion_ok;    // the motion pass is set up; it was this session
static int g_switch;                 // a new helper after this frame's present (technology pick, lost fences)
static wchar_t g_fb[MAX_PATH];       // <game>\FrameBridge
static HWND g_game_wnd, g_child;     // the window the helper presents into; the loader's swap chain's window (child of it)
static int g_child_shown;
static IDXGISwapChain1 *g_hid;       // the loader's swap chain while it is on the hidden child (the real one)
static UINT g_w, g_h;                // back buffer size at the start
static DWORD g_tid;                  // the loader's drawing thread: the one that presents
static unsigned g_n;                 // frames (presents) since the install

// settings.txt (the 32-bit add-on's: text, order and defaults are the contract with its helper package)
static const char *const SR_K[6] = {"off", "dlaa", "quality", "balanced", "performance", "ultra_performance"};
static const char *const FG_K[4] = {"off", "2x", "3x", "4x"};
static const char *const MV_K[2] = {"camera_only", "per_object"};
static const char *const CAP_K[5] = {"off", "auto", "60", "90", "120"};
static const unsigned CAP_FPS[5] = {0, 0, 60, 90, 120};
static const char *const PRESET_K[5] = {"default", "j", "k", "l", "m"};
static const unsigned PRESET_NGX[5] = {0, 10, 11, 12, 13};
static const char *const SHARP_K[4] = {"off", "low", "medium", "high"};
static const float SHARP_CON[4] = {0, 0.42f, 0.66f, 0.87f};
static const char *const VSYNC_K[2] = {"off", "on"};
static const char *const FPS_K[5] = {"off", "top_left", "top_right", "bottom_left", "bottom_right"};
static const char *const KEY_K[18] = {"f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12", "insert", "delete", "home", "end", "pause", "page_up"};
static const int KEY_VK[18] = {VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12, VK_INSERT, VK_DELETE, VK_HOME, VK_END, VK_PAUSE, VK_PRIOR};
static const wchar_t *const KEY_NAME[18] = {L"F1", L"F2", L"F3", L"F4", L"F5", L"F6", L"F7", L"F8", L"F9", L"F10", L"F11", L"F12", L"Insert", L"Delete", L"Home", L"End", L"Pause", L"Page Up"};
static const char *const TECH_K[4] = {"auto", "fsr", "dlss", "mixed"};
static const unsigned TECH_FGB[4] = {1, 2, 1, 3};   // what the helper is told: dlss is handed over as auto
static struct { int sr, fg, mv, cap, preset, sharp, vsync, fps, key, tech; } S = {2, 1, 1, 1, 0, 2, 1, 0, 7, 0};
static int g_sharp_auto;             // sharpness still the default: High once AMD FSR is known to upscale
static unsigned g_refresh, g_cap_fps;

// the glue
static UINT g_rw, g_rh;              // render size (= the screen with SR off or DLAA)
static float g_jx, g_jy;
static int g_jit_on;                 // this frame is scaled / jittered and the HUD-less point has not come yet
static int g_frame_scaled;           // the same, for the whole frame
static int g_jit_cur, g_jit_drawn;   // a jittered viewport is applied now; this frame has drawn with one
static int g_scene_last, g_hud_this;   // the previous frame had a HUD-less point; this one has
static int g_depth_bad;              // the game's depth cannot be copied (MSAA): no upscaling this session
static unsigned g_hud_frame = ~0u, g_vp_frame = ~0u, g_depth_frame = ~0u;
static float g_vp[16];               // this frame's main-view view-projection
static ID3D11Resource *g_depth;      // the main view's depth target this frame (one reference)
static ID3D11Resource *g_bb;         // the loader's back buffer texture: the source of its copy into the swap chain (one reference)

// ------------------------------------------------------------------------------------------------------ the game's sites
enum { V_MAIN, V_PRE1, V_PRE2, V_PRE3, V_FX, V_OVL, VIEWS };
static const void *g_vt[VIEWS], *g_ui[3];
static const void *g_stk[32];        // the views being drawn, innermost last
static unsigned g_sp;
static const uint8_t *g_spare_ret;   // the return address of the spare view's camera call
static GAME_CALL void (*t_process)(void *, void *, const void *, void *, uint32_t, uint32_t, uint32_t);
static GAME_CALL void (*t_cam)(void *, const void *, void *, const void *);
static GAME_CALL void (*g_viewproj)(float *, const void *);

static int render_thread(void) { return GetCurrentThreadId() == g_tid; }
static const void *view_now(void) { return g_sp && g_sp <= 32 ? g_stk[g_sp - 1] : NULL; }
static int overlay_view(void) { return view_now() == g_vt[V_OVL]; }   // water battles' markers and foam stay full size (32-bit AL 128)

// ------------------------------------------------------------------------------------------------------------- settings
static int value(const char *text, const char *key, const char *const *names, int n, int fallback) {
    const char *v = strstr(text, key);
    if (!v) return fallback;
    v += strlen(key);
    for (int i = n; i-- > 0;) {
        size_t l = strlen(names[i]);
        if (!strncmp(v, names[i], l) && (!v[l] || strchr("\r\n \t", v[l]))) return i;
    }
    return fallback;
}
static int file_text(const wchar_t *name, char *text, DWORD cap) {   // up to cap - 1 bytes; 0: no such file
    wchar_t p[MAX_PATH];
    DWORD got = 0;
    _snwprintf(p, MAX_PATH, L"%ls\\%ls", g_fb, name);
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    memset(text, 0, cap);
    if (f == INVALID_HANDLE_VALUE) return 0;
    ReadFile(f, text, cap - 1, &got, NULL);
    CloseHandle(f);
    return 1;
}
static void settings_save(void) {
    char t[3000];
    wchar_t p[MAX_PATH];
    DWORD n = (DWORD)_snprintf(t, sizeof t,
        "# DLSS add-on settings. The panel in game (F8, see panel_key) changes and saves them.\r\n"
        "# super_resolution: off, dlaa, quality, balanced, performance, ultra_performance\r\n"
        "# frame_generation: off, 2x, 3x, 4x (limited to what your GPU allows)\r\n"
        "# motion_vectors: per_object (Full: soldiers, horses, trees and grass, the default), camera_only (Fast: for weaker CPUs in very big battles)\r\n"
        "# frame_cap: off, auto, 60, 90, 120 (rendered frames; auto: the screen's refresh rate / the frames shown per\r\n"
        "#            rendered frame with frame generation on, e.g. 120 at 2x on a 240 Hz screen)\r\n"
        "# dlss_preset: default, j, k, l, m (NVIDIA's DLSS model; default: K for DLAA / Quality / Balanced, M for\r\n"
        "#              Performance, L for Ultra Performance)\r\n"
        "# sharpness: off, low, medium, high (sharpening of the DLSS output, as games with DLSS built in have)\r\n"
        "# vsync: on, off (on: frames are shown at the screen's refresh rate, no tearing; off: no cap, but they may tear)\r\n"
        "# fps_counter: off, top_left, top_right, bottom_left, bottom_right (rendered / shown frames per second)\r\n"
        "# panel_key: the key that opens this panel in game: f1 ... f12, insert, delete, home, end, pause, page_up (default f8)\r\n"
        "# addon: on, off (off: the add-on does nothing at all from the next game start; set on again to use it)\r\n"
        "# technology: auto, dlss, mixed, fsr (auto: NVIDIA DLSS where your GPU has it, AMD FSR for the rest; mixed: DLSS upscaling + AMD FSR frame generation; fsr: AMD FSR for both)\r\n"
        "super_resolution=%s\r\nframe_generation=%s\r\nmotion_vectors=%s\r\nframe_cap=%s\r\ndlss_preset=%s\r\nsharpness=%s\r\nvsync=%s\r\n"
        "fps_counter=%s\r\npanel_key=%s\r\ntechnology=%s\r\naddon=on\r\nversion=5\r\n",
        SR_K[S.sr], FG_K[S.fg], MV_K[S.mv], CAP_K[S.cap], PRESET_K[S.preset], SHARP_K[S.sharp], VSYNC_K[S.vsync], FPS_K[S.fps], KEY_K[S.key], TECH_K[S.tech]);
    _snwprintf(p, MAX_PATH, L"%ls\\settings.txt", g_fb);
    HANDLE f = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD w = 0;
    if (f == INVALID_HANDLE_VALUE || !WriteFile(f, t, n, &w, NULL) || w != n) say("DLSS settings: %ls not writable - choices not saved", p);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
}

// ------------------------------------------------------------------------------------------------------------ the panel
static void show(void) {
    unsigned srb = fgb_sr_backend(), fgb = fgb_fg_backend();
    struct panel_state s = {
        .sr = S.sr, .fg = S.fg, .motion = g_motion_ok || !g_state ? S.mv : !g_failed && !fgb_fg_max() ? -2 : -1,
        .cap = S.cap, .cap_fps = g_cap_fps, .preset = S.preset, .presets_ok = fgb_helper_has_presets(), .sharp = S.sharp,
        .vsync = S.vsync, .vsync_ok = fgb_helper_has_vsync(), .vsync_driver = fgb_driver_vsync() >= 2 ? fgb_driver_vsync() : 0,
        .fps_corner = S.fps, .sr_amd = S.tech == 1 || (S.tech == 0 && srb == 2), .fg_amd = S.tech == 1 || S.tech == 3 || (S.tech == 0 && fgb == 2)};
    panel_state(&s);
}
// render size per mode: off and DLAA the screen, then Quality 2/3, Balanced 0.58, Performance 1/2, Ultra Performance
// 1/3 of each side, rounded down to even
static void sr_set(int mode) {
    static const float scale[6] = {1, 1, 2.0f / 3, 0.58f, 0.5f, 1.0f / 3};
    if (g_depth_bad) mode = 0;
    S.sr = mode;
    g_rw = mode > 1 ? (UINT)(g_w * scale[mode]) & ~1u : g_w;
    g_rh = mode > 1 ? (UINT)(g_h * scale[mode]) & ~1u : g_h;
    fgb_set_sr(mode != 0, g_rw, g_rh);
}
// the frame cap on rendered frames, through the helper's limiter (Auto: the screen's rate / frames shown per rendered one)
static void cap_apply(void) {
    unsigned per = (unsigned)S.fg + 1;
    g_cap_fps = S.cap == 1 ? (S.fg && g_refresh ? g_refresh / per : 0) : CAP_FPS[S.cap];
    fgb_set_frame_limit(g_cap_fps ? (1000000 + g_cap_fps * per - 1) / (g_cap_fps * per) : 0);   // microseconds per shown frame, rounded up
    if (g_cap_fps) say("frame cap %s: %u rendered fps, %u shown (screen %u Hz, frame generation %ux)", CAP_K[S.cap], g_cap_fps, g_cap_fps * per, g_refresh, per);
    else say("frame cap %s: none%s", CAP_K[S.cap], S.cap == 1 ? (g_refresh ? " (frame generation off)" : " (screen rate unknown)") : "");
}
static void p_sr(int mode) {
    static const char *const names[6] = {"off", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
    sr_set(mode >= 0 && mode < 6 ? mode : 0);
    say("settings panel: super resolution %s, render %ux%u", names[S.sr], g_rw, g_rh);
    settings_save();
}
static void p_fg(int n) {
    S.fg = n >= 0 && n < 4 ? n : 0;
    fgb_set_fg((unsigned)S.fg);
    say("settings panel: frame generation %s", FG_K[S.fg]);
    cap_apply();
    show();
    settings_save();
}
static void p_motion(int on) {
    S.mv = on != 0;
    if (g_motion) fgm_set_enabled(S.mv);
    say("settings panel: per-object motion %s", S.mv ? "on" : "off");
    settings_save();
}
static void p_cap(int c) { S.cap = c >= 0 && c < 5 ? c : 1; cap_apply(); show(); settings_save(); }
static void p_preset(int c) {
    S.preset = c >= 0 && c < 5 ? c : 0;
    fgb_set_preset(PRESET_NGX[S.preset]);
    say("settings panel: DLSS preset %s", PRESET_K[S.preset]);
    settings_save();
}
static void p_sharp(int c) {
    S.sharp = c >= 0 && c < 4 ? c : 2;
    fgb_set_sharpness(SHARP_CON[S.sharp]);
    say("settings panel: sharpness %s", SHARP_K[S.sharp]);
    settings_save();
}
static void p_vsync(int on) {
    S.vsync = on != 0;
    fgb_set_vsync(S.vsync);
    say("settings panel: V-Sync %s", VSYNC_K[S.vsync]);
    settings_save();
}
static void p_fps(int corner) {
    S.fps = corner >= 0 && corner < 5 ? corner : 0;
    say("settings panel: frame-rate counter %s", FPS_K[S.fps]);
    settings_save();
}
static void p_tech(int sr_amd, int fg_amd) {   // a helper that can be replaced switches now, else from the next start
    S.tech = sr_amd ? 1 : fg_amd ? 3 : 2;
    g_switch = g_state == 1 && fgb_can_restart();
    say("settings panel: technology %s (%s)", TECH_K[S.tech], g_switch ? "switching now" : "from the next game start");
    settings_save();
}
static unsigned p_rw(void) { return g_rw; }
static unsigned p_rh(void) { return g_rh; }
static const wchar_t *p_gpu(void) { const wchar_t *n = fgb_gpu_name(); return n ? n : L""; }
static const struct panel_addon PANEL = {p_sr, p_fg, p_motion, p_cap, p_preset, p_sharp, p_vsync, p_fps, p_tech, p_rw, p_rh,
                                         fgb_fg_max, fgb_sr_backend, fgb_fg_backend, fgb_gpu_caps, p_gpu};

// ----------------------------------------------------------------------------------------------------------- viewports
// Attila builds its shader camera from position / look-at / FOV, so the jitter is a viewport offset, and below native
// size every whole viewport of a target of the screen's size or a power-of-two part of it shrinks by the render scale:
// the scene lands in the top-left render_w x render_h of each such target.
static struct { void *view; UINT w, h; } g_tv[2];   // render target 0 and the depth target as the loader bound them (one reference each)
static int g_dss_depth = 1;
static D3D11_VIEWPORT g_lvp, g_avp;   // the loader's last viewport; what D3D holds now
static int g_have_lvp;

static ID3D11Resource *view_resource(void *view) {
    ID3D11Resource *r = NULL;
    if (view) ID3D11View_GetResource((ID3D11View *)view, &r);
    return r;
}
static void tsize(int i, void *view) {   // a reference is held so that another view at the same address cannot inherit the answer
    if (view == g_tv[i].view) return;
    if (g_tv[i].view) ID3D11View_Release((ID3D11View *)g_tv[i].view);
    g_tv[i].view = view, g_tv[i].w = g_tv[i].h = 0;
    if (!view) return;
    ID3D11View_AddRef((ID3D11View *)view);
    ID3D11Resource *r = view_resource(view);
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    if (r) ID3D11Resource_GetType(r, &dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc((ID3D11Texture2D *)r, &d);
        g_tv[i].w = d.Width, g_tv[i].h = d.Height;
    }
    if (r) ID3D11Resource_Release(r);
}
static UINT tw(void) { return g_tv[0].view ? g_tv[0].w : g_tv[1].w; }   // the bound target's size: render target 0, else the depth target
static UINT th(void) { return g_tv[0].view ? g_tv[0].h : g_tv[1].h; }
static int screen_part(void) {   // the bound target is the screen / k, k = 1, 2, 4, 8
    for (UINT k = 1; k <= 8; k *= 2)
        if (g_w % k == 0 && g_h % k == 0 && tw() == g_w / k && th() == g_h / k) return (int)k;
    return 0;
}
static D3D11_VIEWPORT vp_want(const D3D11_VIEWPORT *game) {
    D3D11_VIEWPORT v = *game;
    g_jit_cur = 0;
    if (!g_jit_on || overlay_view()) return v;
    int k = screen_part();
    int whole = k && v.TopLeftX == 0 && v.TopLeftY == 0 && v.Width == (float)tw() && v.Height == (float)th();
    if (whole && (g_rw != g_w || g_rh != g_h)) v.Width = (float)g_rw / k, v.Height = (float)g_rh / k;
    if (whole && k == 1 && g_tv[1].w == g_w && g_tv[1].h == g_h && g_dss_depth) v.TopLeftX += g_jx, v.TopLeftY += g_jy, g_jit_cur = 1;
    return v;
}
static void vp_apply(int force) {   // the loader's viewport as it should be now
    if (!g_have_lvp) return;
    D3D11_VIEWPORT v = vp_want(&g_lvp);
    if (!force && !memcmp(&v, &g_avp, sizeof v)) return;
    ID3D11DeviceContext_RSSetViewports(gfx_context(), 1, &v);
    g_avp = v;
}
static TYPE(ID3D11DeviceContext, RSSetViewports) n_rsvp;
static void STDMETHODCALLTYPE w_rsvp(ID3D11DeviceContext *c, UINT n, const D3D11_VIEWPORT *v) {
    if (n != 1 || !v || !render_thread()) { n_rsvp(c, n, v); return; }
    g_lvp = *v, g_have_lvp = 1;
    D3D11_VIEWPORT w = g_state == 1 ? vp_want(v) : *v;
    n_rsvp(c, 1, &w);
    g_avp = w;
}

// ------------------------------------------------------------------------------------- the pixel shaders' camera block
// The game's lighting, decal, SSAO, fog and water shaders turn SV_Position into ndc with the SCREEN's size and then use
// camera_VS_PS (576 bytes, pixel constant buffer 0). While the scene is scaled or jittered pixel shaders get a patched
// copy of the block (the 32-bit cam_patch, proved there to < 0.002 px); vertex shaders keep the game's.
static void cam_patch(float *f, UINT w, UINT h, UINT rw, UINT rh, float jx, float jy) {
    float sx = (float)w / rw, sy = (float)h / rh, ox = sx - 1 - 2 * jx / rw, oy = 1 - sy + 2 * jy / rh;
    for (int m = 0; m < 2; m++) {   // inverse_projection (float 68), inv_view_projection (84): rows r_i -> r_i * S
        float *r = f + (m ? 84 : 68);
        for (int i = 0; i < 4; i++, r += 4) r[3] += r[0] * ox + r[1] * oy, r[0] *= sx, r[1] *= sy;
    }
    for (int m = 0; m < 2; m++) {   // projection (20), view_projection (36): rows x, y -> S^-1 * M
        float *x = f + (m ? 36 : 20), *y = x + 4, *w4 = x + 12;
        for (int j = 0; j < 4; j++) x[j] = (x[j] - ox * w4[j]) / sx, y[j] = (y[j] - oy * w4[j]) / sy;
    }
}
// one entry per game buffer (a reference held: a freed address can come back as another buffer); full: an entry only
// the table still holds is reused
static struct cam { ID3D11Buffer *game, *ours; int valid; float src[144]; } g_cam[8];
static ID3D11Buffer *g_ps0, *g_ps0_bound;   // the loader's pixel constant buffer 0 (one reference), what D3D holds in slot 0

static struct cam *cam_find(ID3D11Resource *r, int add) {
    for (int i = 0; i < 8; i++)
        if (r && (ID3D11Resource *)g_cam[i].game == r) return &g_cam[i];
    if (!add || !r) return NULL;
    D3D11_RESOURCE_DIMENSION dim;
    D3D11_BUFFER_DESC d;
    ID3D11Resource_GetType(r, &dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return NULL;
    ID3D11Buffer_GetDesc((ID3D11Buffer *)r, &d);
    if (d.ByteWidth != 576 || !(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return NULL;
    struct cam *e = NULL;
    for (int i = 0; i < 8 && !e; i++)
        if (!g_cam[i].game) e = &g_cam[i];
        else if (g_cam[i].game != g_ps0) {
            ID3D11Buffer_AddRef(g_cam[i].game);
            if (ID3D11Buffer_Release(g_cam[i].game) == 1) ID3D11Buffer_Release(g_cam[i].game), g_cam[i].game = NULL, e = &g_cam[i];
        }
    D3D11_BUFFER_DESC od = {576, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (!e || (!e->ours && FAILED(ID3D11Device_CreateBuffer(gfx_device(), &od, NULL, &e->ours)))) return NULL;
    ID3D11Buffer_AddRef((ID3D11Buffer *)r);
    e->game = (ID3D11Buffer *)r, e->valid = 0;
    return e;
}
static void cam_write(struct cam *e, const void *src) {
    if (src != e->src) memcpy(e->src, src, sizeof e->src);
    float f[144];
    memcpy(f, e->src, sizeof f);
    if (g_rw && g_rh) cam_patch(f, g_w, g_h, g_rw, g_rh, g_jx, g_jy);
    ID3D11DeviceContext_UpdateSubresource(gfx_context(), (ID3D11Resource *)e->ours, 0, NULL, f, 0, 0);
    e->valid = 1;
}
// below native size the copy from the frame start; at DLAA from the frame's first jittered draw (passes before the scene
// keep the game's camera)
static void ps_cb_apply(void) {
    struct cam *e = g_ps0 && g_jit_on && (g_rw != g_w || g_rh != g_h || ((g_jx || g_jy) && g_jit_drawn)) && screen_part() && !overlay_view()
                        ? cam_find((ID3D11Resource *)g_ps0, 1) : NULL;
    ID3D11Buffer *want = e && e->valid ? e->ours : g_ps0;
    if (want != g_ps0_bound) ID3D11DeviceContext_PSSetConstantBuffers(gfx_context(), 0, 1, &want), g_ps0_bound = want;
}
static TYPE(ID3D11DeviceContext, PSSetConstantBuffers) n_pscb;
static void STDMETHODCALLTYPE w_pscb(ID3D11DeviceContext *c, UINT start, UINT n, ID3D11Buffer *const *b) {
    if (start || !n || !b || n > 14 || g_state != 1 || !render_thread()) { n_pscb(c, start, n, b); return; }
    if (b[0] != g_ps0) {
        if (b[0]) ID3D11Buffer_AddRef(b[0]);
        if (g_ps0) ID3D11Buffer_Release(g_ps0);
        g_ps0 = b[0];
    }
    n_pscb(c, start, n, b);
    g_ps0_bound = b[0];
    ps_cb_apply();
}
static TYPE(ID3D11DeviceContext, UpdateSubresource) n_update;
static void STDMETHODCALLTYPE w_update(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub, const D3D11_BOX *box, const void *data, UINT rp, UINT dp) {
    n_update(c, r, sub, box, data, rp, dp);
    struct cam *e = g_state == 1 && S.sr && !box && data && render_thread() ? cam_find(r, 1) : NULL;
    if (e) cam_write(e, data);
}
static void cam_refresh(void) {   // the frame's new jitter into the copies: the game may write its camera before the frame starts
    for (int i = 0; i < 8; i++)
        if (g_cam[i].valid) cam_write(&g_cam[i], g_cam[i].src);
}

// ------------------------------------------------------------------------------------- texture mip bias below native size
// bias = log2(render width / screen width) on material samplers (not comparison / min-max, and anisotropic or wrapping
// in U), only while the scaled scene is drawn into a screen-part target outside the overlay view: never in shadow maps.
static struct { ID3D11SamplerState *game, *ours; } g_lod[512];   // open addressing by the game's sampler; each held (one reference)
static unsigned g_nlod;
static float g_lod_bias;
static float log2_of(float x) {   // shortcut: x87's fyl2x (exact to the float); the C library's log2f is not linked
    float r;
    __asm__("fld1\n fxch\n fyl2x" : "=t"(r) : "0"(x));
    return r;
}
static void lod_clear(void) {
    for (int i = 0; i < 512; i++) {
        if (g_lod[i].game) ID3D11SamplerState_Release(g_lod[i].game);
        if (g_lod[i].ours) ID3D11SamplerState_Release(g_lod[i].ours);
        g_lod[i].game = g_lod[i].ours = NULL;
    }
    g_nlod = 0;
}
static ID3D11SamplerState *lod_sampler(ID3D11SamplerState *s, float bias) {
    if (!s) return s;
    if (bias != g_lod_bias) lod_clear(), g_lod_bias = bias;   // a new render size: new copies
    unsigned i = (unsigned)(((uintptr_t)s >> 4) * 2654435761u) >> 23;
    for (; g_lod[i].game; i = (i + 1) & 511)
        if (g_lod[i].game == s) return g_lod[i].ours ? g_lod[i].ours : s;
    if (g_nlod >= 256) return s;   // shortcut: 256 game samplers at most (as the 32-bit table), the rest keep their bias
    D3D11_SAMPLER_DESC d;
    ID3D11SamplerState *o = NULL;
    ID3D11SamplerState_GetDesc(s, &d);
    if (d.Filter < D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT && (d.Filter == D3D11_FILTER_ANISOTROPIC || d.AddressU == D3D11_TEXTURE_ADDRESS_WRAP)) {
        d.MipLODBias = d.MipLODBias + bias < -16.0f ? -16.0f : d.MipLODBias + bias;
        if (FAILED(ID3D11Device_CreateSamplerState(gfx_device(), &d, &o))) o = NULL;
    }
    ID3D11SamplerState_AddRef(s);
    g_lod[i].game = s, g_lod[i].ours = o, g_nlod++;
    return o ? o : s;
}
static ID3D11SamplerState *lod_game(ID3D11SamplerState *s) {   // ours -> the game's
    for (int i = 0; s && i < 512; i++)
        if (g_lod[i].ours == s) return g_lod[i].game;
    return s;
}
static int lod_active(void) { return g_state == 1 && g_jit_on && g_rw < g_w && screen_part() && !overlay_view(); }
static float lod_bias(void) { return log2_of((float)g_rw / g_w); }
static TYPE(ID3D11DeviceContext, PSSetSamplers) n_pssamp;
static void STDMETHODCALLTYPE w_pssamp(ID3D11DeviceContext *c, UINT start, UINT n, ID3D11SamplerState *const *s) {
    if (!s || !n || n > 16 || !render_thread() || !lod_active()) { n_pssamp(c, start, n, s); return; }
    ID3D11SamplerState *b[16];
    float bias = lod_bias();
    for (UINT i = 0; i < n; i++) b[i] = lod_sampler(s[i], bias);
    n_pssamp(c, start, n, b);
}
// The loader does not set a sampler again when its record says the slot holds it: every slot is fixed whenever the
// biased state starts or ends (the game's -> copies going in, copies -> the game's going out).
static void lod_slots(void) {
    static int active;
    int now = lod_active();
    if (now == active || (!now && !g_nlod)) { active = now; return; }
    active = now;
    ID3D11DeviceContext *c = gfx_context();
    ID3D11SamplerState *s[16], *b[16];
    int changed = 0;
    float bias = now ? lod_bias() : 0;
    ID3D11DeviceContext_PSGetSamplers(c, 0, 16, s);
    for (int i = 0; i < 16; i++) changed |= (b[i] = now ? lod_sampler(s[i], bias) : lod_game(s[i])) != s[i];
    if (changed) ID3D11DeviceContext_PSSetSamplers(c, 0, 16, b);
    for (int i = 0; i < 16; i++)
        if (s[i]) ID3D11SamplerState_Release(s[i]);
}

// the state of the glue, again: after the targets, the depth-stencil state, the frame start or the HUD-less point changed it
static void glue_apply(int force) {
    ps_cb_apply();
    vp_apply(force);
    lod_slots();
}
static TYPE(ID3D11DeviceContext, OMSetRenderTargets) n_omrt;
static void STDMETHODCALLTYPE w_omrt(ID3D11DeviceContext *c, UINT n, ID3D11RenderTargetView *const *rt, ID3D11DepthStencilView *ds) {
    n_omrt(c, n, rt, ds);
    if (g_state != 1 || !render_thread()) return;
    tsize(0, n && rt ? rt[0] : NULL), tsize(1, ds);
    if (ds && view_now() == g_vt[V_MAIN] && g_tv[1].w == g_w && g_tv[1].h == g_h) {   // the main view's scene depth: the HUD-less point's
        ID3D11Resource *r = view_resource(ds);
        if (g_depth) ID3D11Resource_Release(g_depth);
        g_depth = r, g_depth_frame = g_n;
    }
    if (g_rw) glue_apply(0);
}
static TYPE(ID3D11DeviceContext, OMSetDepthStencilState) n_omds;
static void STDMETHODCALLTYPE w_omds(ID3D11DeviceContext *c, ID3D11DepthStencilState *st, UINT ref) {
    n_omds(c, st, ref);
    if (g_state != 1 || !render_thread()) return;
    D3D11_DEPTH_STENCIL_DESC d = {.DepthEnable = TRUE};   // no state = D3D's default: depth test on
    if (st) ID3D11DepthStencilState_GetDesc(st, &d);
    g_dss_depth = d.DepthEnable;
    if (g_rw) vp_apply(0);
}

// frame start (the end of the loader's present): this frame's jitter; scaled only after a frame with a scene (loading
// screens and movies stay full size); a scene frame after one without is shown at native size
static void jit_frame_start(void) {
    if (g_state != 1 || !S.sr) return;
    fgb_jitter(&g_jx, &g_jy);
    g_jit_on = g_frame_scaled = g_scene_last && (g_jx != 0 || g_jy != 0 || g_rw != g_w || g_rh != g_h);
    g_jit_drawn = 0;
    if (g_jit_on) cam_refresh();
    glue_apply(1);
}
static void jit_frame_end(void) {   // the game's own viewports, camera and samplers from here on
    if (!g_jit_on) return;
    g_jit_on = 0;
    glue_apply(0);
}

// -------------------------------------------------------------------------------------------------------- the bloom source
// The tone mapper's bloom source (dx11_sm_3_0_hdr_tone_mapper.hlsl_ps_ps_downsample_image_store_luma, DXBC checksum
// 64232a1ec00e69c2, the only build of it in data.pack) samples the jittered HDR image 3 x 3 a quarter texel apart: a small
// bright spot pulsed. At its Draw the same shader runs with the frame's jitter taken out and its samples kept inside the
// scene; constants in b2; the game's shader and b2 are put back.
static const uint8_t BLOOM_SUM[8] = {0x64, 0x23, 0x2a, 0x1e, 0xc0, 0x0e, 0x69, 0xc2};
static ID3D11PixelShader *g_bloom_game, *g_bloom_ps;   // the game's (one reference), ours
static ID3D11Buffer *g_bloom_cb;
static TYPE(ID3D11Device, CreatePixelShader) n_cps;
static HRESULT STDMETHODCALLTYPE w_cps(ID3D11Device *d, const void *bc, SIZE_T len, ID3D11ClassLinkage *cl, ID3D11PixelShader **out) {
    HRESULT hr = n_cps(d, bc, len, cl, out);
    if (SUCCEEDED(hr) && out && *out && bc && len >= 12 && !memcmp((const uint8_t *)bc + 4, BLOOM_SUM, 8) && *out != g_bloom_game) {
        ID3D11PixelShader *old = g_bloom_game;
        ID3D11PixelShader_AddRef(*out);
        g_bloom_game = *out;
        if (old) ID3D11PixelShader_Release(old);
    }
    return hr;
}
static TYPE(ID3D11DeviceContext, Draw) n_draw;
static int bloom_draw(ID3D11DeviceContext *co, UINT n, UINT start) {   // 1: drawn here
    ID3D11DeviceContext *c = gfx_context();
    ID3D11PixelShader *ps = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11DeviceContext_PSGetShader(c, &ps, NULL, NULL);
    if (ps && ps == g_bloom_game) ID3D11DeviceContext_PSGetShaderResources(c, 0, 1, &srv);
    D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (srv && !g_bloom_ps && (FAILED(ID3D11Device_CreatePixelShader(gfx_device(), addon_bloom_ps, sizeof addon_bloom_ps, NULL, &g_bloom_ps)) ||
                               FAILED(ID3D11Device_CreateBuffer(gfx_device(), &bd, NULL, &g_bloom_cb)))) {
        say("frame bridge: the bloom pass with the jitter taken out not made - the game's runs as it is");
        ID3D11PixelShader_Release(g_bloom_game);
        g_bloom_game = NULL;
    }
    int done = 0;
    if (srv && g_bloom_ps && g_bloom_cb) {
        ID3D11Resource *r = NULL;
        D3D11_TEXTURE2D_DESC td = {0};
        ID3D11ShaderResourceView_GetResource(srv, &r);
        ID3D11Texture2D_GetDesc((ID3D11Texture2D *)r, &td);
        ID3D11Resource_Release(r);
        float k[4] = {g_jx / td.Width, g_jy / td.Height, (g_rw - 0.5f) / td.Width, (g_rh - 0.5f) / td.Height};   // the scene 1:1 (render pixel = texel)
        ID3D11Buffer *old = NULL;
        ID3D11DeviceContext_UpdateSubresource(c, (ID3D11Resource *)g_bloom_cb, 0, NULL, k, 0, 0);
        ID3D11DeviceContext_PSGetConstantBuffers(c, 2, 1, &old);
        ID3D11DeviceContext_PSSetShader(c, g_bloom_ps, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(c, 2, 1, &g_bloom_cb);
        n_draw(co, n, start);   // on through the loader's context: other parts' Draw wrappers see it as the game's
        ID3D11DeviceContext_PSSetShader(c, ps, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(c, 2, 1, &old);
        if (old) ID3D11Buffer_Release(old);
        done = 1;
    }
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (ps) ID3D11PixelShader_Release(ps);
    return done;
}

// ------------------------------------------------------------------------------------------------ the loader's draws
static void drawn(void) {   // the pixel shaders see the jitter from the frame's first jittered draw on
    if (g_jit_cur && !g_jit_drawn && render_thread()) g_jit_drawn = 1, ps_cb_apply();
}
static void STDMETHODCALLTYPE w_draw(ID3D11DeviceContext *c, UINT n, UINT start) {
    drawn();
    if (g_bloom_game && g_state == 1 && g_jit_on && (g_jx || g_jy) && render_thread() && bloom_draw(c, n, start)) return;
    n_draw(c, n, start);
}
static TYPE(ID3D11DeviceContext, DrawIndexed) n_drawi;
static TYPE(ID3D11DeviceContext, DrawInstanced) n_drawn;
static TYPE(ID3D11DeviceContext, DrawIndexedInstanced) n_drawii;
static void STDMETHODCALLTYPE w_drawi(ID3D11DeviceContext *c, UINT n, UINT start, INT base) { drawn(); n_drawi(c, n, start, base); }
static void STDMETHODCALLTYPE w_drawn(ID3D11DeviceContext *c, UINT n, UINT inst, UINT start, UINT si) { drawn(); n_drawn(c, n, inst, start, si); }
static void STDMETHODCALLTYPE w_drawii(ID3D11DeviceContext *c, UINT n, UINT inst, UINT start, INT base, UINT si) {
    drawn();
    if (g_motion && render_thread()) {   // the motion pass records the main view's and the depth pre-passes' instanced draws
        const void *vt = view_now();
        if (vt && (vt == g_vt[V_MAIN] || vt == g_vt[V_PRE1] || vt == g_vt[V_PRE2] || vt == g_vt[V_PRE3])) fgm_draw(gfx_context(), n, inst, start, base, si);
    }
    n_drawii(c, n, inst, start, base, si);
}
// the motion pass: the instance buffers the drawing thread maps (fills on other threads are not followed: their models
// get the camera's motion only), the input layouts the loader makes from the game's shaders
static TYPE(ID3D11DeviceContext, Map) n_map;
static HRESULT STDMETHODCALLTYPE w_map(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub, D3D11_MAP t, UINT fl, D3D11_MAPPED_SUBRESOURCE *m) {
    HRESULT hr = n_map(c, r, sub, t, fl, m);
    if (SUCCEEDED(hr) && g_motion && m && render_thread()) fgm_mapped(r, t, m);
    return hr;
}
static TYPE(ID3D11Device, CreateInputLayout) n_cil;
static HRESULT STDMETHODCALLTYPE w_cil(ID3D11Device *d, const D3D11_INPUT_ELEMENT_DESC *e, UINT n, const void *bc, SIZE_T len, ID3D11InputLayout **out) {
    HRESULT hr = n_cil(d, e, n, bc, len, out);
    if (SUCCEEDED(hr) && out && *out && g_motion && bc) {
        unsigned long long h = 1469598103934665603ull;   // FNV-1a 64 of the shader's bytecode: the motion pass's shader identity
        for (SIZE_T i = 0; i < len; i++) h = (h ^ ((const uint8_t *)bc)[i]) * 1099511628211ull;
        fgm_layout_created(*out, e, n, h);
    }
    return hr;
}
// the loader's present copies its own back buffer texture into the swap chain's buffer: that texture is where the scene
// is at the HUD-less point
static IDXGISwapChain *g_bb_sc;   // the swap chain whose buffer the copy went to
static TYPE(ID3D11DeviceContext, CopyResource) n_copy;
static void STDMETHODCALLTYPE w_copy(ID3D11DeviceContext *c, ID3D11Resource *dst, ID3D11Resource *src) {
    n_copy(c, dst, src);
    IDXGISwapChain *sc = gfx_swapchain();
    if (g_state != 1 || !sc || !src || src == g_bb || !render_thread()) return;
    ID3D11Resource *b = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Resource, (void **)&b)) || !b) return;
    if (b == dst) {
        if (g_bb) ID3D11Resource_Release(g_bb);
        ID3D11Resource_AddRef(src);
        g_bb = src, g_bb_sc = sc;
    }
    ID3D11Resource_Release(b);
}

// --------------------------------------------------------------------------------------------- the views and the HUD-less point
static ID3D11Resource *backbuffer(void) {   // the swap chain's buffer 0
    ID3D11Resource *r = NULL;
    IDXGISwapChain *sc = gfx_swapchain();
    if (sc && FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Resource, (void **)&r))) r = NULL;
    return r;
}
static unsigned g_fx_frame = ~0u;
static int g_fx_left;               // the effects view has ended this frame: the next view's entry ends the reactive mask
static const void *g_order[24];     // the views of the first frame with a scene, in order (logged once)
static unsigned g_norder;
static int g_order_state;           // 0 collecting, 1 this frame has its scene's HUD-less point, 2 logged

static void hudless(void) {
    g_hud_frame = g_n;
    jit_frame_end();
    ID3D11Resource *depth = g_depth_frame == g_n ? g_depth : NULL;
    if (g_bb && g_bb_sc == gfx_swapchain() && depth && g_vp_frame == g_n) {
        g_hud_this = 1;
        if (!g_order_state) g_order_state = 1;
        if (!S.sr || g_frame_scaled) fgb_hudless(g_bb, depth, g_vp);
        if (S.sr && !g_depth_bad && fgb_depth_failed()) {
            g_depth_bad = 1;
            sr_set(0);
            say("DLSS add-on: the game's depth is multisampled (its Anti-Aliasing is on MSAA) - upscaling off for this session, the game "
                "renders at full size; set Anti-Aliasing to Off in the game's graphics options");
            panel_note(L"Upscaling is off: set the game's Anti-Aliasing to Off and restart the game.");
            show();
        }
    }
}
static void view_enter(const void *vt) {
    if (g_order_state == 0 && g_norder < 24) g_order[g_norder++] = vt;
    if (g_fx_left) g_fx_left = 0, fgb_react_end();   // AMD FSR's reactive mask: the stage after the effects begins
    if (vt == g_vt[V_FX] && g_fx_frame != g_n) {     // and its start: the bound HDR scene target at the effects' entry
        ID3D11RenderTargetView *rt = NULL;
        ID3D11DeviceContext_OMGetRenderTargets(gfx_context(), 1, &rt, NULL);
        ID3D11Resource *r = view_resource(rt);
        g_fx_frame = g_n;
        if (r) fgb_react_begin(r), ID3D11Resource_Release(r);
        if (rt) ID3D11RenderTargetView_Release(rt);
    }
    const void *draw = ((const void *const *)vt)[0x178 / 8];
    if ((draw == g_ui[0] || draw == g_ui[1] || draw == g_ui[2]) && g_hud_frame != g_n && fgb_active()) hudless();
}
GAME_CALL static void my_process(void *view, void *ctx, const void *vp, void *rt, uint32_t face, uint32_t a, uint32_t b) {
    if (!render_thread() || g_sp >= 32) { t_process(view, ctx, vp, rt, face, a, b); return; }
    const void *vt = *(const void *const *)view;
    g_stk[g_sp++] = vt;
    if (g_state == 1) view_enter(vt);
    t_process(view, ctx, vp, rt, face, a, b);
    g_sp--;
    if (vt == g_vt[V_FX] && g_fx_frame == g_n) g_fx_left = 1;
}
// the main view's camera, the game's own product of it (row-major, clip = M x [x y z 1]); the scene's spare view's calls
// from begin_render come after the main view's with another camera, and are left out
GAME_CALL static void my_cam(void *self, const void *camera, void *shader, const void *view) {
    if (g_state == 1 && camera && view && *(const void *const *)view == g_vt[V_MAIN] && __builtin_return_address(0) != g_spare_ret && render_thread())
        g_viewproj(g_vp, camera), g_vp_frame = g_n;
    t_cam(self, camera, shader, view);
}
static const char *class_of(const void *vt) {   // the class name the game file carries (vtable - 8: typeinfo, +8: its name)
    uintptr_t ti = *(const uintptr_t *)((const uint8_t *)vt - 8), n = ti > 0x400000 && ti < 0x527D000 ? *(const uintptr_t *)(ti + 8) : 0;
    return n > 0x400000 && n < 0x527D000 ? (const char *)n : "?";
}
static void order_log(void) {   // once: the order the game drew its views in, and where the HUD-less point was
    char t[2000];
    int n = 0;
    for (unsigned i = 0; i < g_norder && n < (int)sizeof t - 100; i++) {
        const void *vt = g_order[i], *draw = ((const void *const *)vt)[0x178 / 8];
        n += _snprintf(t + n, sizeof t - n, "%s%s%s", i ? ", " : "", draw == g_ui[0] || draw == g_ui[1] || draw == g_ui[2] ? "UI " : "", class_of(vt));
    }
    say("frame bridge: the first scene frame's views in order: %s (the HUD-less point is the first UI view's entry)", t);
}

// --------------------------------------------------------------------------- the loader's swap chain on a hidden window
// The helper's flip-model swap chain needs the game's window to itself, so the loader's goes onto a child window of it
// that stays hidden while the bridge runs: SEQUENTIAL with one buffer, so its picture stays after Present (the loader's
// present runs first: the panel, the loader's own fps number and menu button, the Steam overlay draw in it; DXGI presents
// to the hidden window at sync 0) and the finished frame goes to the helper afterwards. When the bridge ends the child
// is shown: the loader's frames reach the screen through its own swap chain (no swap chain of the add-on's own). Once a
// helper has been on the game's window DXGI refuses another swap chain there, so the loader's later ones go on the child.
static LRESULT CALLBACK child_proc(HWND h, UINT m, WPARAM w, LPARAM l) { return m == WM_NCHITTEST ? HTTRANSPARENT : DefWindowProcW(h, m, w, l); }
static HWND child_make(HWND parent) {
    WNDCLASSW wc = {.lpfnWndProc = child_proc, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"fgb_hidden64"};
    RECT rc = {0};
    RegisterClassW(&wc);
    GetClientRect(parent, &rc);
    return CreateWindowExW(WS_EX_NOPARENTNOTIFY, wc.lpszClassName, L"", WS_CHILD, 0, 0, rc.right, rc.bottom, parent, NULL, wc.hInstance, NULL);
}
static void child_follow(void) {   // shown: over the game window's client area, which the loader may resize
    RECT rc, cr;
    if (!g_child_shown || !GetClientRect(g_game_wnd, &rc) || !GetClientRect(g_child, &cr)) return;
    if (rc.right != cr.right || rc.bottom != cr.bottom) MoveWindow(g_child, 0, 0, rc.right, rc.bottom, FALSE);
}
static void child_show(void) {
    if (!g_child || g_child_shown) return;
    g_child_shown = 1;
    child_follow();
    ShowWindow(g_child, SW_SHOWNA);
    say("frame bridge: the game's frames go to its window through its own swap chain again (on the add-on's child window)");
}
static unsigned refresh_hz(HWND w) {   // the screen the game's window is on (the frame cap's Auto)
    MONITORINFOEXW mi = {.cbSize = sizeof mi};
    DEVMODEW dm = {.dmSize = sizeof dm};
    HMONITOR m = MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST);
    if (!m || !GetMonitorInfoW(m, (MONITORINFO *)&mi) || !EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return 0;
    return dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 0;   // 0 / 1: "the hardware's default"
}
static void bridge_off(const wchar_t *note) {   // for the session: the helper stops, the game's viewports, camera and samplers come back
    fgb_stop();
    g_state = 2;
    jit_frame_end();
    if (g_motion) fgm_set_enabled(0), fgm_frame_end(), fgm_release(), g_motion = 0;
    child_show();
    panel_note(note);
    show();
}
static void started(void) {   // the helper is ready: every setting goes to it
    if ((unsigned)S.fg > fgb_fg_max()) S.fg = (int)fgb_fg_max();   // the GPU's rules (addon_helper.c logged them)
    g_refresh = refresh_hz(g_game_wnd);
    cap_apply();
    sr_set(S.sr);
    fgb_set_preset(PRESET_NGX[S.preset]);
    if (g_sharp_auto && S.sharp == 2 && fgb_sr_backend() == 2) S.sharp = 3, say("DLSS add-on: sharpness high, the default with AMD FSR upscaling"), settings_save();
    g_sharp_auto = 0;
    fgb_set_sharpness(SHARP_CON[S.sharp]);
    fgb_set_vsync(S.vsync);
    if (!S.vsync && !fgb_helper_has_vsync()) say("DLSS add-on: V-Sync off needs add-on version 7 - its helper keeps V-Sync on");
    if (fgb_driver_vsync() >= 2)   // the driver's choice wins over the panel's
        say("DLSS add-on: V-Sync is %s in NVIDIA's settings (Control Panel / app, global profile) - the panel's V-Sync choice has no effect",
            fgb_driver_vsync() == 2 ? "forced on" : fgb_driver_vsync() == 3 ? "forced off" : "Fast Sync");
    if (!fgb_helper_has_presets())
        say("DLSS add-on: its helper is older than this engine fix (add-on version 4 or older) - the DLSS preset choice needs the add-on updated; everything else works");
    if (!fgb_fg_max()) say("motion pass: off - this GPU has no frame generation, which per-object motion is for");   // RTX 20 / 30: it would only cost fps
    else if (fgm_init(gfx_device(), gfx_context(), fgb_mv_texture(), g_w, g_h)) fgb_set_motion(fgm_pass), fgm_set_enabled(S.mv), g_motion = g_motion_ok = 1;
    show();
}
// installed but not started (its helper failed, a GPU without it): the game presents as without it and the panel opens
// over its frames with a note why
static void start_failed(void) {
    static wchar_t gpu[200];
    int d12 = fgb_d3d12_ok(gfx_device());
    g_failed = 1;
    fgb_release_gpu();
    if (!d12) {
        _snwprintf(gpu, 200, L"%ls can't run DLSS or AMD FSR: it lacks DirectX 12 feature level 12_0.", p_gpu()[0] ? p_gpu() : L"This graphics card");
        say("DLSS add-on: the game's graphics card (%ls) has no Direct3D 12 feature level 12_0 - DLSS and AMD FSR cannot run on it", p_gpu());
    }
    panel_note(d12 ? L"The upscaling add-on did not start - see perffix64.log in the attila64 folder. Choices made here are saved." : gpu);
    say("settings panel: available over the game's frames (the add-on did not start)");
    show();
}
static void reshade_say(void) {   // ReShade as the loader's dxgi.dll or d3d11.dll: its 32-bit link to this add-on has no 64-bit build
    static const wchar_t *const dll[2] = {L"dxgi.dll", L"d3d11.dll"};
    for (int i = 0; i < 2; i++) {
        HMODULE m = GetModuleHandleW(dll[i]);
        if (m && GetProcAddress(m, "ReShadeRegisterAddon"))
            say("ReShade (%ls) is in the game: the upscaling add-on has no 64-bit link to it - its effects run on the finished frame, after the upscaling", dll[i]);
    }
}
// in place of the loader's CreateSwapChainForHwnd for its device (gfx_wrap_make): the same call on the same factory, with a
// changed copy of the loader's description
static gfx_make_fn n_make;
static HRESULT STDMETHODCALLTYPE my_make(IDXGIFactory2 *f, IUnknown *dev, HWND wnd, const DXGI_SWAP_CHAIN_DESC1 *d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs,
                                         IDXGIOutput *out, IDXGISwapChain1 **sc) {
    if (!d || !sc) return n_make(f, dev, wnd, d, fs, out, sc);
    RECT rc = {0};
    GetClientRect(wnd, &rc);
    UINT w = d->Width ? d->Width : (UINT)rc.right, h = d->Height ? d->Height : (UINT)rc.bottom;
    g_tid = GetCurrentThreadId();
    if (g_state == 0) {   // the start: before the loader's swap chain exists on its window (the helper's needs it to itself)
        wchar_t exe[MAX_PATH];
        _snwprintf(exe, MAX_PATH, L"%ls\\helper64.exe", g_fb);
        reshade_say();
        g_w = w, g_h = h, g_game_wnd = wnd;
        if (GetWindowThreadProcessId(wnd, NULL) != g_tid) {   // a child window is made and shown on the window's own thread
            say("frame bridge: the game's window belongs to another thread than its drawing - the upscaling add-on stays off");
            g_game_wnd = NULL, g_state = 2;
        } else if (!w || !h || !(g_child = child_make(wnd))) {
            say("frame bridge: no hidden window for the game's swap chain (%lu) - the upscaling add-on stays off", GetLastError());
            g_game_wnd = NULL, g_state = 2;
        } else g_state = fgb_start(gfx_device(), gfx_context(), wnd, w, h, d->Format, exe, g_fb, g_fb, (unsigned)S.fg) ? 1 : 2;
        if (g_state == 1) started();
        else {
            if (g_child && !fgb_launched()) DestroyWindow(g_child), g_child = NULL;   // no helper came near the window: the loader's swap chain goes where it asks
            child_show();
            start_failed();
        }
    }
    if (g_state == 1 && wnd != g_game_wnd) {
        say("frame bridge: the game's swap chain goes on another window - DLSS off until the game restarts");
        bridge_off(L"The game's window changed - restart the game to turn DLSS back on. Choices made here are saved.");
    }
    if (!g_game_wnd || wnd != g_game_wnd || !g_child) return n_make(f, dev, wnd, d, fs, out, sc);
    DXGI_SWAP_CHAIN_DESC1 c = *d;
    c.Width = w, c.Height = h;
    if (g_state == 1) c.BufferCount = 1, c.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL, c.Scaling = DXGI_SCALING_STRETCH;   // the picture stays after Present
    // loader 1.3.35+ asks for tearing; DXGI refuses that on a SEQUENTIAL chain (0x887A0001), and its Present / ResizeBuffers
    // flag on a chain made without it: the flag is left out here and taken off those calls (no_tear)
    if (g_state == 1) c.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    HRESULT hr = n_make(f, dev, g_child, &c, NULL, out, sc);   // a child window: never fullscreen
    if (FAILED(hr) && g_state == 1) {
        say("frame bridge: the game's swap chain on the hidden window failed (0x%08lX) - bridge off", (unsigned long)hr);
        bridge_off(L"DLSS is off - restart the game to turn it back on. Choices made here are saved.");
        hr = n_make(f, dev, g_child, d, NULL, out, sc);
    }
    g_hid = SUCCEEDED(hr) && g_state == 1 ? *sc : NULL;
    if (FAILED(hr)) say("frame bridge: the game's swap chain on the add-on's child window failed (0x%08lX)", (unsigned long)hr);
    return hr;
}

// -------------------------------------------------------------------------------------------------------- the frame's end
static void fps_tick(void) {   // frame rates for the panel: the game's frames and the frames shown (generated ones included)
    static LARGE_INTEGER t0, qf;
    static unsigned frames, shown0;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (!qf.QuadPart) QueryPerformanceFrequency(&qf), t0 = t, shown0 = fgb_shown();
    frames++;
    double dt = (double)(t.QuadPart - t0.QuadPart) / qf.QuadPart;
    if (dt < 0.5) return;
    unsigned sh = fgb_shown();
    panel_fps(frames / dt, g_state == 1 ? (sh - shown0) / dt : frames / dt);
    frames = 0, t0 = t, shown0 = sh;
}
static void switch_now(void) {   // a new helper (the picked technology), then every setting again
    g_switch = 0;
    int r = fgb_restart(TECH_FGB[S.tech]);
    if (r < 0) { bridge_off(L"The add-on could not switch - restart the game. Choices made here are saved."); return; }
    if (!r) return;
    if ((unsigned)S.fg > fgb_fg_max()) S.fg = (int)fgb_fg_max();
    fgb_set_fg((unsigned)S.fg);
    sr_set(S.sr);
    fgb_set_preset(PRESET_NGX[S.preset]);
    fgb_set_sharpness(SHARP_CON[S.sharp]);
    fgb_set_vsync(S.vsync);
    cap_apply();
    show();
}
// The loader's Present (gfx_wrap_sc), the add-on's frame end: the loader's own present runs first, with everything other
// code draws inside it; then the finished back buffer goes to the helper.
static UINT no_tear(UINT flags, UINT bit) {   // the hidden chain (also after the bridge ended) was made without tearing
    return g_hid && gfx_swapchain() == (IDXGISwapChain *)g_hid ? flags & ~bit : flags;
}
static TYPE(IDXGISwapChain, ResizeBuffers) n_resize;
static HRESULT STDMETHODCALLTYPE w_resize(IDXGISwapChain *o, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) {
    return n_resize(o, n, w, h, f, no_tear(flags, DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING));
}
static TYPE(IDXGISwapChain, Present) n_present;
static HRESULT STDMETHODCALLTYPE w_present(IDXGISwapChain *o, UINT sync, UINT flags) {
    static int inside;
    flags = no_tear(flags, DXGI_PRESENT_ALLOW_TEARING);
    if (inside || (flags & DXGI_PRESENT_TEST)) return n_present(o, sync, flags);   // a present inside a present: as it is
    inside = 1;
    g_tid = GetCurrentThreadId();
    int hidden = g_hid && gfx_swapchain() == (IDXGISwapChain *)g_hid;
    ID3D11Resource *bb = g_state == 1 && hidden ? backbuffer() : NULL;
    if (g_state == 1 && hidden) {
        D3D11_TEXTURE2D_DESC td = {0};
        if (bb) ID3D11Texture2D_GetDesc((ID3D11Texture2D *)bb, &td);
        if (!bb || td.Width != g_w || td.Height != g_h || !fgb_active()) {   // shortcut: off for the session; the game restarts to get it back
            int alive = fgb_active();
            say("frame bridge: back buffer %ux%u (was %ux%u), helper %s - bridge off, the game presents again", td.Width, td.Height, g_w, g_h, alive ? "running" : "gone");
            bridge_off(alive ? L"The game's size changed - restart the game to turn DLSS back on. Choices made here are saved."
                             : L"DLSS stopped (its helper closed) - restart the game to turn it back on. Choices made here are saved.");
        }
    }
    jit_frame_end();   // a frame without a HUD-less point
    HRESULT hr = n_present(o, g_state == 1 && hidden ? 0 : sync, flags);   // the hidden window at sync 0 (the helper keeps the pace)
    child_follow();
    fps_tick();
    if (g_state == 1 && bb) {
        static int lost;
        fgb_present(bb);
        if (!g_switch && fgb_fences_lost()) {   // the helper's GPU device was lost: a new helper, 3 times a session at most
            if (lost < 3) say("frame bridge: the helper's GPU fences are stuck (its device was lost) - starting a new helper (%d of 3)", ++lost), g_switch = 1;
            else bridge_off(L"DLSS stopped: the GPU reset the add-on's helper several times. Restart the game.");
        }
        if (g_switch && g_state == 1) switch_now();
        if (g_motion) fgm_frame_end();
    }
    if (bb) ID3D11Resource_Release(bb);
    if (g_order_state == 1) g_order_state = 2, order_log();
    else if (!g_order_state) g_norder = 0;
    g_scene_last = g_hud_this, g_hud_this = 0;
    g_n++;
    jit_frame_start();
    inside = 0;
    return hr;
}
// the loader lets go of its device (the game's end; a new device): the bridge ends for the session (its helper and shared
// objects belong to this device) and every object of ours goes; the child window stays for a later swap chain
static void device_gone(void) {
    if (g_state == 1) {
        say("frame bridge: the game closes its DirectX 11 device - DLSS off until the game restarts");
        bridge_off(L"Graphics settings changed - restart the game to turn DLSS back on. Choices made here are saved.");
    }
    for (int i = 0; i < 8; i++) {
        if (g_cam[i].game) ID3D11Buffer_Release(g_cam[i].game);
        if (g_cam[i].ours) ID3D11Buffer_Release(g_cam[i].ours);
        memset(&g_cam[i], 0, sizeof g_cam[i]);
    }
    if (g_ps0) ID3D11Buffer_Release(g_ps0);
    g_ps0 = g_ps0_bound = NULL;
    lod_clear();
    tsize(0, NULL), tsize(1, NULL);
    ID3D11DeviceChild *mine[5] = {(ID3D11DeviceChild *)g_bloom_game, (ID3D11DeviceChild *)g_bloom_ps, (ID3D11DeviceChild *)g_bloom_cb,
                                  (ID3D11DeviceChild *)g_depth, (ID3D11DeviceChild *)g_bb};
    for (int i = 0; i < 5; i++)
        if (mine[i]) ID3D11DeviceChild_Release(mine[i]);
    g_bloom_game = g_bloom_ps = NULL, g_bloom_cb = NULL, g_depth = g_bb = NULL, g_bb_sc = NULL;
    fgb_release_gpu();
    g_hid = NULL, g_have_lvp = 0;
    memset(&g_avp, 0, sizeof g_avp);
}

// --------------------------------------------------------------------------------------------------------- the install
static const void *vptr_of(const uint8_t *mov) { return (const void *)(intptr_t)*(const int32_t *)(mov + 3); }   // mov qword [reg], imm32 (sign-extended)
int addon_install(void) {
    static struct site *const need[] = {&S_ad_process, &S_ad_camera, &S_ad_spare, &S_ad_viewproj, &S_ad_ui_a, &S_ad_ui_alt, &S_ad_ui,
                                        &S_ad_vt_main, &S_ad_vt_pre1, &S_ad_vt_pre2, &S_ad_vt_pre3, &S_ad_vt_fx, &S_ad_vt_ovl};
    enum { PROCESS, CAMERA, SPARE, VIEWPROJ, UI_A, UI_ALT, UI, VT_MAIN, VT_PRE1, VT_PRE2, VT_PRE3, VT_FX, VT_OVL, SITES };
    uint8_t *at[SITES];
    char text[4096];
    wchar_t p[MAX_PATH];
    _snwprintf(g_fb, MAX_PATH, L"%ls\\FrameBridge", g_root);
    _snwprintf(p, MAX_PATH, L"%ls\\helper64.exe", g_fb);
    if (!g_root[0] || GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return 0;   // not installed: nothing of it, no line
    int file = file_text(L"settings.txt", text, sizeof text);   // read past 1 KB
    if (strstr(text, "\naddon=off") || !strncmp(text, "addon=off", 9))
        return say("DLSS add-on found but switched off (addon=off in FrameBridge\\settings.txt) - the game runs with the performance fix only"), 0;
    if (GetEnvironmentVariableW(L"ATTILA_UPSCALE", NULL, 0))   // the loader's own upscaling test draws the interface into a frame of its own
        return say("DLSS add-on: off while the loader's ATTILA_UPSCALE test is set"), 0;
    int ok = 1;
    for (int i = 0; i < SITES; i++)
        if (!(at[i] = site(need[i]))) ok = 0;   // every site is asked: each that differs gets its line
    if (!ok) return say("this game build is not supported by the upscaling add-on - it stays off (the game runs as without it)"), 0;
    if (!gfx_on_device_gone(device_gone) || !(n_make = gfx_wrap_make(my_make)))
        return say("upscaling add-on: the D3D side is taken by another part - it stays off"), 0;
    if (!(t_process = detour(at[PROCESS], (void *)my_process, 5)) || !(t_cam = detour(at[CAMERA], (void *)my_cam, 5)))   // push rbp; push r15; push r14
        return say("upscaling add-on: no room for its hooks - it stays off"), 0;

    S.sr = value(text, "super_resolution=", SR_K, 6, 2);        // default Quality (faster big battles)
    S.fg = value(text, "frame_generation=", FG_K, 4, 1);        // default 2x (cut to the GPU's at the start)
    S.mv = value(text, "motion_vectors=", MV_K, 2, 1);          // default per object ("Full")
    S.cap = value(text, "frame_cap=", CAP_K, 5, 1);             // default auto
    S.preset = value(text, "dlss_preset=", PRESET_K, 5, 0);     // default: NVIDIA's per mode
    S.sharp = value(text, "sharpness=", SHARP_K, 4, 2);         // default medium
    S.vsync = value(text, "vsync=", VSYNC_K, 2, 1);             // default on
    S.fps = value(text, "fps_counter=", FPS_K, 5, 0);           // default off
    S.key = value(text, "panel_key=", KEY_K, 18, 7);            // default F8
    S.tech = value(text, "technology=", TECH_K, 4, 0);          // default auto
    say("  technology: %s", S.tech == 1 ? "AMD FSR for upscaling and frame generation" : S.tech == 3 ? "DLSS upscaling + AMD FSR frame generation"
                            : S.tech == 2 ? "NVIDIA DLSS (AMD FSR where the GPU lacks it)" : "auto (NVIDIA DLSS where the GPU has it, AMD FSR for the rest)");
    // a changed default is applied once to files from before it: per_object before version 4, quality before 3;
    // sharpness missing or medium before 5 becomes high at the start if AMD FSR upscales
    int ver = !file ? 5 : strstr(text, "version=5") ? 5 : strstr(text, "version=4") ? 4 : strstr(text, "version=3") ? 3 : strstr(text, "version=2") ? 2 : 1;
    int reset_mv = ver < 4 && !S.mv, reset_sr = ver < 3 && S.sr == 1;
    if (reset_mv) S.mv = 1;
    if (reset_sr) S.sr = 2;
    g_sharp_auto = !strstr(text, "sharpness=") || (ver < 5 && S.sharp == 2);
    say("DLSS add-on found: super resolution %s, frame generation %s, motion vectors %s, frame cap %s, preset %s, sharpness %s, V-Sync %s (%ls%s%s)",
        SR_K[S.sr], FG_K[S.fg], MV_K[S.mv], CAP_K[S.cap], PRESET_K[S.preset], SHARP_K[S.sharp], VSYNC_K[S.vsync], file ? L"settings.txt" : L"defaults",
        reset_mv ? "; camera_only was the old default, now per_object (Full)" : "", reset_sr ? "; dlaa was the old default, now quality" : "");
    if (!file || ver < 5) settings_save();
    fgb_set_tech(TECH_FGB[S.tech]);
    panel_addon(&PANEL);
    panel_key(KEY_VK[S.key], KEY_NAME[S.key]);
    show();

    for (int i = 0; i < VIEWS; i++) g_vt[i] = vptr_of(at[VT_MAIN + i]);
    g_ui[0] = at[UI_A], g_ui[1] = at[UI_ALT], g_ui[2] = at[UI];
    g_spare_ret = at[SPARE] + 5;
    g_viewproj = (void *)at[VIEWPROJ];
    int motion = fgm_install();   // the record copies, while no game code runs
    n_rsvp = NEXT(RSSetViewports, w_rsvp), n_pscb = NEXT(PSSetConstantBuffers, w_pscb), n_pssamp = NEXT(PSSetSamplers, w_pssamp);
    n_omrt = NEXT(OMSetRenderTargets, w_omrt), n_omds = NEXT(OMSetDepthStencilState, w_omds), n_update = NEXT(UpdateSubresource, w_update);
    n_copy = NEXT(CopyResource, w_copy), n_map = NEXT(Map, w_map);
    n_draw = NEXT(Draw, w_draw), n_drawi = NEXT(DrawIndexed, w_drawi), n_drawn = NEXT(DrawInstanced, w_drawn), n_drawii = NEXT(DrawIndexedInstanced, w_drawii);
    n_present = gfx_wrap_sc(GFX_SC(Present), (void *)w_present), n_resize = gfx_wrap_sc(GFX_SC(ResizeBuffers), (void *)w_resize);
    n_cps = gfx_wrap_dev(GFX_DEV(CreatePixelShader), (void *)w_cps), n_cil = gfx_wrap_dev(GFX_DEV(CreateInputLayout), (void *)w_cil);
    say("upscaling add-on: in the game's views and camera and the loader's DirectX 11 device%s; the helper starts with the game's swap chain",
        motion ? "" : " (no per-object motion: the record copies are not the known code)");
    return 1;
}
