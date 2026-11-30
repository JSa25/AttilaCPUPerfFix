// The upscaling add-on's game side ("Upscaling and Framegen for Attila": DLSS / FSR through the 64-bit helper64.exe
// in <game>\FrameBridge), in four files; this is what they call on each other. Fixed for the rebuild: each file's
// author codes against it and asks for changes in their notes ("wanted in addon.h") instead of editing it.
//   addon.c     the life cycle, the hooks in the game's renderer, the upscaling glue (jitter, render size, mip bias,
//               bloom), FrameBridge\settings.txt, the three exports other mods call   (specification: notes/bridge_spec_a.md)
//   helper.c    the helper process and the contract with it, the GPU steps of a frame, presenting and pacing, the
//               fallback swap chain                                                   (notes/bridge_spec_b.md 1, 2)
//   motion.c    the per-object motion-vector pass                                     (notes/bridge_spec_b.md 3)
//   reshade.cpp ReShade's effects at the HUD-less point                               (notes/bridge_spec_a.md 6)
// The names and argument lists are the old code's (heapfix/fgbridge.c, fgmotion.c, rslink.cpp), so the two
// specifications' citations say what each must do; only the release build's functions are here, and none takes a log
// function any more (say() from base.h).
#pragma once
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#ifdef __cplusplus
extern "C" {
#endif

// ---- addon.c
int addon_install(void);   // 1: the add-on is there, not switched off, and its hooks fit (then the game runs through it)

// ---- helper.c: the helper process and the frame's GPU steps
// Start at the game's swap chain creation; 0: not started (the reason is logged, the game goes on without the add-on).
int fgb_start(ID3D11Device *dev, ID3D11DeviceContext *ctx, HWND game_window, UINT w, UINT h, DXGI_FORMAT format, const wchar_t *helper_exe,
              const wchar_t *streamline_dir, const wchar_t *log_dir, unsigned frames_to_generate);
void fgb_stop(void);
void fgb_release_gpu(void);                    // the game's device goes: every D3D object of this file is let go
int fgb_active(void);                          // the bridge runs: block there, no error, the helper alive
int fgb_can_restart(void);
int fgb_restart(unsigned tech);                // only at the end of a Present; then every setting is given again
int fgb_fences_lost(void);
// settings (kept and given to the helper; before the start they wait for it)
void fgb_set_tech(unsigned tech);              // 0 NVIDIA only, 1 auto, 2 AMD FSR for both
void fgb_set_sr(int on, UINT render_w, UINT render_h);
void fgb_set_fg(unsigned frames_to_generate);
void fgb_set_preset(unsigned preset);
void fgb_set_sharpness(float con);             // RCAS: 0 off, else exp2(-stops)
void fgb_set_vsync(int on);
void fgb_set_frame_limit(unsigned microseconds);
void fgb_set_motion(int (*pass)(ID3D11Resource *depth, float jx, float jy));   // the motion pass, run inside fgb_make_vectors
// answers
unsigned fgb_fg_max(void), fgb_sr_backend(void), fgb_fg_backend(void), fgb_frames(void), fgb_shown(void);
UINT fgb_render_w(void), fgb_render_h(void);
int fgb_helper_has_presets(void), fgb_helper_has_vsync(void), fgb_driver_vsync(void), fgb_depth_failed(void);
void fgb_gpu_caps(int *dlss_sr, int *dlss_fg);
const wchar_t *fgb_gpu_name(void);
int fgb_d3d12_ok(ID3D11Device *dev);
// a frame, in the order the game's passes reach them
void fgb_jitter(float *jx, float *jy);         // this frame's sub-pixel shift (0, 0 with super resolution off)
void fgb_react_begin(ID3D11Resource *hdr);     // entry of the transparent-effects stage: the bound HDR scene target
void fgb_react_end(void);                      // entry of the stage after it
int fgb_make_vectors(ID3D11Resource *depth, const float view_projection[16]);   // once a frame, the first caller
ID3D11Texture2D *fgb_mv_texture(void);
void fgb_fill_begin(void);                     // the motion pass, around its model draws (hole fill for AMD backends)
void fgb_fill_end(UINT render_w, UINT render_h);
void fgb_hudless(ID3D11Resource *backbuffer, ID3D11Resource *depth, const float view_projection[16]);   // the HUD-less point
void fgb_hud_post(ID3D11Resource *backbuffer); // after ReShade's effects on the upscaled picture
void fgb_present(ID3D11Resource *backbuffer);  // in place of the game's Present; returns when the helper has shown the frame before
// the fallback: the bridge ended this session and the game's swap chain is on a hidden window
IDXGISwapChain *fgb_fallback_frame(ID3D11Resource *backbuffer);   // the swap chain to present instead, or NULL
HRESULT fgb_fallback_present(UINT sync);       // presents it through DXGI's own Present (other mods' Present hooks do not see the fallback's frames)
IDXGISwapChain *fgb_fallback_sc(void);
HWND fgb_fallback_window(void);
void fgb_fallback_close(void);

// ---- motion.c: per-object motion vectors (fgb_set_motion(fgm_pass))
int fgm_init(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *vectors, UINT w, UINT h);
void fgm_release(void);
void fgm_set_enabled(int on);
extern int g_fgm_in_pass;                      // 1 while the pass sets D3D state of its own: addon.c's hooks must not take those calls for the game's
void fgm_layout_created(const void *layout, const D3D11_INPUT_ELEMENT_DESC *elements, UINT n, unsigned long long shader_hash);
void fgm_mapped(ID3D11Resource *buffer, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE *mapped);
void *__cdecl fgm_copy(void *dst, const void *src, size_t n);   // in place of the game's memcpy call in its instance-record copy (motion.c owns that game site)
int fgm_copy_hooked(void);                     // 1: that call goes to fgm_copy (the export's copy_hook)
void fgm_draw(ID3D11DeviceContext *ctx, UINT indices, UINT instances, UINT start_index, INT base_vertex, UINT start_instance);
int fgm_pass(ID3D11Resource *depth, float jx, float jy);   // 1: models were drawn into the vectors
void fgm_frame_end(void);

// ---- reshade.cpp (ReShade 6.8.0 add-on API; only with the add-on running and ReShade in the process)
int rsl_attach(HMODULE self, HMODULE reshade, int (*swapchain_is_ours)(void *native_swapchain), const wchar_t *state_file);
int rsl_effects(ID3D11DeviceContext *ctx, ID3D11Resource *backbuffer, ID3D11Resource *depth);   // 1: the effects ran on the HUD-less picture
void rsl_camera(const float view_projection[16]);

#ifdef __cplusplus
}
#endif
