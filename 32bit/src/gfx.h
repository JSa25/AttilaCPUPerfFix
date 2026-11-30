// The game's renderer, as the D3D parts (panel, Flag Wave, battle UI cache, the upscaling add-on's game side) use it.
// Nothing of Windows' D3D11 / DXGI is hooked here: the device, the swap chain and the window are read from the game's
// own renderer object, and the game's own present and draw methods are wrapped by swapping one entry of the game's own
// function tables (every call of them goes through those tables). Other mods' hooks on D3D / DXGI stay as they are.
#pragma once
#define COBJMACROS
#include "base.h"
#include <d3d11.h>

int gfx_install(void);                // 1: the renderer's code is the known one (only its shutdown thunk is redirected by this)

// From the renderer object; all NULL while the game has no device (before its first one, between two, at exit).
// The game makes its device single-threaded: D3D may only be used where the game uses it (inside the wrappers below).
uint8_t *gfx_renderer(void);          // the renderer object itself (fields: notes/renderer.md section 1)
uint8_t *gfx_ctx(void);               // its context object: D3D's context at +8, bound targets from +0F80h, viewport +1244h
ID3D11Device *gfx_device(void);
ID3D11DeviceContext *gfx_context(void);
IDXGISwapChain *gfx_swapchain(void);
HWND gfx_window(void);

// The game's own methods that can be wrapped. A wrapper has the method's convention and arguments and calls on to
// what gfx_wrap() gave it (the wrapper before it, or the game's method). Wrapped last = called first.
enum gfx_method {
    GFX_PRESENT,                  // renderer: uintptr_t __thiscall (renderer, a, b); IDXGISwapChain::Present is called inside
    GFX_DRAW,                     // context object: void __thiscall (ctx, vertices, start)
    GFX_DRAW_INDEXED,             // (ctx, indices, start, base vertex, vertices)
    GFX_DRAW_INDEXED_INSTANCED,   // (ctx, indices, instances, start index, base vertex, vertices); D3D's start instance is always 0
    GFX_DRAW_INSTANCED,           // (ctx, vertices, instances, start vertex, start instance)
    GFX_METHODS
};
uint8_t *gfx_method(enum gfx_method m);                    // the game's own function, NULL when gfx_install() failed
void *gfx_wrap(enum gfx_method m, const void *wrapper);    // NULL: not installed (the wrapper is then never called)

// f runs right before the game releases its device and swap chain (a mode or size change, exit): let go of every D3D
// object. Up to 8. 0: not installed or full.
int gfx_on_device_gone(void (*f)(void));
