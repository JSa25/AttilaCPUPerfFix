// The upscaling add-on's game side ("Upscaling and Framegen for Attila"): with <game>\FrameBridge\helper64.exe present
// and not switched off, the game's 3D scene is drawn at the render size the player picked with a sub-pixel shift each
// frame, handed to the helper at the point where the UI starts (the HUD-less point), and the helper's DLSS / FSR picture
// and generated frames are what the player sees. Also FrameBridge\settings.txt and the three exports other mods call.
//
// In the game (both builds; notes/addon.md section 1 has the proof of each):
// - Every view of a frame passes through one function, v_render (slot CCh of all 116 view tables, reached only through
//   them). The UI is drawn by three view draws (slot B8h of three view tables, nothing else references them): the entry
//   of the first view whose draw is one of them is the HUD-less point, whatever order the views come in.
// - cam_wrap(camera, view) is the one way to the shared camera; the main view's camera block +1B0h is the view-projection
//   (the old code's in-game finding, not provable from the code: notes 7).
// - The context object's methods are the game's only callers of RSSetViewports, PSSetConstantBuffers, PSSetSamplers (one
//   call each), OMSetRenderTargets and OMSetDepthStencilState; Map / Unmap / UpdateSubresource have 4 / 5 / 2 callers;
//   CreateSwapChain, CreateInputLayout and CreatePixelShader one call each; SetFullscreenState(TRUE) only in the
//   renderer's method 54h. Present is in the renderer's present method (gfx.h).
// - The game's own record of what it bound: context object +F80h target count, +F88h target objects (D3D view +20h),
//   +FC8h depth object (view +24h), +6Ch depth-stencil object (D3D state +3Ch), +1244h the viewport it set (six floats),
//   +125Ch "the viewport at +1244h is D3D's"; renderer +1DE1h the V-Sync byte (read only by the present method).
//@ ad_render    0x176A4B0 0x24E   v_render, thiscall (6 args) ret 18h: detour over its first instruction, sub esp,8BCh (6 bytes)
//@ ad_cam       0x177BB10 0x35    cam_wrap, thiscall (camera, view) ret 8: detour over push esi; mov esi,[esp+0Ch] (5 bytes)
//@ ad_ui_a      0x173EFC0 0x1D    UI3D_ALPHA_OVERLAY_VIEW's draw: pr_render_sprites(ctx, 3)
//@ ad_ui_o      0x173EFE0 0x28    the 3D UI opaque view's draw: pr_render_sprites(ctx, 2)
//@ ad_ui        0x173F010 0x27    UI_OVERLAY_VIEW's draw: pr_render_sprites(ctx, 0)
//@ ad_vt_main   0x18C3CA4 0x29    GBUFFER_VIEW's constructor: its table at +0x10
//@ ad_vt_pre12  0x18C4090 0x1B3   GRASS_PREFILL_VIEW's and GRASS_VIEW's constructors (alike: one stretch for both): tables at +0xB1, +0x191
//@ ad_vt_pre3   0x170B4EA 0x26    the third depth pre-pass view's constructor: table at +0xD
//@ ad_vt_fx     0x173BE50 0x89    the transparent-effects view's maker: table at +0x4B
//@ ad_vt_fxend  0x1712F50 0x74    the view after it (tone mapping), its destructor: table at +5
//@ ad_vt_ovl    0x16D0E56 0x2A    SEA::COLOUR_OVERLAY_VIEW's constructor: table at +0x11
//@ ad_c_dtor    0x1799860 0x14    the context object's destructor: its function table at +2
//@ ad_r_dtor    0x17998C0 0x27    the renderer's destructor: its function table at +0xE
//@ ad_set_vp    0x17A7CC0 0x11D   context slot 98h: +1244h = the viewport; at +0x104 mov ecx,[eax]; call [ecx+0B0h] (RSSetViewports)
//@ ad_get_vp    0x17A5980 0xFB    context slot 9Ch: answers from +1244h when +125Ch is set, else asks D3D first
//@ ad_set_rt    0x179BAB0 0x103   context slot 80h, thiscall (n, targets, n uav, uavs, depth) ret 14h
//@ ad_set_ds    0x179BA50 0x54    context slot 7Ch, thiscall (state object, stencil ref) ret 8: +6Ch = the object
//@ ad_ps_cb     0x179BBF0 0x66    context slot 58h: at +0x53 mov edx,[ecx]; push ecx; call [edx+40h] (PSSetConstantBuffers)
//@ ad_ps_samp   0x179BC60 0x5E    context slot 54h: at +0x49 mov edx,[ecx]; push ecx; call [edx+28h] (PSSetSamplers)
//@ ad_map       0x179B980 0x7F    thiscall (resource, sub, type, &data, &row pitch, &depth pitch, flags) ret 1Ch, al = mapped
//@ ad_unmap     0x179C380 0x26    thiscall (resource, sub) ret 8
//@ ad_update    0x179C3B0 0x39    thiscall (resource, sub, box, data, row pitch, depth pitch) ret 18h
//@ ad_locks     0x17A6100 0x180   the four lock methods: call ad_map at +0x33, +0x9C, +0xFC, +0x153
//@ ad_unlocks   0x17A81B0 0x98    the five unlock methods: call ad_unmap at +0x11, +0x33, +0x53, +0x71, +0x90
//@ ad_updates   0x17A8450 0x56    the two update methods: call ad_update at +0x1E, +0x4E
//@ ad_ps_make   0x17A0C95 0x1C    renderer method B0h: call d_ps (stdcall CreatePixelShader through the device) at +0x17
//@ ad_layout    0x17A12A0 0x251   CreateInputLayout: at +0x218 mov eax,[edx]; mov ecx,[eax+2Ch], then call ecx at +0x239
//@ ad_swapdesc  0x17A5D80 0xC5    the game's swap chain: at +0xB2 mov eax,[ecx]; call [eax+28h] (CreateSwapChain)
//@ ad_fullscreen 0x17A84E0 0x9D   renderer slot 54h, thiscall (byte fullscreen) ret 4: SetFullscreenState(fullscreen && output) at +0x7C
#include "addon.h"
#include "gfx.h"
#include "panel.h"
#include "fgb_motion_api.h"
#include <dxgi1_2.h>
#include <stdio.h>
#include "addon.sites.h"
#include "addon.bc.h"

#define AT(p, off, type) (*(type *)((uint8_t *)(p) + (off)))

// ---------------------------------------------------------------------------------------------------------------- state
static int g_state;                  // 0 not started, 1 running, 2 off for the session (no way back: the player restarts)
static int g_failed;                 // the start failed: the panel says so over the game's own frames
static int g_motion, g_motion_ok;    // the motion pass is set up; it was this session
static int g_rs;                     // ReShade took the link
static int g_switch;                 // a new helper after this frame's present (technology pick, lost fences)
static wchar_t g_fb[MAX_PATH];       // <game>\FrameBridge
static HWND g_game_wnd, g_hid_wnd;   // the game's window (the helper presents into it), the hidden one
static IDXGISwapChain *g_hid_sc;     // the game's swap chain while it is on the hidden window (the game's own pointer)
static UINT g_w, g_h;                // back buffer size at the start
static DWORD g_tid;                  // the thread of the game's render path: the one that presents
static unsigned g_n;                 // frames (presents) since the install

// settings.txt (section 4 of notes/bridge_spec_a.md; text, order and defaults are the contract)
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

// the glue (section 3)
static UINT g_rw, g_rh;              // render size (= the screen with SR off or DLAA)
static float g_jx, g_jy;
static int g_jit_on;                 // this frame is scaled / jittered and the HUD-less point has not come yet
static int g_frame_scaled;           // the same, for the whole frame (the export)
static int g_jit_cur, g_jit_drawn;   // a jittered viewport is applied now; this frame has drawn with one
static int g_scene_last, g_hud_this;   // the previous frame had a HUD-less point; this one has
static int g_depth_bad;              // the game's depth cannot be copied (MSAA): no upscaling this session
static unsigned g_hud_frame = ~0u, g_vp_frame = ~0u;
static float g_vp[16];               // this frame's main-view view-projection
static ID3D11Resource *g_depth;      // the scene depth seen at the last HUD-less point (one reference: the export)

// ------------------------------------------------------------------------------------------------------ the game's sites
enum { V_MAIN, V_PRE1, V_PRE2, V_PRE3, V_FX, V_FXEND, V_OVL, VIEWS };
static const void *g_vt[VIEWS], *g_ui[3];
static const void *g_stk[32];        // the views being drawn, innermost last
static unsigned g_sp;
static uintptr_t(__thiscall *t_render)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
static uintptr_t(__thiscall *t_cam)(void *, const uint8_t *, const void *);
static void(__thiscall *g_set_rt)(uint8_t *, UINT, void **, UINT, void **, void *);
static uint8_t(__thiscall *g_set_ds)(uint8_t *, void *, uint8_t);
static uint8_t(__thiscall *g_get_vp)(uint8_t *, void *);
static uint8_t(__thiscall *g_map)(uint8_t *, ID3D11Resource *, UINT, D3D11_MAP, void **, UINT *, UINT *, UINT);
static void(__thiscall *g_unmap)(uint8_t *, ID3D11Resource *, UINT);
static void(__thiscall *g_update)(uint8_t *, ID3D11Resource *, UINT, const D3D11_BOX *, const void *, UINT, UINT);
static HRESULT(__stdcall *g_cps)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11PixelShader **);
static uintptr_t(__thiscall *g_fullscreen)(uint8_t *, uintptr_t);
static uintptr_t(__thiscall *g_present)(uint8_t *, uintptr_t, uintptr_t);
static void(__thiscall *g_draw)(uint8_t *, UINT, UINT);
static void(__thiscall *g_drawi)(uint8_t *, UINT, UINT, INT, UINT);
static void(__thiscall *g_drawii)(uint8_t *, UINT, UINT, UINT, INT, UINT);
static void(__thiscall *g_drawn)(uint8_t *, UINT, UINT, UINT, UINT);

static int render_thread(void) { return GetCurrentThreadId() == g_tid; }
static const void *view_now(void) { return g_sp && g_sp <= 32 ? g_stk[g_sp - 1] : NULL; }
static int overlay_view(void) { return view_now() == g_vt[V_OVL]; }   // AGENT_LOG 128: water battles' markers and foam stay full size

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
// The frame cap on rendered frames, through the helper's limiter. Auto: with frame generation on and the screen's rate
// known, that rate / the frames shown per rendered one; else none (the helper's V-Sync holds the screen's rate). No
// G-Sync margin: the helper presents from another process (AGENT_LOG 140).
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
    cap_apply();   // Auto and the fixed caps depend on the frames shown per rendered one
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
static void p_tech(int sr_amd, int fg_amd) {   // a helper that can be replaced switches now (AGENT_LOG 166), else from the next start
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

// -------------------------------------------------------------------------------------- the glue: viewports (section 3)
// Attila builds its shader camera from position / look-at / FOV (AGENT_LOG 96), so the jitter is a viewport offset, and
// below native size every whole viewport of a target of the screen's size or a power-of-two part of it shrinks by the
// render scale: the scene lands in the top-left render_w x render_h of each such target (AGENT_LOG 103).
static struct { void *view; UINT w, h; } g_tv[2];   // render target 0 and the depth target: the view (one reference) and its texture's size
static int g_dss_depth = 1;
static D3D11_VIEWPORT g_avp;                         // what D3D holds now (set by the game's call through us, or by us)

static void tsize(int i, void *view) {   // a reference is held so that another view at the same address cannot inherit the answer
    if (view == g_tv[i].view) return;
    if (g_tv[i].view) ID3D11View_Release((ID3D11View *)g_tv[i].view);
    g_tv[i].view = view, g_tv[i].w = g_tv[i].h = 0;
    if (!view) return;
    ID3D11View_AddRef((ID3D11View *)view);
    ID3D11Resource *r = NULL;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    ID3D11View_GetResource((ID3D11View *)view, &r);
    if (r) ID3D11Resource_GetType(r, &dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc((ID3D11Texture2D *)r, &d);
        g_tv[i].w = d.Width, g_tv[i].h = d.Height;
    }
    if (r) ID3D11Resource_Release(r);
}
static void targets_read(void) {   // from the game's own record of what it bound
    uint8_t *c = gfx_ctx(), *rt = c && AT(c, 0xF80, UINT) ? AT(c, 0xF88, uint8_t *) : NULL, *ds = c ? AT(c, 0xFC8, uint8_t *) : NULL;
    tsize(0, rt ? AT(rt, 0x20, void *) : NULL);
    tsize(1, ds ? AT(ds, 0x24, void *) : NULL);
    uint8_t *st = c ? AT(c, 0x6C, uint8_t *) : NULL;
    D3D11_DEPTH_STENCIL_DESC d = {.DepthEnable = TRUE};   // no state = D3D's default: depth test on
    if (st && AT(st, 0x3C, ID3D11DepthStencilState *)) ID3D11DepthStencilState_GetDesc(AT(st, 0x3C, ID3D11DepthStencilState *), &d);
    g_dss_depth = d.DepthEnable;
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
static void vp_apply(int force) {   // the game's viewport (context object +1244h, when it has set one), as it should be now
    uint8_t *c = gfx_ctx();
    if (!c || !AT(c, 0x125C, uint8_t)) return;
    D3D11_VIEWPORT v = vp_want(&AT(c, 0x1244, D3D11_VIEWPORT));
    if (!force && !memcmp(&v, &g_avp, sizeof v)) return;
    ID3D11DeviceContext_RSSetViewports(gfx_context(), 1, &v);
    g_avp = v;
}
// in place of the game's one RSSetViewports call (context slot 98h): v is the context object's +1244h
static void __stdcall my_rsvp(ID3D11DeviceContext *c, UINT n, const D3D11_VIEWPORT *v) {
    if (n != 1 || !v || !render_thread() || g_state != 1) { ID3D11DeviceContext_RSSetViewports(c, n, v); if (n == 1 && v) g_avp = *v; return; }
    D3D11_VIEWPORT w = vp_want(v);
    ID3D11DeviceContext_RSSetViewports(c, 1, &w);
    g_avp = w;
}
// context slot 9Ch: with +125Ch clear the game would read D3D's viewport into +1244h, and D3D's may be ours: it reads its own
static uint8_t __thiscall my_get_vp(uint8_t *c, void *out) {
    if (!AT(c, 0x125C, uint8_t) && memcmp(&g_avp, &AT(c, 0x1244, D3D11_VIEWPORT), sizeof g_avp)) AT(c, 0x125C, uint8_t) = 1;
    return g_get_vp(c, out);
}

// ------------------------------------------------------------------------------ the pixel shaders' camera (AGENT_LOG 103)
// The game's lighting, decal, SSAO, fog and water shaders turn SV_Position into ndc with the SCREEN's size and then use
// camera_VS_PS (576 bytes, pixel constant buffer 0). While the scene is scaled or jittered pixel shaders get a patched
// copy of the block (cam_patch, proved in tests to < 0.002 px); vertex shaders keep the game's.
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
// One entry per game buffer (a reference held: a freed address came back as a smaller buffer, AGENT_LOG 104); full: an
// entry only the table still holds is reused.
static struct cam { ID3D11Buffer *game, *ours; void *mapped; int valid; float src[144]; } g_cam[8];
static ID3D11Buffer *g_ps0, *g_ps0_bound;   // the game's pixel constant buffer 0 (one reference), what D3D holds in slot 0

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
    e->game = (ID3D11Buffer *)r, e->mapped = NULL, e->valid = 0;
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
// keep the game's camera: Rome 2's rule, AGENT_LOG 137)
static void ps_cb_apply(void) {
    struct cam *e = g_ps0 && g_jit_on && (g_rw != g_w || g_rh != g_h || ((g_jx || g_jy) && g_jit_drawn)) && screen_part() && !overlay_view()
                        ? cam_find((ID3D11Resource *)g_ps0, 1) : NULL;
    ID3D11Buffer *want = e && e->valid ? e->ours : g_ps0;
    if (want != g_ps0_bound) ID3D11DeviceContext_PSSetConstantBuffers(gfx_context(), 0, 1, &want), g_ps0_bound = want;
}
// in place of the game's one PSSetConstantBuffers call (context slot 58h)
static void __stdcall my_pscb(ID3D11DeviceContext *c, UINT start, UINT n, ID3D11Buffer *const *b) {
    if (start || !n || !b || n > 14 || g_state != 1 || !render_thread()) { ID3D11DeviceContext_PSSetConstantBuffers(c, start, n, b); return; }
    ID3D11Buffer *v[14];
    memcpy(v, b, n * sizeof *v);
    if (v[0] != g_ps0) {
        if (v[0]) ID3D11Buffer_AddRef(v[0]);
        if (g_ps0) ID3D11Buffer_Release(g_ps0);
        g_ps0 = v[0];
    }
    g_ps0_bound = (ID3D11Buffer *)-1;   // what ps_cb_apply finds bound: not known until it sets slot 0 itself
    ID3D11DeviceContext_PSSetConstantBuffers(c, 0, n, v);
    g_ps0_bound = v[0];
    ps_cb_apply();
}
static void cam_mapped(ID3D11Resource *r, D3D11_MAP t, void *data) {
    struct cam *e = (t == D3D11_MAP_WRITE_DISCARD || t == D3D11_MAP_WRITE) ? cam_find(r, 1) : NULL;
    if (e) e->mapped = data;
}
static void cam_refresh(void) {   // the frame's new jitter into the copies: the game may write its camera before the frame starts
    for (int i = 0; i < 8; i++)
        if (g_cam[i].valid) cam_write(&g_cam[i], g_cam[i].src);
}

// ------------------------------------------------------------- texture mip bias below native size (AGENT_LOG 137, 173)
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
    unsigned i = ((unsigned)(uintptr_t)s >> 4) * 2654435761u >> 23;
    for (; g_lod[i].game; i = (i + 1) & 511)
        if (g_lod[i].game == s) return g_lod[i].ours ? g_lod[i].ours : s;
    if (g_nlod >= 256) return s;   // shortcut: 256 game samplers at most (as the old table), the rest keep their bias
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
// in place of the game's one PSSetSamplers call (context slot 54h)
static void __stdcall my_pssamp(ID3D11DeviceContext *c, UINT start, UINT n, ID3D11SamplerState *const *s) {
    if (!s || !n || n > 16 || !render_thread() || !lod_active()) { ID3D11DeviceContext_PSSetSamplers(c, start, n, s); return; }
    ID3D11SamplerState *b[16];
    float bias = lod_bias();
    for (UINT i = 0; i < n; i++) b[i] = lod_sampler(s[i], bias);
    ID3D11DeviceContext_PSSetSamplers(c, start, n, b);
}
// The game does not set a sampler again when its cache says the slot holds it (context object +74h): every slot is
// fixed whenever the biased state starts or ends: the game's -> copies going in, copies -> the game's going out.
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
static void __thiscall my_set_rt(uint8_t *c, UINT n, void **rt, UINT nu, void **u, void *ds) {
    g_set_rt(c, n, rt, nu, u, ds);
    if (g_state == 1 && g_rw && render_thread()) targets_read(), glue_apply(0);
}
static uint8_t __thiscall my_set_ds(uint8_t *c, void *st, uint8_t ref) {
    uint8_t r = g_set_ds(c, st, ref);
    if (g_state == 1 && g_rw && render_thread()) targets_read(), vp_apply(0);
    return r;
}

// frame start (the end of the game's present): this frame's jitter; scaled only after a frame with a scene (loading
// screens and movies stay full size, AGENT_LOG 107); a scene frame after one without is shown at native size
static void jit_frame_start(void) {
    if (g_state != 1 || !S.sr) return;
    fgb_jitter(&g_jx, &g_jy);
    g_jit_on = g_frame_scaled = g_scene_last && (g_jx != 0 || g_jy != 0 || g_rw != g_w || g_rh != g_h);
    g_jit_drawn = 0;
    if (!gfx_ctx()) return;
    targets_read();
    if (g_jit_on) cam_refresh();
    glue_apply(1);
}
static void jit_frame_end(void) {   // the game's own viewports, camera and samplers from here on
    if (!g_jit_on) return;
    g_jit_on = 0;
    if (gfx_ctx()) glue_apply(0);
}

// --------------------------------------------------------------------------------------- the bloom source (AGENT_LOG 141)
// The tone mapper's bloom source (DXBC checksum 64232a1ec00e69c2) samples the jittered HDR image 3 x 3 a quarter texel
// apart: a small bright spot pulsed. At its Draw the same shader runs with the frame's jitter taken out and its samples
// kept inside the scene; constants in b2; the game's shader and b2 are put back.
static const uint8_t BLOOM_SUM[8] = {0x64, 0x23, 0x2a, 0x1e, 0xc0, 0x0e, 0x69, 0xc2};
static ID3D11PixelShader *g_bloom_game, *g_bloom_ps;   // the game's (one reference), ours
static ID3D11Buffer *g_bloom_cb;
static HRESULT __stdcall my_cps(ID3D11Device *d, const void *bc, SIZE_T len, ID3D11ClassLinkage *cl, ID3D11PixelShader **out) {
    HRESULT hr = g_cps(d, bc, len, cl, out);
    if (SUCCEEDED(hr) && out && *out && len >= 12 && !memcmp((const uint8_t *)bc + 4, BLOOM_SUM, 8) && *out != g_bloom_game) {
        ID3D11PixelShader *old = g_bloom_game;
        ID3D11PixelShader_AddRef(*out);
        g_bloom_game = *out;
        if (old) ID3D11PixelShader_Release(old);
    }
    return hr;
}
static int bloom_draw(uint8_t *co, UINT n, UINT start) {   // 1: drawn here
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
        g_draw(co, n, start);   // the game's own Draw method: its switches and draw count as for its own shader
        ID3D11DeviceContext_PSSetShader(c, ps, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(c, 2, 1, &old);
        if (old) ID3D11Buffer_Release(old);
        done = 1;
    }
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (ps) ID3D11PixelShader_Release(ps);
    return done;
}

// ------------------------------------------------------------------------------------------------ the game's draws
static void drawn(void) {   // the pixel shaders see the jitter from the frame's first jittered draw on
    if (g_jit_cur && !g_jit_drawn && render_thread()) g_jit_drawn = 1, ps_cb_apply();
}
static void __thiscall my_draw(uint8_t *co, UINT n, UINT start) {
    drawn();
    if (g_bloom_game && g_state == 1 && g_jit_on && (g_jx || g_jy) && render_thread() && bloom_draw(co, n, start)) return;
    g_draw(co, n, start);
}
static void __thiscall my_drawi(uint8_t *co, UINT n, UINT start, INT base, UINT v) { drawn(); g_drawi(co, n, start, base, v); }
static void __thiscall my_drawn(uint8_t *co, UINT n, UINT inst, UINT start, UINT si) { drawn(); g_drawn(co, n, inst, start, si); }
static void __thiscall my_drawii(uint8_t *co, UINT n, UINT inst, UINT start, INT base, UINT v) {
    drawn();
    if (g_motion && render_thread()) {   // the motion pass records the main view's and the depth pre-passes' instanced draws
        const void *vt = view_now();
        if (vt && (vt == g_vt[V_MAIN] || vt == g_vt[V_PRE1] || vt == g_vt[V_PRE2] || vt == g_vt[V_PRE3])) fgm_draw(gfx_context(), n, inst, start, base, 0);
    }
    g_drawii(co, n, inst, start, base, v);
}

// ------------------------------------------------------------------- Map / Unmap / UpdateSubresource (the game's calls)
static uint8_t __thiscall my_map(uint8_t *o, ID3D11Resource *r, UINT sub, D3D11_MAP t, void **data, UINT *row, UINT *depth, UINT flags) {
    uint8_t ok = g_map(o, r, sub, t, data, row, depth, flags);
    if (ok && g_state == 1 && data && row && depth) {
        D3D11_MAPPED_SUBRESOURCE m = {*data, *row, *depth};
        if (g_motion) fgm_mapped(r, t, &m);
        if (S.sr && render_thread()) cam_mapped(r, t, *data);
    }
    return ok;
}
static void __thiscall my_unmap(uint8_t *o, ID3D11Resource *r, UINT sub) {
    struct cam *e = g_state == 1 && S.sr && render_thread() ? cam_find(r, 0) : NULL;
    if (e && e->mapped) cam_write(e, e->mapped), e->mapped = NULL;   // read before the game lets go of the memory
    g_unmap(o, r, sub);
}
static void __thiscall my_update(uint8_t *o, ID3D11Resource *r, UINT sub, const D3D11_BOX *box, const void *data, UINT rp, UINT dp) {
    g_update(o, r, sub, box, data, rp, dp);
    struct cam *e = g_state == 1 && S.sr && !box && data && render_thread() ? cam_find(r, 1) : NULL;
    if (e) cam_write(e, data);
}

// ------------------------------------------------------------------------------- the game's input layouts (motion pass)
static HRESULT __stdcall my_cil(ID3D11Device *d, const D3D11_INPUT_ELEMENT_DESC *e, UINT n, const void *bc, SIZE_T len, ID3D11InputLayout **out) {
    HRESULT hr = ID3D11Device_CreateInputLayout(d, e, n, bc, len, out);
    if (SUCCEEDED(hr) && out && *out && g_motion) {
        unsigned long long h = 1469598103934665603ull;   // FNV-1a 64 of the shader's bytecode: the motion pass's shader identity
        for (SIZE_T i = 0; i < len; i++) h = (h ^ ((const uint8_t *)bc)[i]) * 1099511628211ull;
        fgm_layout_created(*out, e, n, h);
    }
    return hr;
}

// --------------------------------------------------------------------------- the views and the HUD-less point (st:27-75)
static ID3D11Resource *view_resource(void *view) {
    ID3D11Resource *r = NULL;
    if (view) ID3D11View_GetResource((ID3D11View *)view, &r);
    return r;
}
static ID3D11Resource *backbuffer(void) {
    ID3D11Resource *r = NULL;
    IDXGISwapChain *sc = gfx_swapchain();
    if (sc && FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Resource, (void **)&r))) r = NULL;
    return r;
}
static unsigned g_fx_frame = ~0u, g_fxend_frame = ~0u;
static const void *g_order[24];   // the views of the first frame with a scene, in order (logged once)
static unsigned g_norder;
static int g_order_state;         // 0 collecting, 1 this frame has its scene's HUD-less point, 2 logged

static void hudless(void) {
    g_hud_frame = g_n;
    jit_frame_end();
    uint8_t *c = gfx_ctx(), *ds = c ? AT(c, 0xFC8, uint8_t *) : NULL;
    ID3D11Resource *bb = backbuffer(), *depth = view_resource(ds ? AT(ds, 0x24, void *) : NULL);
    if (depth && depth != g_depth) {   // for fgb_motion_vectors(), called before this point in later frames
        if (g_depth) ID3D11Resource_Release(g_depth);
        ID3D11Resource_AddRef(depth);
        g_depth = depth;
    }
    // ReShade: its effects before the HUD-less copy, or, with this frame's SR round trip, on the upscaled image after it
    // (handed to the helper as frame generation's HUD-less image)
    int trip = S.sr && g_frame_scaled && bb && depth && g_vp_frame == g_n;
    if (g_rs && bb && !trip) rsl_effects(gfx_context(), bb, depth);
    if (bb && depth && g_vp_frame == g_n) {
        g_hud_this = 1;
        if (!g_order_state) g_order_state = 1;
        if (!S.sr || g_frame_scaled) fgb_hudless(bb, depth, g_vp);
        if (S.sr && !g_depth_bad && fgb_depth_failed()) {
            g_depth_bad = 1;
            sr_set(0);
            say("DLSS add-on: the game's depth is multisampled (its Anti-Aliasing is on MSAA) - upscaling off for this session, the game "
                "renders at full size; set Anti-Aliasing to Off in the game's graphics options");
            panel_note(L"Upscaling is off: set the game's Anti-Aliasing to Off and restart the game.");
            show();
        }
    }
    if (g_rs && trip && rsl_effects(gfx_context(), bb, depth)) fgb_hud_post(bb);
    if (g_rs && g_vp_frame == g_n) rsl_camera(g_vp);
    if (depth) ID3D11Resource_Release(depth);
    if (bb) ID3D11Resource_Release(bb);
}
static void view_enter(const void *vt) {
    if (g_order_state == 0 && g_norder < 24) g_order[g_norder++] = vt;
    if (vt == g_vt[V_FX] && g_fx_frame != g_n) {   // AMD FSR's reactive mask: the bound HDR scene target at the effects' entry
        uint8_t *c = gfx_ctx(), *rt = c && AT(c, 0xF80, UINT) ? AT(c, 0xF88, uint8_t *) : NULL;
        ID3D11Resource *r = view_resource(rt ? AT(rt, 0x20, void *) : NULL);
        g_fx_frame = g_n;
        if (r) fgb_react_begin(r), ID3D11Resource_Release(r);
    }
    if (vt == g_vt[V_FXEND] && g_fx_frame == g_n && g_fxend_frame != g_n) g_fxend_frame = g_n, fgb_react_end();
    const void *draw = ((const void *const *)vt)[0xB8 / 4];
    if ((draw == g_ui[0] || draw == g_ui[1] || draw == g_ui[2]) && g_hud_frame != g_n && fgb_active()) hudless();
}
static uintptr_t __thiscall my_render(void *view, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) {
    if (!render_thread() || g_sp >= 32) return t_render(view, a, b, c, d, e, f);
    const void *vt = *(const void *const *)view;
    g_stk[g_sp++] = vt;
    if (g_state == 1) view_enter(vt);
    uintptr_t r = t_render(view, a, b, c, d, e, f);
    g_sp--;
    return r;
}
// the main view's camera: the 64 bytes at camera +1B0h (view-projection, row-major, clip = M x [x y z 1], AGENT_LOG 94)
static uintptr_t __thiscall my_cam(void *self, const uint8_t *camera, const void *view) {
    if (g_state == 1 && camera && view && *(const void *const *)view == g_vt[V_MAIN] && render_thread()) memcpy(g_vp, camera + 0x1B0, 64), g_vp_frame = g_n;
    return t_cam(self, camera, view);
}
static void order_log(void) {   // once: the order the game drew its views in, and where the HUD-less point was
    static const char *const name[VIEWS] = {"main", "pre-pass 1", "pre-pass 2", "pre-pass 3", "effects", "tone mapping", "overlay"};
    char t[1200];
    int n = 0;
    for (unsigned i = 0; i < g_norder && n < (int)sizeof t - 64; i++) {
        const void *vt = g_order[i], *draw = ((const void *const *)vt)[0xB8 / 4];
        int k = 0;
        while (k < VIEWS && g_vt[k] != vt) k++;
        n += k < VIEWS ? _snprintf(t + n, sizeof t - n, "%s%s", i ? ", " : "", name[k])
                       : _snprintf(t + n, sizeof t - n, "%s%s+0x%X", i ? ", " : "", draw == g_ui[0] || draw == g_ui[1] || draw == g_ui[2] ? "UI " : "",
                                   (unsigned)((const uint8_t *)vt - g_game));
    }
    say("frame bridge: the first scene frame's views in order: %s (the HUD-less point is the first UI view's entry)", t);
}

// ------------------------------------------------------------------- the game's swap chain on a hidden window (section 1)
// The helper's flip-model swap chain needs the game's window to itself (AGENT_LOG 95), so the game's goes to a hidden
// window of the same size. Never exclusive fullscreen there (AGENT_LOG 106). SEQUENTIAL with one buffer: its contents
// stay after Present, so the game presents first (the panel, overlays, the 4K UI mod and ReShade draw in its present;
// DXGI presents the hidden one at sync 0, which the NVIDIA driver's pacing needs, AGENT_LOG 109) and the finished frame
// goes to the helper afterwards.
static HRESULT(__stdcall *r_getdesc)(IDXGISwapChain *, DXGI_SWAP_CHAIN_DESC *);
static HRESULT(__stdcall *r_gethwnd)(IDXGISwapChain1 *, HWND *);
// Other mods find the game's window through its swap chain (the 4K UI mod's F10 menu showed but took no clicks: AL 110),
// ReShade too (its menu's keys): the hidden one names the game's window.
static HRESULT __stdcall my_getdesc(IDXGISwapChain *sc, DXGI_SWAP_CHAIN_DESC *d) {
    HRESULT hr = r_getdesc(sc, d);
    if (SUCCEEDED(hr) && d && g_hid_wnd && d->OutputWindow == g_hid_wnd) d->OutputWindow = g_game_wnd;
    return hr;
}
static HRESULT __stdcall my_gethwnd(IDXGISwapChain1 *sc, HWND *h) {
    HRESULT hr = r_gethwnd(sc, h);
    if (SUCCEEDED(hr) && h && g_hid_wnd && *h == g_hid_wnd) *h = g_game_wnd;
    return hr;
}
static HMODULE module_of(const void *p) {
    HMODULE m = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &m);
    return m;
}
// once per class (all its objects share the table; a second hook over another mod's recursed, AL 106), and only while
// the slot holds the class's own function: never over another module's hook
static void slot_hook(void **vt, unsigned i, void *mine, void **orig, const char *name) {
    if (*orig) return;
    if (module_of(vt[i]) != module_of(vt)) {
        wchar_t n[MAX_PATH] = L"?";
        GetModuleFileNameW(module_of(vt[i]), n, MAX_PATH);
        say("frame bridge: %s of the game's swap chain is another module's (%ls) - left to it; other mods may see the hidden window", name,
            wcsrchr(n, L'\\') ? wcsrchr(n, L'\\') + 1 : n);
        *orig = (void *)1;   // asked once
        return;
    }
    *orig = vt[i];
    poke(&vt[i], &mine, sizeof mine);
}
static void hook_class(IDXGISwapChain *native) {
    void **vt = *(void ***)native;
    IDXGISwapChain1 *s1 = NULL;
    slot_hook(vt, offsetof(IDXGISwapChainVtbl, GetDesc) / sizeof(void *), (void *)my_getdesc, (void **)&r_getdesc, "GetDesc");
    if (SUCCEEDED(IDXGISwapChain_QueryInterface(native, &IID_IDXGISwapChain1, (void **)&s1))) {   // GetHwnd: where IDXGISwapChain1 is the same object
        if ((void *)s1 == (void *)native) slot_hook(vt, offsetof(IDXGISwapChain1Vtbl, GetHwnd) / sizeof(void *), (void *)my_gethwnd, (void **)&r_gethwnd, "GetHwnd");
        IDXGISwapChain1_Release(s1);
    }
}
static int g_creating;
static IDXGISwapChain *g_native;   // the real swap chain ReShade named while the game's was made
static int sc_is_ours(void *native) {   // reshade.cpp, from ReShade's init_swapchain event: the game's swap chain is being made
    if (!g_creating || !native) return 0;
    g_native = native;
    if (g_hid_wnd) hook_class(native);   // ReShade's runtime asks for the window right away
    return 1;
}
static void reshade_find(void) {   // ReShade as the game's dxgi.dll or d3d11.dll (the two the game loads): linked once, before its first swap chain
    static int tried;
    static const wchar_t *const dll[2] = {L"dxgi.dll", L"d3d11.dll"};
    for (int i = 0; i < 2 && !tried; i++) {
        HMODULE m = GetModuleHandleW(dll[i]);
        if (!m || !GetProcAddress(m, "ReShadeRegisterAddon")) continue;
        wchar_t state[MAX_PATH];   // the far plane the mod wrote last (ReShade saves it in the player's preset)
        tried = 1;
        _snwprintf(state, MAX_PATH, L"%ls\\reshade_link.txt", g_fb);
        g_rs = rsl_attach(module_of((const void *)reshade_find), m, sc_is_ours, state);
    }
    tried = 1;
}
static HWND hidden_window(UINT w, UINT h) {
    if (!g_hid_wnd) {
        WNDCLASSW wc = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"fgb_hidden"};
        RegisterClassW(&wc);
        g_hid_wnd = CreateWindowExW(0, L"fgb_hidden", L"", WS_POPUP, 0, 0, (int)w, (int)h, NULL, NULL, wc.hInstance, NULL);
    } else SetWindowPos(g_hid_wnd, NULL, 0, 0, (int)w, (int)h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    return g_hid_wnd;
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
    panel_note(note);
    show();
}
static void started(ID3D11Device *dev) {   // the helper is ready: every setting goes to it
    if ((unsigned)S.fg > fgb_fg_max()) S.fg = (int)fgb_fg_max();   // the GPU's rules (helper.c logged them)
    g_refresh = refresh_hz(g_game_wnd);
    cap_apply();
    sr_set(S.sr);
    fgb_set_preset(PRESET_NGX[S.preset]);
    if (g_sharp_auto && S.sharp == 2 && fgb_sr_backend() == 2) S.sharp = 3, say("DLSS add-on: sharpness high, the default with AMD FSR upscaling"), settings_save();
    g_sharp_auto = 0;
    fgb_set_sharpness(SHARP_CON[S.sharp]);
    fgb_set_vsync(S.vsync);
    if (!S.vsync && !fgb_helper_has_vsync()) say("DLSS add-on: V-Sync off needs add-on version 7 - its helper keeps V-Sync on");
    if (fgb_driver_vsync() >= 2)   // the driver's choice wins over the panel's (AGENT_LOG 157)
        say("DLSS add-on: V-Sync is %s in NVIDIA's settings (Control Panel / app, global profile) - the panel's V-Sync choice has no effect",
            fgb_driver_vsync() == 2 ? "forced on" : fgb_driver_vsync() == 3 ? "forced off" : "Fast Sync");
    if (!fgb_helper_has_presets())
        say("DLSS add-on: its helper is older than this engine fix (add-on version 4 or older) - the DLSS preset choice needs the add-on updated; everything else works");
    if (!fgb_fg_max()) say("motion pass: off - this GPU has no frame generation, which per-object motion is for");   // RTX 20 / 30: it would only cost fps
    else if (fgm_init(dev, gfx_context(), fgb_mv_texture(), g_w, g_h)) fgb_set_motion(fgm_pass), fgm_set_enabled(S.mv), g_motion = g_motion_ok = 1;
    show();
}
// The add-on is installed but did not start (its helper failed, a GPU without it): the game presents as without it and
// the panel opens over its frames with a note why (a dead key was taken for a key conflict, AGENT_LOG 201, 203).
static void start_failed(ID3D11Device *dev) {
    static wchar_t gpu[200];
    int d12 = !dev || fgb_d3d12_ok(dev);
    g_failed = 1;
    fgb_release_gpu();
    if (g_hid_wnd) DestroyWindow(g_hid_wnd), g_hid_wnd = NULL;
    if (!d12) {   // the card itself: said by name, in the pop-up too
        _snwprintf(gpu, 200, L"%ls can't run DLSS or AMD FSR: it lacks DirectX 12 feature level 12_0.", p_gpu()[0] ? p_gpu() : L"This graphics card");
        say("DLSS add-on: the game's graphics card (%ls) has no Direct3D 12 feature level 12_0 - DLSS and AMD FSR cannot run on it", p_gpu());
    }
    panel_note(d12 ? L"The upscaling add-on did not start - see heapfix.log in the game folder. Choices made here are saved." : gpu);
    say("settings panel: available over the game's frames (the add-on did not start)");
    show();
}
// in place of the game's one CreateSwapChain call (the 5 bytes mov eax,[ecx]; call [eax+28h] in r_swapdesc): the same
// call on the same factory object (ReShade's wrapper or DXGI's, with other mods' hooks), with a changed copy of the
// game's description; the game's own (renderer +128h) is not edited
static HRESULT __stdcall my_create(IDXGIFactory *f, IUnknown *dev, DXGI_SWAP_CHAIN_DESC *d, IDXGISwapChain **out) {
    uint8_t *r = gfx_renderer();
    if (!r || !d || out != &AT(r, 0x110, IDXGISwapChain *)) return IDXGIFactory_CreateSwapChain(f, dev, d, out);   // the second one (+114h): as it is
    DXGI_SWAP_CHAIN_DESC c = *d;
    RECT rc = {0};
    GetClientRect(d->OutputWindow, &rc);
    UINT w = d->BufferDesc.Width ? d->BufferDesc.Width : (UINT)rc.right, h = d->BufferDesc.Height ? d->BufferDesc.Height : (UINT)rc.bottom;
    g_tid = GetCurrentThreadId();
    reshade_find();
    if (g_state == 0) {   // the start: before the game's swap chain exists on its window (the helper's was refused beside it)
        wchar_t exe[MAX_PATH];
        _snwprintf(exe, MAX_PATH, L"%ls\\helper64.exe", g_fb);
        g_w = w, g_h = h;
        g_state = w && h && hidden_window(w, h) && fgb_start(gfx_device(), gfx_context(), d->OutputWindow, w, h, d->BufferDesc.Format, exe, g_fb, g_fb, (unsigned)S.fg) ? 1 : 2;
        if (g_state == 1) {
            g_game_wnd = d->OutputWindow;
            if (!d->Windowed) say("frame bridge: the game asked for exclusive fullscreen - it runs as a borderless window while the add-on is on");
            started(gfx_device());
        } else start_failed(gfx_device());
    }
    // After the bridge a swap chain on the game's window is never shown (the window keeps the helper's last frame, AL 107):
    // the game's next ones go to the hidden window too and their frames reach the window through the fallback.
    int hide = w && h && g_game_wnd && d->OutputWindow == g_game_wnd && hidden_window(w, h);
    if (hide) {
        c.OutputWindow = g_hid_wnd, c.BufferDesc.Width = w, c.BufferDesc.Height = h, c.Windowed = TRUE;
        c.BufferCount = 1, c.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;   // the back buffer keeps its picture after Present
    }
    g_creating = hide, g_native = NULL;
    HRESULT hr = IDXGIFactory_CreateSwapChain(f, dev, &c, out);
    g_creating = 0;
    if (FAILED(hr) && hide) {
        say("frame bridge: game swapchain on the hidden window failed (0x%08lX) - %s", (unsigned long)hr, g_state == 1 ? "bridge off" : "made as the game asks");
        if (g_state == 1) bridge_off(L"DLSS is off - restart the game to turn it back on. Choices made here are saved.");
        hide = 0;
        hr = IDXGIFactory_CreateSwapChain(f, dev, d, out);
    }
    g_hid_sc = SUCCEEDED(hr) && hide && out ? *out : NULL;
    if (g_hid_sc) {
        hook_class(g_native ? g_native : g_hid_sc);
        if (g_native && (void *)g_native != (void *)g_hid_sc) say("ReShade: the game's swapchain is ReShade's wrapper - the frames go to the helper after ReShade's present (its menu and effects first)");
        if (g_state == 2) say("frame bridge: the new swapchain is on a hidden window too; the mod shows its frames");
    }
    return hr;
}
// renderer slot 54h: while the game's swap chain is on the hidden window it never goes exclusive fullscreen there (it
// covered the screen and the game froze at its start screen, AGENT_LOG 106): the game runs as a borderless window
static uintptr_t __thiscall my_fullscreen(uint8_t *r, uintptr_t fs) {
    static int said;
    if (g_hid_sc && AT(r, 0x110, IDXGISwapChain *) == g_hid_sc && (uint8_t)fs) {
        if (!said++) say("frame bridge: the game switches to fullscreen - kept as a borderless window");
        fs &= ~(uintptr_t)0xFF;
    }
    return g_fullscreen(r, fs);
}

// --------------------------------------------------------------------------------------------------- the frame's end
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
static void switch_now(void) {   // a new helper (the picked technology), then every setting again (AGENT_LOG 165, 173)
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
// The game's present (gfx.h), the add-on's frame end. The game's own present runs first, with everything other code
// draws inside it; then the finished back buffer goes to the helper (running) or to the fallback (after the bridge).
static uintptr_t __thiscall my_present(uint8_t *r, uintptr_t a, uintptr_t b) {
    static int inside;
    if (inside) return g_present(r, a, b);   // a present inside a present (another program's message pump under DXGI): passed on as it is
    inside = 1;
    g_tid = GetCurrentThreadId();
    int hidden = g_hid_sc && AT(r, 0x110, IDXGISwapChain *) == g_hid_sc;
    ID3D11Resource *bb = hidden ? backbuffer() : NULL;
    if (g_state == 1 && hidden) {
        D3D11_TEXTURE2D_DESC td = {0};
        if (bb) ID3D11Texture2D_GetDesc((ID3D11Texture2D *)bb, &td);
        if (!bb || td.Width != g_w || td.Height != g_h || !fgb_active()) {   // shortcut: off for the session; the game restarts to get it back
            int alive = fgb_active();
            say("frame bridge: back buffer %ux%u (was %ux%u), helper %s - bridge off, game presents again", td.Width, td.Height, g_w, g_h, alive ? "running" : "gone");
            bridge_off(alive ? L"The game's size changed - restart the game to turn DLSS back on. Choices made here are saved."
                             : L"DLSS stopped (its helper closed) - restart the game to turn it back on. Choices made here are saved.");
        }
    }
    jit_frame_end();   // a frame without a HUD-less point
    uint8_t vsync = AT(r, 0x1DE1, uint8_t);
    if (hidden) AT(r, 0x1DE1, uint8_t) = 0;   // the hidden swap chain at sync 0: the present method's only reader of the byte
    uintptr_t ok = g_present(r, a, b);
    AT(r, 0x1DE1, uint8_t) = vsync;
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
    } else if (hidden && bb && g_state == 2) {
        if (fgb_fallback_frame(bb)) fgb_fallback_present(vsync != 0);   // through DXGI's own Present: other mods' hooks saw this frame on the game's chain
    }
    if (bb) ID3D11Resource_Release(bb);
    if (g_order_state == 1) g_order_state = 2, order_log();
    else if (!g_order_state) g_norder = 0;
    g_scene_last = g_hud_this, g_hud_this = 0;
    g_n++;
    jit_frame_start();
    inside = 0;
    return ok;
}
// the game lets go of its device and swap chain (a mode or size change, a lost device, the game's end): the bridge ends
// for the session (its helper and shared objects belong to this device) and every object of ours goes
static void device_gone(void) {
    if (g_state == 1) {
        say("frame bridge: the game makes a new device (a graphics settings change, a lost device, or the game closes) - DLSS off until the game restarts");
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
    if (g_bloom_game) ID3D11PixelShader_Release(g_bloom_game);
    if (g_bloom_ps) ID3D11PixelShader_Release(g_bloom_ps);
    if (g_bloom_cb) ID3D11Buffer_Release(g_bloom_cb);
    g_bloom_game = g_bloom_ps = NULL, g_bloom_cb = NULL;
    if (g_depth) ID3D11Resource_Release(g_depth);
    g_depth = NULL;
    fgb_fallback_close();   // it belongs to this swap chain
    fgb_release_gpu();
    g_hid_sc = g_native = NULL;
    memset(&g_avp, 0, sizeof g_avp);
}

// ---------------------------------------------------------------------- the exports other mods call (fgb_motion_api.h)
ID3D11Texture2D *__cdecl fgb_motion_vectors(FgbMotionInfo *info) {
    if (!info || info->size < sizeof *info) return NULL;
    info->version = FGB_MOTION_API_VERSION;
    info->copy_hook = (unsigned)fgm_copy_hooked();
    if (!g_tid || !render_thread()) return NULL;
    ID3D11Texture2D *t = g_state == 1 ? fgb_mv_texture() : NULL;
    if (!t || !fgb_active() || !g_depth || g_vp_frame != g_n || (S.sr && !g_frame_scaled) || !fgb_make_vectors(g_depth, g_vp)) return NULL;
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc(t, &d);
    info->frame = fgb_frames();
    info->per_object = g_motion && S.mv;   // the player's choice in the panel decides, for both mods
    info->render_w = S.sr ? g_rw : d.Width, info->render_h = S.sr ? g_rh : d.Height;
    info->tex_w = d.Width, info->tex_h = d.Height;
    info->jitter_x = S.sr ? g_jx : 0, info->jitter_y = S.sr ? g_jy : 0;
    ID3D11Texture2D_AddRef(t);
    return t;
}
int __cdecl fgb_state(FgbState *s) {   // any thread, no lock: the render thread's values as they are
    if (!s || s->size < sizeof *s) return 0;
    unsigned run = g_state == 1 && fgb_active();
    s->version = FGB_STATE_VERSION;
    s->running = run;
    s->sr_mode = run ? (unsigned)S.sr : 0;
    s->tex_w = g_w, s->tex_h = g_h;
    s->render_w = run && S.sr ? g_rw : g_w, s->render_h = run && S.sr ? g_rh : g_h;
    s->scaled = run && g_jit_on && (g_rw != g_w || g_rh != g_h);
    s->jitter_x = run && S.sr ? g_jx : 0, s->jitter_y = run && S.sr ? g_jy : 0;
    s->frame_generation = run ? (unsigned)S.fg : 0;
    s->per_object = g_motion && S.mv;
    s->frame = fgb_frames();
    return 1;
}
// d3d11's own function for a slot of the game's context: no slot of it is hooked by this DLL any more, so it is the
// slot's own pointer when that lies in d3d11.dll, else NULL; NULL before the game has its context
void *__cdecl fgb_d3d11_original(unsigned slot) {
    ID3D11DeviceContext *c = gfx_context();
    if (!c || slot >= sizeof(ID3D11DeviceContextVtbl) / sizeof(void *)) return NULL;
    void *fn = ((void **)c->lpVtbl)[slot];
    HMODULE d3d = GetModuleHandleW(L"d3d11.dll");
    return fn && d3d && module_of(fn) == d3d ? fn : NULL;
}

// --------------------------------------------------------------------------------------------------------- the install
static void patch_call(uint8_t *at, unsigned n, int push_ecx, const void *to) {   // n bytes at `at` become [push ecx;] call to, nops
    uint8_t b[16];
    memset(b, 0x90, sizeof b);
    unsigned k = 0;
    if (push_ecx) b[k++] = 0x51;
    b[k] = 0xE8;
    int32_t d = (int32_t)((const uint8_t *)to - (at + k + 5));
    memcpy(b + k + 1, &d, 4);
    poke(at, b, n);
}
static void *slot_swap(void **slot, const void *mine) {   // an entry of the game's own function table; returns the game's
    void *game = *slot;
    poke(slot, &mine, sizeof mine);
    return game;
}
int addon_install(void) {
    static struct site *const need[] = {&S_ad_render, &S_ad_cam, &S_ad_ui_a, &S_ad_ui_o, &S_ad_ui, &S_ad_vt_main, &S_ad_vt_pre12, &S_ad_vt_pre3,
                                        &S_ad_vt_fx, &S_ad_vt_fxend, &S_ad_vt_ovl, &S_ad_c_dtor, &S_ad_r_dtor, &S_ad_set_vp, &S_ad_get_vp,
                                        &S_ad_set_rt, &S_ad_set_ds, &S_ad_ps_cb, &S_ad_ps_samp, &S_ad_map, &S_ad_unmap, &S_ad_update,
                                        &S_ad_locks, &S_ad_unlocks, &S_ad_updates, &S_ad_ps_make, &S_ad_layout, &S_ad_swapdesc, &S_ad_fullscreen};
    enum { RENDER, CAM, UI_A, UI_O, UI, VT_MAIN, VT_PRE12, VT_PRE3, VT_FX, VT_FXEND, VT_OVL, C_DTOR, R_DTOR, SET_VP, GET_VP, SET_RT, SET_DS, PS_CB,
           PS_SAMP, MAP, UNMAP, UPDATE, LOCKS, UNLOCKS, UPDATES, PS_MAKE, LAYOUT, SWAPDESC, FULLSCREEN, SITES };
    uint8_t *at[SITES];
    char text[4096];
    _snwprintf(g_fb, MAX_PATH, L"%ls\\FrameBridge", g_dir);
    if (!in_game_dir(L"FrameBridge\\helper64.exe")) return 0;   // not installed: nothing of it, no line (as before)
    int file = file_text(L"settings.txt", text, sizeof text);   // read past 1 KB (AGENT_LOG 141)
    if (strstr(text, "\naddon=off") || !strncmp(text, "addon=off", 9))
        return say("DLSS add-on found but switched off (addon=off in FrameBridge\\settings.txt) - the game runs with the performance fix only"), 0;
    int ok = gfx_method(GFX_PRESENT) != NULL;
    for (int i = 0; i < SITES; i++)
        if (!(at[i] = site(need[i]))) ok = 0;   // every site is asked: each that differs gets its line
    void **ct = ok ? *(void ***)(at[C_DTOR] + 2) : NULL, **rt = ok ? *(void ***)(at[R_DTOR] + 0xE) : NULL;
    if (ok && (ct[0x54 / 4] != at[PS_SAMP] || ct[0x58 / 4] != at[PS_CB] || ct[0x7C / 4] != at[SET_DS] || ct[0x80 / 4] != at[SET_RT] ||
               ct[0x98 / 4] != at[SET_VP] || ct[0x9C / 4] != at[GET_VP] || rt[0x54 / 4] != at[FULLSCREEN]))
        ok = 0, say("upscaling add-on: the renderer's function tables are not the known ones");
    if (!ok) return say("this game build is not supported by the upscaling add-on - it stays off (the game runs as without it)"), 0;
    if (!gfx_on_device_gone(device_gone) || !(t_render = detour(at[RENDER], my_render, 6)))   // sub esp, 8BCh
        return say("upscaling add-on: no room for its hooks - it stays off"), 0;
    if (!(t_cam = detour(at[CAM], my_cam, 5))) return say("upscaling add-on: no room for its hooks - it stays off"), 0;   // push esi; mov esi, [esp+0Ch]

    S.sr = value(text, "super_resolution=", SR_K, 6, 2);        // default Quality (faster big battles)
    S.fg = value(text, "frame_generation=", FG_K, 4, 1);        // default 2x (cut to the GPU's at the start)
    S.mv = value(text, "motion_vectors=", MV_K, 2, 1);          // default per object ("Full", AGENT_LOG 179)
    S.cap = value(text, "frame_cap=", CAP_K, 5, 1);             // default auto
    S.preset = value(text, "dlss_preset=", PRESET_K, 5, 0);     // default: NVIDIA's per mode
    S.sharp = value(text, "sharpness=", SHARP_K, 4, 2);         // default medium
    S.vsync = value(text, "vsync=", VSYNC_K, 2, 1);             // default on
    S.fps = value(text, "fps_counter=", FPS_K, 5, 0);           // default off
    S.key = value(text, "panel_key=", KEY_K, 18, 7);            // default F8 (F12 is Steam's screenshot key, F11 the 4K UI mod's)
    S.tech = value(text, "technology=", TECH_K, 4, 0);          // default auto
    say("  technology: %s", S.tech == 1 ? "AMD FSR for upscaling and frame generation" : S.tech == 3 ? "DLSS upscaling + AMD FSR frame generation"
                            : S.tech == 2 ? "NVIDIA DLSS (AMD FSR where the GPU lacks it)" : "auto (NVIDIA DLSS where the GPU has it, AMD FSR for the rest)");
    // a changed default is applied once to files from before it: per_object before version 4 (AL 179), quality before 3;
    // sharpness missing or medium before 5 becomes high at the start if AMD FSR upscales (AL 194)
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

    g_vt[V_MAIN] = *(void **)(at[VT_MAIN] + 0x10), g_vt[V_PRE1] = *(void **)(at[VT_PRE12] + 0xB1), g_vt[V_PRE2] = *(void **)(at[VT_PRE12] + 0x191);
    g_vt[V_PRE3] = *(void **)(at[VT_PRE3] + 0xD), g_vt[V_FX] = *(void **)(at[VT_FX] + 0x4B), g_vt[V_FXEND] = *(void **)(at[VT_FXEND] + 5);
    g_vt[V_OVL] = *(void **)(at[VT_OVL] + 0x11);
    g_ui[0] = at[UI_A], g_ui[1] = at[UI_O], g_ui[2] = at[UI];
    g_map = (void *)at[MAP], g_unmap = (void *)at[UNMAP], g_update = (void *)at[UPDATE];
    g_cps = (void *)call_target(at[PS_MAKE] + 0x17);
    static const uint16_t lock[4] = {0x33, 0x9C, 0xFC, 0x153}, unlock[5] = {0x11, 0x33, 0x53, 0x71, 0x90}, update[2] = {0x1E, 0x4E};
    for (int i = 0; i < 4; i++) call_to(at[LOCKS] + lock[i], my_map);
    for (int i = 0; i < 5; i++) call_to(at[UNLOCKS] + unlock[i], my_unmap);
    for (int i = 0; i < 2; i++) call_to(at[UPDATES] + update[i], my_update);
    call_to(at[PS_MAKE] + 0x17, my_cps);
    patch_call(at[SET_VP] + 0x104, 8, 0, my_rsvp);     // mov ecx,[eax]; call [ecx+0B0h]
    patch_call(at[PS_CB] + 0x53, 6, 1, my_pscb);       // mov edx,[ecx]; push ecx; call [edx+40h]
    patch_call(at[PS_SAMP] + 0x49, 6, 1, my_pssamp);   // mov edx,[ecx]; push ecx; call [edx+28h]
    patch_call(at[SWAPDESC] + 0xB2, 5, 0, my_create);  // mov eax,[ecx]; call [eax+28h]
    uint8_t mov[5] = {0xB9};                           // mov eax,[edx]; mov ecx,[eax+2Ch] -> mov ecx, my_cil (its call ecx follows)
    void *cil = (void *)my_cil;
    memcpy(mov + 1, &cil, 4);
    poke(at[LAYOUT] + 0x218, mov, 5);
    g_set_rt = slot_swap(&ct[0x80 / 4], my_set_rt);
    g_set_ds = slot_swap(&ct[0x7C / 4], my_set_ds);
    g_get_vp = slot_swap(&ct[0x9C / 4], my_get_vp);
    g_fullscreen = slot_swap(&rt[0x54 / 4], my_fullscreen);
    g_present = gfx_wrap(GFX_PRESENT, my_present);
    g_draw = gfx_wrap(GFX_DRAW, my_draw), g_drawi = gfx_wrap(GFX_DRAW_INDEXED, my_drawi);
    g_drawii = gfx_wrap(GFX_DRAW_INDEXED_INSTANCED, my_drawii), g_drawn = gfx_wrap(GFX_DRAW_INSTANCED, my_drawn);
    say("upscaling add-on: in the game's renderer (views, camera, viewports, targets, samplers, its swap chain); the helper starts with the game's swap chain");
    return 1;
}
