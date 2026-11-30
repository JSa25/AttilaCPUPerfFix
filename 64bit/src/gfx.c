// The loader's DirectX 11 device for the D3D parts (gfx.h), and the frame point: frames counted, each_frame, and with
// attila64\fps_on.txt at start the frame times in attila64\fps_log.csv (the 32-bit format).
//
// What it relies on (notes/gfx.md section 1: Sol's loader source 1.3.20, and the installed 1.3.33 attila64.exe read in
// its code):
// - attila64.exe calls its import of D3D11CreateDevice in three places: the start-up test of DirectX 11 (before plugins
//   load; both objects released at once) and dx_create_device's two tries, on the drawing thread. So every call that
//   reaches gfx is the game's device. The loader asks for device and context.
// - dx_create_device takes the device's IDXGIDevice -> adapter -> IDXGIFactory2 and makes its swap chain with that
//   factory's CreateSwapChainForHwnd; a new size is ResizeBuffers on it, a new window a new swap chain the same way, and
//   the device stays (dx_resize_screen).
// - It uses its context and swap chain only through their tables (its menu button too), and releases each once, in
//   dx_destroy: back buffer view, its ID3D11DeviceContext1, swap chain, Flush, context, device.
// So the import goes to create(), which hands the loader a context of ours; the factory's CreateSwapChainForHwnd entry
// (DXGI's class table: the one table of Windows' objects written) hands it a swap chain of ours. Our context's last
// Release is the loader letting go of its device: the parts are told there.
#include "gfx.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

enum { NCTX = sizeof(ID3D11DeviceContextVtbl) / sizeof(void *), NSC = sizeof(IDXGISwapChain1Vtbl) / sizeof(void *),
       NDEV = sizeof(ID3D11DeviceVtbl) / sizeof(void *), NFWD = 128 };
_Static_assert(NCTX <= NFWD && NSC <= NFWD && NDEV <= NFWD, "a forwarder for every method");

// Forwarder k of 128, 16 bytes apart: rcx = the real object (at +8 of ours), then on through ITS table's entry k as it
// is at this moment. The other arguments are left as they are, so one form serves every method.
__attribute__((naked, aligned(16))) static void fwd(void) {
    __asm__(".p2align 4\n .set gfx_k, 0\n .rept 128\n movq 8(%rcx), %rcx\n movq (%rcx), %rax\n jmpq *(8 * gfx_k)(%rax)\n"
            " .p2align 4\n .set gfx_k, gfx_k + 1\n .endr\n");
}
#define FWD(k) ((void *)((uint8_t *)fwd + 16 * (k)))

struct obj { void **vt; IUnknown *real; volatile LONG refs, gone; };   // a COM object: its table first
static void *g_ctx_vt[NCTX], *g_sc_vt[NSC], *g_dev_vt[NDEV];   // our objects' tables (gfx_wrap* write them)
static struct obj *g_ctx, *g_sc, *g_devo;     // the loader's current context, swap chain and device (ours)
static ID3D11Device *g_dev;
static HWND g_wnd;
static volatile LONG g_dev_no, g_screen_no;
static void (*g_gone[8])(void), (*g_each[8])(void);
volatile LONG g_frames;

ID3D11Device *gfx_device(void) { return g_dev; }
ID3D11DeviceContext *gfx_context(void) { return g_ctx ? (ID3D11DeviceContext *)g_ctx->real : NULL; }
IDXGISwapChain *gfx_swapchain(void) { return g_sc ? (IDXGISwapChain *)g_sc->real : NULL; }
HWND gfx_window(void) { return g_sc ? g_wnd : NULL; }
unsigned gfx_device_no(void) { return (unsigned)g_dev_no; }
unsigned gfx_screen_no(void) { return (unsigned)g_screen_no; }

static void *slot_wrap(void **t, unsigned n, unsigned slot, const void *fn) {
    if (slot < 3 || slot >= n || !t[slot]) return NULL;
    void *next = t[slot];
    t[slot] = (void *)fn;
    return next;
}
void *gfx_wrap(unsigned slot, const void *fn) { return slot_wrap(g_ctx_vt, NCTX, slot, fn); }
void *gfx_wrap_sc(unsigned slot, const void *fn) { return slot_wrap(g_sc_vt, NSC, slot, fn); }
void *gfx_wrap_dev(unsigned slot, const void *fn) { return slot_wrap(g_dev_vt, NDEV, slot, fn); }
int gfx_on_device_gone(void (*f)(void)) {
    for (int i = 0; i < 8; i++)
        if (!g_gone[i]) return g_gone[i] = f, 1;
    return 0;
}
void each_frame(void (*f)(void)) {
    for (int i = 0; i < 8; i++)
        if (!g_each[i]) { g_each[i] = f; return; }
}
static void gone(struct obj *ctx) {   // once per device
    if (!InterlockedExchange(&ctx->gone, 1))
        for (int i = 0; i < 8 && g_gone[i]; i++) g_gone[i]();
}

// ---- our objects' IUnknown: what they are themselves; any later interface (the loader takes ID3D11DeviceContext1 for
// ClearView) is the real object's, whose calls no wrapper sees
static const IID *const CTX_IS[] = {&IID_IUnknown, &IID_ID3D11DeviceChild, &IID_ID3D11DeviceContext, NULL};
static const IID *const SC_IS[] = {&IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIDeviceSubObject, &IID_IDXGISwapChain, &IID_IDXGISwapChain1, NULL};
static const IID *const DEV_IS[] = {&IID_IUnknown, &IID_ID3D11Device, NULL};
static HRESULT STDMETHODCALLTYPE o_query(struct obj *o, REFIID id, void **out) {
    for (const IID *const *i = o->vt == g_ctx_vt ? CTX_IS : o->vt == g_sc_vt ? SC_IS : DEV_IS; out && *i; i++)
        if (IsEqualIID(id, *i)) return InterlockedIncrement(&o->refs), *out = o, S_OK;
    return o->real->lpVtbl->QueryInterface(o->real, id, out);
}
static ULONG STDMETHODCALLTYPE o_addref(struct obj *o) { return (ULONG)InterlockedIncrement(&o->refs); }
static ULONG STDMETHODCALLTYPE o_release(struct obj *o) {
    LONG n = InterlockedDecrement(&o->refs);
    if (n) return (ULONG)n;
    if (o->vt == g_ctx_vt) gone(o);   // the loader's dx_destroy: the parts let go while the device still lives
    if (o == g_ctx) g_ctx = NULL, g_dev = NULL;
    if (o == g_sc) g_sc = NULL;
    if (o == g_devo) g_devo = NULL;
    o->real->lpVtbl->Release(o->real);
    return 0;   // shortcut: ours is kept (24 bytes a device or swap chain); a late call reaches the released real object, as without gfx
}
// The loader asks the device for its context, the context for its device: it gets ours (each object's own the real one)
static void STDMETHODCALLTYPE dev_context(struct obj *o, ID3D11DeviceContext **c) {
    if (o == g_devo && g_ctx && c) InterlockedIncrement(&g_ctx->refs), *c = (ID3D11DeviceContext *)g_ctx;
    else ID3D11Device_GetImmediateContext((ID3D11Device *)o->real, c);
}
static void STDMETHODCALLTYPE ctx_device(struct obj *o, ID3D11Device **d) {
    if (o == g_ctx && g_devo && d) InterlockedIncrement(&g_devo->refs), *d = (ID3D11Device *)g_devo;
    else ID3D11DeviceContext_GetDevice((ID3D11DeviceContext *)o->real, d);
}
static struct obj *wrap(void **vt, void *real) {
    struct obj *o = HeapAlloc(GetProcessHeap(), 0, sizeof *o);
    if (o) *o = (struct obj){vt, real, 1, 0};
    return o;
}

// ---- the swap chain: frames, and its back buffer's changes
static LONG64 *g_stamps;   // with fps_on.txt: the last RING frames' times
static volatile LONG g_stamped;
enum { RING = 16384 };
typedef HRESULT(STDMETHODCALLTYPE *present_fn)(IDXGISwapChain *, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *resize_fn)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain *sc, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) {   // a test only asks whether the window can show a frame
        g_frames++;
        for (int i = 0; i < 8 && g_each[i]; i++) g_each[i]();
        if (g_stamps) {
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            g_stamps[g_stamped & (RING - 1)] = t.QuadPart;
            InterlockedIncrement(&g_stamped);
        }
    }
    return ((present_fn)FWD(GFX_SC(Present)))(sc, sync, flags);
}
static HRESULT STDMETHODCALLTYPE resize(IDXGISwapChain *sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) {
    HRESULT hr = ((resize_fn)FWD(GFX_SC(ResizeBuffers)))(sc, n, w, h, f, flags);
    InterlockedIncrement(&g_screen_no);
    return hr;
}

// ---- the factory's CreateSwapChainForHwnd: the swap chain made for the loader's device becomes ours
typedef HRESULT(STDMETHODCALLTYPE *make_fn)(IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *,
                                            IDXGISwapChain1 **);
static make_fn g_make;     // what the entry held before (DXGI's, or another module's hook: it runs behind ours)
static void **g_make_at;   // the entry
static gfx_make_fn g_make_wrap;   // a part's (gfx_wrap_make): only for the loader's device
static HRESULT STDMETHODCALLTYPE make_on(IDXGIFactory2 *f, IUnknown *dev, HWND wnd, const DXGI_SWAP_CHAIN_DESC1 *d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs,
                                         IDXGIOutput *out, IDXGISwapChain1 **sc) {
    return g_make(f, dev, wnd, d, fs, out, sc);
}
gfx_make_fn gfx_wrap_make(gfx_make_fn fn) {
    if (g_make_wrap || !fn) return NULL;
    g_make_wrap = fn;
    return make_on;
}
static HRESULT STDMETHODCALLTYPE make(IDXGIFactory2 *f, IUnknown *dev, HWND wnd, const DXGI_SWAP_CHAIN_DESC1 *d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs,
                                      IDXGIOutput *out, IDXGISwapChain1 **sc) {
    int ours = g_dev && (dev == (IUnknown *)g_dev || (g_devo && dev == (IUnknown *)g_devo));
    HRESULT hr = (ours && g_make_wrap ? g_make_wrap : g_make)(f, ours ? (IUnknown *)g_dev : dev, wnd, d, fs, out, sc);   // DXGI is given the real device, never ours
    struct obj *o;
    if (FAILED(hr) || !sc || !*sc || !ours || !(o = wrap(g_sc_vt, *sc))) return hr;   // another device's: as it is
    g_sc = o, g_wnd = wnd, InterlockedIncrement(&g_screen_no);
    *sc = (IDXGISwapChain1 *)o;
    return hr;
}
static int follow(ID3D11Device *dev) {   // 1: this device's swap chains come to make()
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *xa = NULL;
    IDXGIFactory2 *xf = NULL;
    int ok = 0;
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&xd)) && SUCCEEDED(IDXGIDevice_GetAdapter(xd, &xa)) &&
        SUCCEEDED(IDXGIAdapter_GetParent(xa, &IID_IDXGIFactory2, (void **)&xf))) {
        void **at = (void **)&xf->lpVtbl->CreateSwapChainForHwnd, *to = (void *)make;
        if (!g_make_at) {
            g_make = (make_fn)*at;
            poke(at, &to, sizeof to);
            if (*at == to) g_make_at = at;
        }
        ok = at == g_make_at;
    }
    if (xf) IDXGIFactory2_Release(xf);
    if (xa) IDXGIAdapter_Release(xa);
    if (xd) IDXGIDevice_Release(xd);
    return ok;
}

// ---- attila64.exe's D3D11CreateDevice: the loader's device, its context made ours
typedef HRESULT(WINAPI *create_fn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *,
                                   ID3D11DeviceContext **);
static create_fn g_create;
static HRESULT WINAPI create(IDXGIAdapter *a, D3D_DRIVER_TYPE t, HMODULE sw, UINT fl, const D3D_FEATURE_LEVEL *lv, UINT n, UINT sdk, ID3D11Device **dev,
                             D3D_FEATURE_LEVEL *got, ID3D11DeviceContext **ctx) {
    HRESULT hr = g_create(a, t, sw, fl, lv, n, sdk, dev, got, ctx);
    struct obj *o, *od;
    if (FAILED(hr) || !dev || !*dev || !ctx || !*ctx || !(o = wrap(g_ctx_vt, *ctx))) return hr;
    if (!(od = wrap(g_dev_vt, *dev))) return HeapFree(GetProcessHeap(), 0, o), hr;
    if (g_ctx) gone(g_ctx);   // the last device was never let go: its objects go before this one is used
    g_dev = *dev, g_ctx = o, g_devo = od, g_sc = NULL;
    *ctx = (ID3D11DeviceContext *)o, *dev = (ID3D11Device *)od;
    LONG no = InterlockedIncrement(&g_dev_no);
    say("d3d11: the game's device %ld (feature level %x) drawn through the fix's context%s", no, got ? (unsigned)*got : 0u,
        follow(*dev) ? " and swap chain" : "; its swap chain is not reached (no F8 panel, no frame point)");
    return hr;
}

// ---- fps_log.csv (as the 32-bit frame.c)
static int by_size(const void *a, const void *b) { return (*(const double *)a > *(const double *)b) - (*(const double *)a < *(const double *)b); }
static void line(HANDLE f, const char *fmt, ...) {
    char b[200];
    va_list a;
    va_start(a, fmt);
    int n = _vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    DWORD w;
    if (n > 0) WriteFile(f, b, (DWORD)n, &w, NULL);
}
static DWORD WINAPI fps_log(LPVOID unused) {
    (void)unused;
    wchar_t flag[MAX_PATH], csv[MAX_PATH];
    _snwprintf(flag, MAX_PATH, L"%ls\\fps_on.txt", g_dir);
    _snwprintf(csv, MAX_PATH, L"%ls\\fps_log.csv", g_dir);
    enum { BINS = 20000 };   // the whole recording's frame times in 0.05 ms steps up to 1 s, for the summary's 1 % low
    double *ms = VirtualAlloc(NULL, RING * sizeof *ms + BINS * sizeof(unsigned), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    unsigned *bin = (unsigned *)(ms + RING), frames = 0;
    HANDLE f = CreateFileW(csv, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (!ms || f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    SYSTEMTIME st;
    GetLocalTime(&st);
    line(f, "# recording %04d-%02d-%02d %02d:%02d:%02d (delete fps_on.txt to stop)\nsecond,fps,one_percent_low_fps,worst_frame_ms\n", st.wYear, st.wMonth,
         st.wDay, st.wHour, st.wMinute, st.wSecond);
    double total = 0, worst_all = 0;
    LONG last = g_stamped;
    for (int sec = 1; GetFileAttributesW(flag) != INVALID_FILE_ATTRIBUTES; sec++) {
        Sleep(1000);
        LONG now = g_stamped;
        if (now - last > RING - 1) last = now - (RING - 1);   // more frames than the ring holds: the newest
        int n = 0;
        double secs = 0;
        for (LONG i = last + 1; i < now; i++) {
            double d = (double)(g_stamps[i & (RING - 1)] - g_stamps[(i - 1) & (RING - 1)]) * 1000.0 / (double)freq.QuadPart;
            ms[n++] = d, secs += d;
            bin[d < 0 ? 0 : d * 20 < BINS - 1 ? (unsigned)(d * 20) : BINS - 1]++;
            if (d > worst_all) worst_all = d;
        }
        last = now - 1;   // the frame in progress ends after this look: counted next time
        if (n < 2) continue;   // a loading screen or a pause
        frames += (unsigned)n, total += secs;
        qsort(ms, (size_t)n, sizeof *ms, by_size);
        double p99 = ms[n * 99 / 100];
        unsigned fps = (unsigned)(n * 10000.0 / secs + 0.5), low = (unsigned)(p99 > 0 ? 10000.0 / p99 + 0.5 : 0), worst = (unsigned)(ms[n - 1] * 100 + 0.5);
        line(f, "%d,%u.%u,%u.%u,%u.%02u\n", sec, fps / 10, fps % 10, low / 10, low % 10, worst / 100, worst % 100);
    }
    if (frames > 1) {
        unsigned seen = 0, i = 0;
        while (i < BINS - 1 && (seen += bin[i]) * 100ull < frames * 99ull) i++;   // the bin that holds the 99th percentile
        unsigned secs = (unsigned)(total / 100 + 0.5), fps = (unsigned)(frames * 10000.0 / total + 0.5), low = 200000 / (i + 1), worst = (unsigned)(worst_all * 10 + 0.5);
        line(f, "# summary: %u frames in %u.%u s, average %u.%u fps, 1%% low %u.%u fps, worst frame %u.%u ms\n", frames, secs / 10, secs % 10, fps / 10,
             fps % 10, low / 10, low % 10, worst / 10, worst % 10);
    }
    CloseHandle(f);
    return 0;
}

int gfx_install(void) {
    for (unsigned k = 0; k < NFWD; k++) {
        if (k < NCTX) g_ctx_vt[k] = FWD(k);
        if (k < NSC) g_sc_vt[k] = FWD(k);
        if (k < NDEV) g_dev_vt[k] = FWD(k);
    }
    g_ctx_vt[0] = g_sc_vt[0] = g_dev_vt[0] = (void *)o_query;
    g_ctx_vt[1] = g_sc_vt[1] = g_dev_vt[1] = (void *)o_addref;
    g_ctx_vt[2] = g_sc_vt[2] = g_dev_vt[2] = (void *)o_release;
    g_sc_vt[GFX_SC(Present)] = (void *)present, g_sc_vt[GFX_SC(ResizeBuffers)] = (void *)resize;
    g_dev_vt[GFX_DEV(GetImmediateContext)] = (void *)dev_context, g_ctx_vt[GFX_CTX(GetDevice)] = (void *)ctx_device;
    if (!(g_create = (create_fn)import_hook(GetModuleHandleW(NULL), "D3D11CreateDevice", (void *)create))) return 0;
    if (in_dir(L"fps_on.txt") && (g_stamps = VirtualAlloc(NULL, RING * sizeof *g_stamps, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {
        CloseHandle(CreateThread(NULL, 64 << 10, fps_log, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL));
        say("frame times to fps_log.csv (fps_on.txt found): one line a second; delete fps_on.txt to stop");
    }
    return 1;
}
