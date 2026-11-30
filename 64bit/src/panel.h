// The engine fix's in-game panel (F8), its pop-ups, the FPS counter and the main-menu label, as main.c and the
// upscaling add-on's game side use them (64-bit: the 32-bit panel.h's interface, unchanged). All of it is drawn onto the
// loader's back buffer from a wrapper of its swap chain's Present (gfx.h). Nothing here needs d3d11.h.
#pragma once
#include <stddef.h>

// ---- the loader (main.c), at start, before the game's first frame
// 1: drawn on the game's frames, and a click or the wheel on the open panel does not reach the game;
// 2: drawn, but clicks on it reach the game too (the game's mouse events are not the known code); 0: no panel (logged).
// Needs gfx_install() == 1 before it. It wraps the swap chain's Present: a part that wraps it later runs before the panel.
int panel_install(void);
void panel_update(int state);    // 1: a newer version was installed, 2: Steam has one that could not be installed (pop-up, and a line on What's new); 0: none
void panel_whatsnew(void);       // the What's new pop-up: this version's first start
void panel_culling(int choice, int available);   // the Culling row: 0 off, 1 light, 2 normal, 3 strong; available 0: the cull is not installed (row greyed)
extern const float g_panel_cull_px[4];   // each choice's threshold, a part's height in pixels: 0, 16, 22, 28
extern int (*g_fgp_menu_label)(void);    // set by panel_install (name kept from the old panel): 1 while the game's menus are up = the label shows
// The panel calls: culling_pick(choice) in main.c for a pick on the Culling page; partcull_counts() and partcull_forced() in cull.c.
// panel_update: nothing calls it on 64-bit (the loader updates the plugin); kept with the 32-bit panel's drawing.

// ---- the upscaling add-on's game side. Without panel_addon() the panel has no upscaling page and asks nothing of it.
// Everything below is called on the render thread (or before the first frame).
struct panel_addon {
    // A pick on the upscaling page: called inside the frame, only when the value changed, after panel_state's copy
    // has it. None may be NULL. A function may call panel_state() / panel_note() itself.
    void (*sr)(int mode);          // 0 off, 1 DLAA (FSR: Native AA), 2 Quality, 3 Balanced, 4 Performance, 5 Ultra Performance
    void (*fg)(int frames);        // generated frames per rendered one: 0..3
    void (*motion)(int on);        // 1 Full (per object), 0 Fast (camera only)
    void (*cap)(int choice);       // 0 off, 1 auto, 2 / 3 / 4 = 60 / 90 / 120
    void (*preset)(int choice);    // 0 NVIDIA's default, 1..4 = J, K, L, M
    void (*sharp)(int choice);     // 0 off, 1 low, 2 medium, 3 high
    void (*vsync)(int on);
    void (*fps)(int corner);       // the FPS counter: 0 off, 1 top left, 2 top right, 3 bottom left, 4 bottom right
    void (*tech)(int sr_amd, int fg_amd);   // from the next start: 0 NVIDIA DLSS, 1 AMD FSR, for upscaling and for frame generation
    // Asked whenever the upscaling page is drawn again (and by Defaults).
    unsigned (*render_w)(void), (*render_h)(void);       // the size the game renders at now
    unsigned (*fg_max)(void);                            // generated frames this GPU allows: 0..3
    unsigned (*sr_backend)(void), (*fg_backend)(void);   // what runs now: 0 none, 1 NVIDIA, 2 AMD FSR
    void (*gpu_caps)(int *dlss_sr, int *dlss_fg);        // 1 each: this GPU has DLSS Super Resolution / DLSS Frame Generation
    const wchar_t *(*gpu_name)(void);                    // never NULL
};
struct panel_state {             // what the rows show (the panel changes its copy at a pick, then calls that pick's function)
    int sr, fg;                  // as panel_addon.sr / .fg; fg above fg_max() is shown as fg_max()
    int motion;                  // 1 Full, 0 Fast; row greyed: -1 not available this session, -2 needs frame generation
    int cap;                     // as panel_addon.cap
    unsigned cap_fps;            // the cap on rendered frames in effect, 0: none
    int preset, presets_ok;      // presets_ok 0: the add-on's helper cannot set presets (row greyed)
    int sharp;
    int vsync, vsync_ok;         // vsync_ok 0: the helper cannot set it (row greyed)
    int vsync_driver;            // NVIDIA's driver setting: 2 forced on, 3 forced off, 4 Fast Sync (row greyed); else 0
    int fps_corner;              // as panel_addon.fps
    int sr_amd, fg_amd;          // the technology picked for the next start, as panel_addon.tech
};
void panel_addon(const struct panel_addon *a);     // the upscaling page exists from now on and is the page the key opens; a is kept, not copied
void panel_state(const struct panel_state *s);     // copied; after panel_addon(), and again whenever something shown changed
void panel_fps(double game, double shown);         // the readout and the FPS counter (the counter shows once shown > 0); every 0.5 s or so
void panel_note(const wchar_t *text);              // shown in place of the frame rates, and as a pop-up when it is another pointer than the last; NULL: none. Kept, not copied.
void panel_key(int vk, const wchar_t *name);       // the key that opens and closes the panel (default VK_F8, L"F8"); name is copied (up to 15 characters)
// This frame's panel (key and mouse, then every part that shows) onto a target of the add-on's choosing, R8G8B8A8_UNORM,
// on the game's device: for frames the add-on shows itself, where the game's present is not what reaches the screen.
// The game's next present is then left undrawn, so calling on to it afterwards is fine. Without a call of this the
// panel draws on the game's back buffer inside the game's present. D3D's state is as before when it returns.
struct ID3D11RenderTargetView;
void panel_draw(struct ID3D11RenderTargetView *target, unsigned width, unsigned height);
