// The upscaling add-on's game side on 64-bit ("Upscaling and Framegen for Attila": DLSS / FSR through helper64.exe in
// <game>\FrameBridge), in three files; this is what they call on each other (the 32-bit addon.h's interface, less what
// 64-bit has no use for: the fallback swap chain, ReShade's link, the exports for the 4K UI mod; notes/addon.md 3).
//   addon.c         life cycle, the hooks (game views and camera; the loader's device, context and swap chain through
//                   gfx.h), the upscaling glue, FrameBridge\settings.txt, the F8 panel's upscaling page
//   addon_helper.c  the helper process and the contract with it, the GPU steps of a frame, pacing (32-bit helper.c)
//   addon_motion.c  the per-object motion-vector pass (32-bit motion.c with the 64-bit game's table)
#pragma once
#define COBJMACROS
#include "base.h"
#include <d3d11.h>
#include <dxgi.h>

// ---- addon_helper.c (as rewrite/enginefix32/src/addon.h, the fallback left out)
int fgb_start(ID3D11Device *dev, ID3D11DeviceContext *ctx, HWND game_window, UINT w, UINT h, DXGI_FORMAT format, const wchar_t *helper_exe,
              const wchar_t *streamline_dir, const wchar_t *log_dir, unsigned frames_to_generate);
void fgb_stop(void);
void fgb_release_gpu(void);                    // the game's device goes: every D3D object of this file is let go
int fgb_active(void);
int fgb_launched(void);                        // a helper process was started this session (64-bit: its swap chain may have been on the window)
int fgb_can_restart(void);
int fgb_restart(unsigned tech);                // only at the end of a Present; then every setting is given again
int fgb_fences_lost(void);
void fgb_set_tech(unsigned tech);              // 0 NVIDIA only, 1 auto, 2 AMD FSR for both, 3 DLSS + AMD FSR frame generation
void fgb_set_sr(int on, UINT render_w, UINT render_h);
void fgb_set_fg(unsigned frames_to_generate);
void fgb_set_preset(unsigned preset);
void fgb_set_sharpness(float con);
void fgb_set_vsync(int on);
void fgb_set_frame_limit(unsigned microseconds);
void fgb_set_motion(int (*pass)(ID3D11Resource *depth, float jx, float jy));
unsigned fgb_fg_max(void), fgb_sr_backend(void), fgb_fg_backend(void), fgb_frames(void), fgb_shown(void);
UINT fgb_render_w(void), fgb_render_h(void);
int fgb_helper_has_presets(void), fgb_helper_has_vsync(void), fgb_driver_vsync(void), fgb_depth_failed(void);
void fgb_gpu_caps(int *dlss_sr, int *dlss_fg);
const wchar_t *fgb_gpu_name(void);
int fgb_d3d12_ok(ID3D11Device *dev);
void fgb_jitter(float *jx, float *jy);
void fgb_react_begin(ID3D11Resource *hdr);
void fgb_react_end(void);
int fgb_make_vectors(ID3D11Resource *depth, const float view_projection[16]);
ID3D11Texture2D *fgb_mv_texture(void);
void fgb_fill_begin(void);
void fgb_fill_end(UINT render_w, UINT render_h);
void fgb_hudless(ID3D11Resource *backbuffer, ID3D11Resource *depth, const float view_projection[16]);
void fgb_hud_post(ID3D11Resource *backbuffer);
void fgb_present(ID3D11Resource *backbuffer);

// ---- addon_motion.c
int fgm_install(void);                         // at addon_install (no game code runs yet): the three record copies go to fgm_copy
int fgm_init(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *vectors, UINT w, UINT h);
void fgm_release(void);
void fgm_set_enabled(int on);
void fgm_layout_created(const void *layout, const D3D11_INPUT_ELEMENT_DESC *elements, UINT n, unsigned long long shader_hash);
void fgm_mapped(ID3D11Resource *buffer, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE *mapped);
void fgm_draw(ID3D11DeviceContext *ctx, UINT indices, UINT instances, UINT start_index, INT base_vertex, UINT start_instance);
int fgm_pass(ID3D11Resource *depth, float jx, float jy);
void fgm_frame_end(void);
