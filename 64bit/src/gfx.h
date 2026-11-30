// The loader's DirectX 11 device, as the D3D parts (F8 panel, battle UI cache, Flag Wave, the upscaling add-on's game
// side) use it. Sol's loader draws the game with its own device; the plugin's way in is attila64.exe's import of
// D3D11CreateDevice. The loader is handed a context and a swap chain of ours: objects whose function tables are gfx's,
// each entry going on to the real object's own table at the moment of the call. So a part wraps a method in a table
// nobody else writes (d3d11's own table of the real context changes under hooks, notes/gfx.md), and another module's
// hooks on the real objects or on DXGI stay as they are and keep running behind ours.
#pragma once
#define COBJMACROS
#include "base.h"
#include <stddef.h>
#include <d3d11.h>
#include <dxgi1_2.h>

int gfx_install(void);   // 1: attila64.exe's import of D3D11CreateDevice goes through gfx; 0: it has none (another loader)

// The loader's current device and what goes with it; all NULL before its first device and after it closed it.
// D3D is used on the loader's drawing thread (the one that presents); the loader also fills buffers and textures from
// other threads through the context, so a part's context wrapper may run on any thread.
ID3D11Device *gfx_device(void);
ID3D11DeviceContext *gfx_context(void);   // the REAL immediate context: for a part's own drawing, which no wrapper sees
IDXGISwapChain *gfx_swapchain(void);      // the real swap chain the loader presents (an IDXGISwapChain1); NULL till made
HWND gfx_window(void);                    // that swap chain's window (the game's)
unsigned gfx_device_no(void);             // 1 for the first device, one more for each new one; 0: none yet
unsigned gfx_screen_no(void);             // one more at each new swap chain and each ResizeBuffers: the back buffer may differ

// A method of the context or the swap chain the loader calls through, by its index in the header's table, e.g.
// gfx_wrap(GFX_CTX(DrawIndexedInstanced), fn) or gfx_wrap_sc(GFX_SC(Present), fn). fn has the method's type (MS x64
// convention, `This` first: the loader's object, which is ours) and calls on to what gfx_wrap gave it, with the same
// `This`; a method of the context it wants for itself it calls on gfx_context(). Wrapped last = called first.
// NULL: no such slot (or IUnknown's, which are gfx's own). Wrap at install, before the game runs.
#define GFX_CTX(method) (offsetof(ID3D11DeviceContextVtbl, method) / sizeof(void *))
#define GFX_SC(method) (offsetof(IDXGISwapChain1Vtbl, method) / sizeof(void *))
#define GFX_DEV(method) (offsetof(ID3D11DeviceVtbl, method) / sizeof(void *))
void *gfx_wrap(unsigned slot, const void *fn);
void *gfx_wrap_sc(unsigned slot, const void *fn);
void *gfx_wrap_dev(unsigned slot, const void *fn);   // the device the loader calls through (gfx_device() stays the real one,
                                                     // whose calls no wrapper sees); DXGI is always given the real device
// each_frame (base.h) runs inside the swap chain's Present after every part's Present wrapper, right before DXGI's.

// The loader's CreateSwapChainForHwnd for its own device, before DXGI's: fn has the IDXGIFactory2 method's type (given
// the REAL device) and calls on to what this returned; it may pass another window and description. gfx still makes the
// result ours, and gfx_window() stays the window the loader passed (the game's). One wrapper; NULL when taken.
typedef HRESULT(STDMETHODCALLTYPE *gfx_make_fn)(IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *,
                                                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);
gfx_make_fn gfx_wrap_make(gfx_make_fn fn);

// f runs when the loader lets go of its device (dx_destroy: after its swap chain, before the device) while the device
// still lives: let go of every D3D object of it. Also before a new device if the loader never closed the last one.
// Up to 8. 0: full.
int gfx_on_device_gone(void (*f)(void));
