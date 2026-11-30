// ReShade's effects at the upscaling add-on's HUD-less point (add-on running, ReShade in the game folder as its dxgi.dll
// or d3d11.dll): this DLL registers as a ReShade add-on and runs the effects after DLSS / FSR and before the UI, with the
// scene depth as ReShade's DEPTH and the depth settings taken from the game's camera. ReShade 6.8.0's add-on API
// (third_party/reshade, API 20); the calls used are open in ReShade's standard download (its limited add-on build blocks
// only per-draw events, which this does not use). Why it is needed (AGENT_LOG 145, 146): ReShade wraps the game's device
// and swap chain, and without the link its effects never reached the frames the helper shows.
// Build: i686-w64-mingw32-clang++ -std=c++17 -O2 -fno-exceptions -fno-rtti -fno-threadsafe-statics -isystem third_party/reshade
#define WIN32_LEAN_AND_MEAN
#include "addon.h"
#include <stdio.h>
#include <string.h>
#include <reshade.hpp>

extern "C" void say(const char *fmt, ...);   // base.h
using namespace reshade::api;

static int (*s_is_ours)(void *native_swapchain);   // addon.c: 1 = the game's swap chain is being made
static uint64_t s_game_sc;                         // the real swap chain under the game's wrapper
static effect_runtime *s_rt;                       // its effect runtime
static ID3D11Texture2D *s_depth;                   // our copy of the scene depth (the game's is the depth target while effects run)
static ID3D11ShaderResourceView *s_depth_srv;
static int s_reversed = -1;                        // the depth's direction from the camera (-1 not known yet)
// The far plane the mod set last (FrameBridge\reshade_link.txt): ReShade saves it in the player's preset, so at the next
// start it must not be taken for the player's own value (it would then stay at the last battle's for good).
static wchar_t s_state[MAX_PATH];
static char s_far_mine[24];

static void fmt1(char *out, size_t n, float v) {   // "%.1f" without the C library's float printing (not linked here)
    double d = v > 0 && v < 2e8f ? (double)v * 10 : 0;   // exact: a float times 10 fits a double's mantissa
    int t = (int)d;
    if (d - t > 0.5 || (d - t == 0.5 && (t & 1))) t++;    // rounded to the nearest, ties to even, as printf rounds
    _snprintf(out, n, "%d.%d", t / 10, t % 10);
    out[n - 1] = 0;
}

static void on_init_swapchain(swapchain *sc, bool) {
    if (s_is_ours && s_is_ours((void *)(uintptr_t)sc->get_native())) s_game_sc = sc->get_native();
}
// another runtime (the fallback's swap chain, which shows the game's frames after the bridge stopped): those frames
// already carry the effects and ReShade's menu from the game's swap chain, so none here
static void on_init_runtime(effect_runtime *rt) {
    if (rt->get_native() != s_game_sc) {
        rt->set_effects_state(false);
        say("ReShade: a second swapchain (the mod's own) - ReShade's effects off on it (they are in the frames it shows)");
        return;
    }
    s_rt = rt;
    say("ReShade: effect runtime up (window %p) - its effects run at the mod's HUD-less point (after DLSS, before the UI)", rt->get_hwnd());
    char v[8];
    if (s_reversed >= 0 && !rt->get_preprocessor_definition("RESHADE_DEPTH_INPUT_IS_REVERSED", v))   // made again: the direction found
        rt->set_preprocessor_definition("RESHADE_DEPTH_INPUT_IS_REVERSED", s_reversed ? "1" : "0");
}
static void on_destroy_runtime(effect_runtime *rt) {
    if (rt == s_rt) s_rt = nullptr;
}
static void on_begin_effects(effect_runtime *rt, command_list *, resource_view, resource_view) {   // after ReShade's own depth add-on
    if (rt != s_rt || !s_depth_srv) return;
    resource_view v = {(uint64_t)(uintptr_t)s_depth_srv};
    rt->update_texture_bindings("DEPTH", v, v);
}

// The camera's view distance (w) at depth 0 and 1: which one is near (reversed or not), and their ratio = ReShade's
// RESHADE_DEPTH_LINEARIZATION_FAR_PLANE (ReShade.fxh: depth / (F - depth * (F - 1)) is (z - near) / (far - near) for
// F = far / near). 0 when the camera tells neither (no inverse, a point at infinity).
static int inverse4(const float *m, float *o) {
    float a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 8; c++) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r);
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++)
            if (__builtin_fabsf(a[r][c]) > __builtin_fabsf(a[p][c])) p = r;
        if (__builtin_fabsf(a[p][c]) < 1e-12f) return 0;
        for (int k = 0; k < 8; k++) { float t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            float f = a[r][c] / a[c][c];
            for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[r * 4 + c] = a[r][c + 4] / a[r][r];
    return 1;
}
static int depth_planes(const float vp[16], int *reversed, float *ratio) {
    float inv[16], w[2];
    if (!inverse4(vp, inv)) return 0;
    for (int k = 0; k < 2; k++) {
        float q[4], c[4] = {0, 0, (float)k, 1};
        for (int r = 0; r < 4; r++) q[r] = inv[r * 4] * c[0] + inv[r * 4 + 1] * c[1] + inv[r * 4 + 2] * c[2] + inv[r * 4 + 3] * c[3];
        if (__builtin_fabsf(q[3]) < 1e-12f) return 0;
        for (int r = 0; r < 3; r++) q[r] /= q[3];
        w[k] = vp[12] * q[0] + vp[13] * q[1] + vp[14] * q[2] + vp[15];
    }
    if (!(w[0] > 0 && w[1] > 0) || w[0] == w[1]) return 0;
    *reversed = w[0] > w[1];
    *ratio = *reversed ? w[0] / w[1] : w[1] / w[0];
    return 1;
}
// The player's own value wins; ReShade's default (its installer writes 1000.0) and the mod's last one do not count as
// theirs. A new value recompiles the effects (a hitch): only after the camera kept it for 60 frames within 5 %, and only
// for a change over 25 % (battle 13000 / campaign map 500 in the captures; a zoom does not count).
static float s_far_ratio, s_far_cand;
static unsigned s_far_steady;
static int s_far_kept;
static void far_plane(float ratio) {
    char v[24], r[24];
    if (s_far_ratio > 0 && __builtin_fabsf(ratio - s_far_ratio) < 0.25f * s_far_ratio) { s_far_steady = 0; return; }
    if (s_far_cand <= 0 || __builtin_fabsf(ratio - s_far_cand) > 0.05f * s_far_cand) { s_far_cand = ratio; s_far_steady = 0; return; }
    if (++s_far_steady < 60) return;
    s_far_steady = 0;
    s_far_ratio = ratio;
    fmt1(r, sizeof r, ratio);
    if (s_rt->get_preprocessor_definition("RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", v) && strcmp(v, "1000.0") && strcmp(v, "1000") && strcmp(v, s_far_mine)) {
        if (!s_far_kept++) say("ReShade: RESHADE_DEPTH_LINEARIZATION_FAR_PLANE is %s in the player's settings (the game's camera: %s) - kept", v, r);
        return;
    }
    memcpy(s_far_mine, r, sizeof s_far_mine);
    s_rt->set_preprocessor_definition("RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", r);
    char line[40];
    DWORD n = (DWORD)_snprintf(line, sizeof line, "far_plane=%s\r\n", r), w = 0;
    HANDLE f = s_state[0] ? CreateFileW(s_state, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL) : INVALID_HANDLE_VALUE;
    if (f != INVALID_HANDLE_VALUE) WriteFile(f, line, n, &w, NULL), CloseHandle(f);
    say("ReShade: RESHADE_DEPTH_LINEARIZATION_FAR_PLANE set to %s (the game's camera: far / near)", r);
}

extern "C" {

// once, before the game's first swap chain, when its dxgi.dll / d3d11.dll is ReShade (exports ReShadeRegisterAddon)
int rsl_attach(HMODULE self, HMODULE reshade, int (*swapchain_is_ours)(void *native_swapchain), const wchar_t *state_file) {
    s_is_ours = swapchain_is_ours;
    if (state_file) {
        char t[256] = {0};
        DWORD got = 0;
        lstrcpynW(s_state, state_file, MAX_PATH);
        HANDLE f = CreateFileW(s_state, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) ReadFile(f, t, sizeof t - 1, &got, NULL), CloseHandle(f);
        const char *p = strstr(t, "far_plane=");
        if (p && (p == t || p[-1] == '\n')) {
            p += 10;
            size_t n = strcspn(p, "\r\n");
            if (n >= sizeof s_far_mine) n = sizeof s_far_mine - 1;
            memcpy(s_far_mine, p, n);
            s_far_mine[n] = 0;
        }
    }
    if (!reshade::register_addon(self, reshade)) {
        say("ReShade: found, but it did not take the mod as an add-on (API %d) - ReShade runs as it would without the mod's link", RESHADE_API_VERSION);
        return 0;
    }
    reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
    reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_runtime);
    reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_runtime);
    reshade::register_event<reshade::addon_event::reshade_begin_effects>(on_begin_effects);
    say("ReShade: the mod is linked as a ReShade add-on (API %d)", RESHADE_API_VERSION);
    return 1;
}

// At the HUD-less point: ReShade's effects into the back buffer (ReShade saves and restores the game's state), with a copy
// of the scene depth as DEPTH; ReShade then skips its own effect pass at Present for this frame.
int rsl_effects(ID3D11DeviceContext *ctx, ID3D11Resource *bb, ID3D11Resource *depth) {
    static D3D11_TEXTURE2D_DESC s_fail;   // a depth that cannot be handed over (MSAA, another format): tried and said once
    if (!s_rt || !bb) return 0;
    ID3D11Device *dev = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;   // for this call only: a kept view made the game's ResizeBuffers fail
    ctx->GetDevice(&dev);
    if (FAILED(dev->CreateRenderTargetView(bb, nullptr, &rtv))) rtv = nullptr;
    D3D11_TEXTURE2D_DESC dd = {}, od = {};
    if (depth) static_cast<ID3D11Texture2D *>(depth)->GetDesc(&dd);
    if (s_depth) s_depth->GetDesc(&od);
    if (depth && memcmp(&dd, &s_fail, sizeof dd) && (!s_depth || od.Width != dd.Width || od.Height != dd.Height || od.Format != dd.Format)) {
        if (s_depth_srv) s_depth_srv->Release();
        if (s_depth) s_depth->Release();
        s_depth = nullptr, s_depth_srv = nullptr;
        D3D11_TEXTURE2D_DESC cd = dd;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE, cd.MiscFlags = 0, cd.CPUAccessFlags = 0, cd.Usage = D3D11_USAGE_DEFAULT;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS, sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, sd.Texture2D.MipLevels = 1;
        if (dd.Format != DXGI_FORMAT_R24G8_TYPELESS || dd.SampleDesc.Count != 1 || FAILED(dev->CreateTexture2D(&cd, nullptr, &s_depth)) ||
            FAILED(dev->CreateShaderResourceView(s_depth, &sd, &s_depth_srv))) {
            if (s_depth) s_depth->Release();
            s_depth = nullptr, s_fail = dd;
            say("ReShade: scene depth format %u (%u samples) not handed over - ReShade keeps its own depth", dd.Format, dd.SampleDesc.Count);
        }
    }
    if (s_depth && depth) ctx->CopyResource(s_depth, depth);
    dev->Release();
    if (!rtv) return 0;
    resource_view v = {(uint64_t)(uintptr_t)rtv};
    s_rt->render_effects(s_rt->get_command_queue()->get_immediate_command_list(), v, v);
    rtv->Release();
    return 1;
}

// The depth settings from the main camera: RESHADE_DEPTH_INPUT_IS_REVERSED once (unless the player has it), the far plane
// as far_plane() decides
void rsl_camera(const float view_projection[16]) {
    int rev;
    float ratio;
    char v[8];
    if (!s_rt || !depth_planes(view_projection, &rev, &ratio)) return;
    far_plane(ratio);
    if (s_reversed >= 0) return;
    s_reversed = rev;
    if (s_rt->get_preprocessor_definition("RESHADE_DEPTH_INPUT_IS_REVERSED", v)) {
        say("ReShade: RESHADE_DEPTH_INPUT_IS_REVERSED is %s in the player's settings (the game's depth: %s) - kept", v, rev ? "reversed" : "not reversed");
        return;
    }
    s_rt->set_preprocessor_definition("RESHADE_DEPTH_INPUT_IS_REVERSED", rev ? "1" : "0");
    say("ReShade: RESHADE_DEPTH_INPUT_IS_REVERSED set to %d (from the game's camera)", rev);
}

}
