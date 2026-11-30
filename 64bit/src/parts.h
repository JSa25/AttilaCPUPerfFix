// The parts' entry points, in the order main.c calls them (fixed for the rebuild: each part's author codes against it
// and asks for changes in their notes under "wanted in parts.h"). An install returns 0 = not installed (logged why),
// 1 = on, 2 = only part of it (logged which); each reads nothing of heapfix.ini's [fixes] switches (main does) but its
// own tuning keys.
#pragma once
#include "base.h"

int diag_install(int crash_logging);   // diag.c: system / settings / mods lines; with crash_logging the crash line and dumps
int heap_install(void);         // heap.c: the game's malloc family on mimalloc (memory_allocator)
int strings_install(void);      // strings.c: the game's strlen / memcmp through Windows' own (fast_string_functions)
int pool_install(void);         // pool.c: the campaign AI pool lookup (small_object_pools)
int sort_install(void);         // sort.c: render-list sorts (render_list_sorts); the two the loader sorts itself stay its own
int batch_install(void);        // passes.c: draw batching (battle_draw_batching); the loader's own two batch tests stay its own
int prefetch_install(void);     // passes.c: render-loop prefetch (render_loop_prefetch)
int height_install(void);       // height.c: campaign terrain heights cached (terrain_height_cache)
int texfix_install(void);       // texfix.c: battle texture compression (battle_textures)
int uikeep_install(void);       // uikeep.c: closed menus keep their textures (menu_textures; [tuning] menu_textures_kept)
int attrcache_install(void);    // attrcache.c: missing loose files answered without Windows (missing_file_cache)
int cull_install(void);         // cull.c: small parts of far-away soldiers not drawn ([tuning] culling)
void cull_level(int level);     // cull.c: 0 off, 1 light, 2 normal, 3 strong (main: at start and from the F8 panel)
int soundguard_install(void);   // soundguard.c: a sound without a buffer is silent instead of a crash (sound_crash_guard)
int texguard_install(void);     // texguard.c: textures freed while units still use them (texture_guard)
int script_install(void);       // script.c: the Lua extender, only with an attila64\lua_ext folder
int x87_install(void);          // x87.c: last of the code changes (it rewrites small blocks all over the game's code)

// The D3D side (the loader's DirectX 11 device: gfx.h)
int gfx_install(void);          // gfx.c: attila64.exe's import of D3D11CreateDevice; frames (each_frame), device gone
int panel_install(void);        // panel: the F8 panel ([mod] f8_panel)
int uicache_install(void);      // uicache.c: the battle's unit cards from a cache (battle_ui_cache)
int flag_install(void);         // flag.c: cloth banners (flag_wave, and a loaded pack with flagwave\flag_wave.txt = 1)
int addon_install(void);        // addon: the upscaling add-on's game side (only with FrameBridge\helper64.exe)

void culling_pick(int level);   // main.c, for the F8 panel: applied at once and saved in heapfix.ini
