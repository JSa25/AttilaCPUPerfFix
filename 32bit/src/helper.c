// The upscaling add-on's helper side ("Upscaling and Framegen for Attila"). The 64-bit helper64.exe in <game>\FrameBridge
// shows the game's frames in the game's window with NVIDIA DLSS or AMD FSR upscaling and frame generation. This file
// starts it, hands it every frame through textures and fences shared by name and a 256-byte block (src/fgb_proto.h, the
// helper's own header byte for byte), does the frame's GPU steps on the game's device (the HUD-less copy, depth and
// camera motion vectors, the upscaled picture back into the back buffer, sharpened, and the depth back to full size;
// AMD's reactive mask and hole fill), keeps the game at most one frame ahead of the helper, replaces the helper for a
// live switch, ends it, and afterwards shows the game's frames through a swap chain of its own (the fallback).
// Specification: notes/bridge_spec_b.md sections 1, 2; what is relied on and why each form: notes/helper.md.
// Threads: the game's device is single-threaded (notes/renderer.md 8), so every D3D11 call here runs inside a call of the
// game's render path (src/addon.c makes them). The watchdog thread reads the block, ends the helper's process and signals
// the helper's fences through a D3D12 device of its own on the game's adapter (a DXGI object): it never touches D3D11.
// D3D state: every pass reads what it changes from D3D and puts it back, so D3D's state, and the game's context object's
// copies of it (its setters skip D3D when their copy says the object is bound), are as the pass found them.
#include "addon.h"
#include "base.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include "fgb_proto.h"
#include "helper.bc.h"
#include <stdio.h>

#define REL(p) ((p) ? (IUnknown_Release((IUnknown *)(p)), (p) = NULL) : NULL)
#define LOAD(f) __atomic_load_n(&g_sh->f, __ATOMIC_ACQUIRE)
#define STORE(f, v) __atomic_store_n(&g_sh->f, (v), __ATOMIC_RELEASE)

// shared by name with the helper (its br[0..5]; the mask is optional for it), then the fences' names
enum { T_FINAL, T_HUD, T_DEPTH, T_MVEC, T_SR0, T_SR1, T_REACT, TEX };
static const wchar_t *const k_name[3 + TEX] = {L"fence", L"fsr", L"fdone", L"final", L"hudless", L"depth", L"mvec", L"srout0", L"srout1", L"react"};
// own: the game's depth copied (it may be the bound target), the vectors before / after the motion pass (hole fill), the
// HDR scene before / after the transparent effects (reactive mask); the last four only for an AMD backend, at first use
enum { O_DEPTH, O_MVCAM, O_MVOBJ, O_OPQ, O_CUR, OWN };
enum { C_MV, C_SHARP, C_FILL, C_REACT, CS };

static ID3D11Device5 *g_d5;            // the game's device and context, held while the bridge runs
static ID3D11DeviceContext4 *g_c4;
static ID3D11Device *g_dev;            // = g_d5, g_c4
static ID3D11DeviceContext *g_ctx;
static IDXGIAdapter *g_adapter;        // the game's GPU
static ID3D11Fence *g_fence[3];        // game: 2n+1 / 2n+2; the helper's SR queue: n+1; its present queue: n+1
static HANDLE g_handle[3 + TEX];       // their NT handles, open while the bridge runs (else the video memory stays, AL 220)
static ID3D11Texture2D *g_tex[TEX], *g_own[OWN];
static ID3D11UnorderedAccessView *g_uav[TEX];
static ID3D11ShaderResourceView *g_srv[TEX], *g_own_srv[OWN];
static ID3D11ComputeShader *g_cs[CS];
static ID3D11VertexShader *g_up_vs;
static ID3D11PixelShader *g_up_ps;
static ID3D11DepthStencilState *g_up_ds;
static ID3D11RasterizerState *g_up_rs;
static ID3D11Buffer *g_cb;
// the one constant buffer of every pass (tools/helper_gen.c); uploaded whole before each dispatch
static struct consts {
    float reproj[16];
    UINT fill_w, fill_h; float tol, unitk;
    UINT mask_w, mask_h; float scale, cap, floor_, pad[3];
    float k[4];
    float w, h, jx, jy;
} g_k = {.tol = 0.03f, .scale = 1, .cap = 0.9f};
_Static_assert(sizeof(struct consts) == 144, "the shaders' constants (tools/helper_gen.c)");

static HANDLE g_map, g_wake[2], g_helper, g_job, g_watch;   // wake: the helper's SR thread, wake2: its present thread
static FgbShared *g_sh;
static HWND g_hwnd, g_switch;          // the game's window; the child a restarted helper presents on
static UINT g_w, g_h;
static D3D11_TEXTURE2D_DESC g_ddesc, g_dfail;   // the game depth the copy is made for / that could not be copied
static uint32_t g_n;                   // the frame being built (0 at the start, on over restarts)
static int g_live, g_hud_done, g_waited, g_hud_post, g_have_prev, g_reset_next;
static unsigned g_mv_frame = ~0u, g_fill_frame = ~0u, g_react_begun = ~0u, g_react_frame = ~0u, g_slow;
static ID3D11Resource *g_react_hdr;
static float g_prev_vp[16], g_jx, g_jy;
static wchar_t g_cmd[3 * MAX_PATH + 48];
static volatile DWORD g_tid;           // the thread that presents (the watchdog logs where it is)
static UINT g_vendor;
static wchar_t g_gpu_name[128];
// settings: kept, given to the helper at the start and after a restart
static int g_sr;
static UINT g_ask_w, g_ask_h;
static unsigned g_tech = 1, g_preset, g_vsync_off, g_limit;
static float g_sharpness;
static int (*g_motion)(ID3D11Resource *, float, float);

static UINT rw(void) { return g_sr ? g_ask_w : g_w; }
static UINT rh(void) { return g_sr ? g_ask_h : g_h; }
static int alive(void) { return g_helper && WaitForSingleObject(g_helper, 0) == WAIT_TIMEOUT; }
int fgb_active(void) { return g_live && !g_sh->error && alive(); }
static void wake(void) { SetEvent(g_wake[0]), SetEvent(g_wake[1]); }
static const wchar_t *name(const wchar_t *what) {
    static wchar_t n[48];
    _snwprintf(n, 48, L"Local\\fgb_%lu_%ls", (unsigned long)GetCurrentProcessId(), what);
    return n;
}

// one fence per signaller, values only grow; made again for a restarted helper at 2f, f, f: a helper's lost D3D12 device
// leaves its shared fences at UINT64_MAX for good and every wait would pass (AL 166)
static int make_fences(uint32_t f) {
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        REL(g_fence[i]);
        if (g_handle[i]) CloseHandle(g_handle[i]), g_handle[i] = NULL;
        ok = ok && SUCCEEDED(ID3D11Device5_CreateFence(g_d5, i ? f : 2ull * f, D3D11_FENCE_FLAG_SHARED, &IID_ID3D11Fence, (void **)&g_fence[i])) &&
             SUCCEEDED(ID3D11Fence_CreateSharedHandle(g_fence[i], NULL, GENERIC_ALL, name(k_name[i]), &g_handle[i]));
    }
    return ok;
}

static int shared_tex(int i, DXGI_FORMAT f, UINT bind) {
    D3D11_TEXTURE2D_DESC d = {g_w, g_h, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE};
    IDXGIResource1 *r = NULL;
    int ok = SUCCEEDED(ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &g_tex[i])) &&
             SUCCEEDED(ID3D11Texture2D_QueryInterface(g_tex[i], &IID_IDXGIResource1, (void **)&r)) &&
             SUCCEEDED(IDXGIResource1_CreateSharedHandle(r, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name(k_name[3 + i]), &g_handle[3 + i]));
    REL(r);
    return ok;
}

// made at first use, again when size or format change
static int own_tex(int i, const D3D11_TEXTURE2D_DESC *d) {
    if (g_own[i]) {
        D3D11_TEXTURE2D_DESC o;
        ID3D11Texture2D_GetDesc(g_own[i], &o);
        if (o.Width == d->Width && o.Height == d->Height && o.Format == d->Format) return 1;
        REL(g_own_srv[i]), REL(g_own[i]);
    }
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, d, NULL, &g_own[i])) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_own[i], NULL, &g_own_srv[i]))) {
        REL(g_own[i]);
        return 0;
    }
    return 1;
}

// The game's GPU waits on the helper's fences (wait_previous, the SR pick-up) end only when the helper signals them; with
// the helper gone they would hang the game's GPU. A D3D11 fence has no CPU signal: a D3D12 device on the game's adapter
// (d3d12.dll loaded only now) signals both past any frame. Also from the watchdog thread: no D3D11 in here.
static void release_gpu_waits(void) {
    HMODULE m = LoadLibraryExW(L"d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_D3D12_CREATE_DEVICE create = m ? (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(m, "D3D12CreateDevice") : NULL;
    ID3D12Device *d = NULL;
    int n = 0;
    if (create && g_adapter && SUCCEEDED(create((IUnknown *)g_adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&d)))
        for (int i = 1; i < 3; i++) {
            ID3D12Fence *f = NULL;
            if (g_handle[i] && SUCCEEDED(ID3D12Device_OpenSharedHandle(d, g_handle[i], &IID_ID3D12Fence, (void **)&f)))
                n += SUCCEEDED(ID3D12Fence_Signal(f, 1ull << 62));
            REL(f);
        }
    REL(d);
    say("frame bridge: %d of 2 helper fences released for the game's GPU", n);
}

// Where the presenting thread is (AL 108): its stack copied while it is stopped (it may hold the loader or the heap lock),
// module names looked up after it runs on.
static void log_stack(const char *what) {
    uint32_t stk[2048], eip = 0, n = 0;
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_tid);
    if (t && SuspendThread(t) != (DWORD)-1) {
        CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
        MEMORY_BASIC_INFORMATION mb;
        if (GetThreadContext(t, &c) && VirtualQuery((void *)(uintptr_t)c.Esp, &mb, sizeof mb) && mb.State == MEM_COMMIT) {
            n = ((uint32_t)(uintptr_t)mb.BaseAddress + (uint32_t)mb.RegionSize - c.Esp) / 4;
            if (n > 2048) n = 2048;
            memcpy(stk, (void *)(uintptr_t)c.Esp, n * 4);
            eip = c.Eip;
        }
        ResumeThread(t);
    }
    if (t) CloseHandle(t);
    char out[1024] = "", path[MAX_PATH];
    int len = 0, found = 0;
    for (unsigned i = 0; i <= n && found < 24 && len < 900; i++) {   // where it is, then module pointers on its stack
        uint32_t v = i ? stk[i - 1] : eip;
        HMODULE m;
        if (v < 0x10000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)v, &m) ||
            !GetModuleFileNameA(m, path, MAX_PATH))
            continue;
        const char *b = strrchr(path, '\\');
        len += _snprintf(out + len, sizeof out - len, " %s+0x%X", b ? b + 1 : path, v - (uint32_t)(uintptr_t)m);
        found++;
    }
    say("frame bridge watchdog: %s; main thread at%s", what, n ? out : " ? (no context)");
}

// One per helper (AL 108): a frame handed over and nothing finished for 3 s -> the helper is ended and its fences released,
// the game's GPU goes on and its next Present finds the helper gone. Counted in 250 ms samples (a sleep of the PC is one).
// It ends with its helper; whoever ends the helper waits for it before freeing anything it reads.
static DWORD WINAPI watchdog(void *helper) {
    uint32_t done0 = 0, n0 = 0;
    int stuck = 0, still = 0;
    while (WaitForSingleObject(helper, 250) == WAIT_TIMEOUT) {
        uint32_t f = LOAD(frames), d = LOAD(done), n = __atomic_load_n(&g_n, __ATOMIC_RELAXED);
        if (f == FGB_QUIT) break;
        stuck = f > d && d == done0 ? stuck + 1 : 0;
        still = n == n0 ? still + 1 : 0;
        done0 = d, n0 = n;
        if (still == 20) log_stack("the game has not presented for 5 s");
        if (stuck == 12) {
            char what[200];
            _snprintf(what, sizeof what, "the helper has finished nothing for 3 s (frames handed over %u, finished %u, DLSS SR %u/%u) - helper stopped, DLSS off",
                      f, d, g_sh->sr_frames, g_sh->sr_done);
            TerminateProcess(helper, 1);
            WaitForSingleObject(helper, 1000);
            log_stack(what);
            release_gpu_waits();
            break;
        }
    }
    return 0;
}

// Asked to quit (both of its threads), given wait_ms, then ended; its watchdog is waited for.
static void end_helper(DWORD wait_ms) {
    if (g_sh) STORE(frames, FGB_QUIT), wake();
    if (g_helper && WaitForSingleObject(g_helper, wait_ms) == WAIT_TIMEOUT) TerminateProcess(g_helper, 1), WaitForSingleObject(g_helper, 1000);
    if (g_watch) WaitForSingleObject(g_watch, INFINITE), CloseHandle(g_watch), g_watch = NULL;
    if (g_helper) CloseHandle(g_helper), g_helper = NULL;
    if (g_job) CloseHandle(g_job), g_job = NULL;
}

// helper64.exe bridge <pid> "<streamline dir>" "<log dir>" [append]; in a job that ends it with the game; up to 30 s by the
// clock to be ready (an RTX 2060 laptop needed 11-13 s; Sleep(1) lasts 15.6 ms, so sleeps are not counted)
static int launch(void) {
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if ((g_job = CreateJobObjectW(NULL, NULL))) SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li, sizeof li);
    if (!CreateProcessW(NULL, g_cmd, NULL, NULL, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        say("frame bridge: helper not started (%lu) - off", GetLastError());
        return 0;
    }
    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_helper = pi.hProcess;
    ULONGLONG t0 = GetTickCount64();
    while (!LOAD(helper_ok) && !g_sh->error && GetTickCount64() - t0 < 30000 && alive()) Sleep(1);
    unsigned ms = (unsigned)(GetTickCount64() - t0);
    if (!g_sh->helper_ok) {   // never left on the game's window
        DWORD code = STILL_ACTIVE;
        GetExitCodeProcess(g_helper, &code);
        end_helper(0);
        if (code != STILL_ACTIVE)
            say("frame bridge: helper did not start Streamline - it stopped after %u ms (exit code %lu) - off (see its log)", ms, code);
        else if (g_sh->error)
            say("frame bridge: helper did not start Streamline - it reported an error after %u ms - off (see its log)", ms);
        else
            say("frame bridge: helper did not start Streamline - not ready after %u s, stopped - off (see its log)", ms / 1000);
        return 0;
    }
    say("frame bridge: helper ready after %u ms", ms);
    g_watch = CreateThread(NULL, 0, watchdog, g_helper, 0, NULL);
    return 1;
}

// Everything of the bridge let go (the fallback is apart): after a failed start, at the stop and when the device goes.
static void drop(void) {
    end_helper(0);
    g_live = 0;
    for (int i = 0; i < OWN; i++) REL(g_own_srv[i]), REL(g_own[i]);
    for (int i = 0; i < TEX; i++) REL(g_uav[i]), REL(g_srv[i]), REL(g_tex[i]);
    for (int i = 0; i < 3; i++) REL(g_fence[i]);
    for (int i = 0; i < 3 + TEX; i++)
        if (g_handle[i]) CloseHandle(g_handle[i]), g_handle[i] = NULL;
    for (int i = 0; i < CS; i++) REL(g_cs[i]);
    REL(g_up_vs), REL(g_up_ps), REL(g_up_ds), REL(g_up_rs), REL(g_cb), REL(g_react_hdr);
    REL(g_c4), REL(g_d5), REL(g_adapter);
    g_ctx = NULL, g_dev = NULL;
    if (g_sh) UnmapViewOfFile(g_sh), g_sh = NULL;
    HANDLE *h[3] = {&g_map, &g_wake[0], &g_wake[1]};
    for (int i = 0; i < 3; i++)
        if (*h[i]) CloseHandle(*h[i]), *h[i] = NULL;
    if (g_switch) DestroyWindow(g_switch), g_switch = NULL;
    memset(&g_ddesc, 0, sizeof g_ddesc), memset(&g_dfail, 0, sizeof g_dfail);
    g_n = 0, g_hud_done = g_waited = g_hud_post = g_have_prev = g_reset_next = 0, g_slow = 0;
    g_mv_frame = g_fill_frame = g_react_begun = g_react_frame = ~0u;
    g_jx = g_jy = 0;
}

static int amd_files(const wchar_t *exe) {   // AMD's loader beside the helper: without it the add-on is NVIDIA only
    wchar_t p[MAX_PATH];
    const wchar_t *s = wcsrchr(exe, L'\\');
    return _snwprintf(p, MAX_PATH, L"%.*lsamd_fidelityfx_loader_dx12.dll", s ? (int)(s - exe) + 1 : 0, exe) > 0 &&
           GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

static const char *const k_be[3] = {"none", "NVIDIA DLSS", "AMD FSR"};

int fgb_start(ID3D11Device *dev, ID3D11DeviceContext *ctx, HWND hwnd, UINT w, UINT h, DXGI_FORMAT fmt, const wchar_t *exe,
              const wchar_t *sl_dir, const wchar_t *log_dir, unsigned fg) {
    if (g_sh) return fgb_active();
    g_hwnd = hwnd, g_w = w, g_h = h, g_tid = GetCurrentThreadId();
    // the GPU first: on one that is not NVIDIA's (or a laptop's integrated GPU) nothing is made without AMD's files
    IDXGIDevice *xd = NULL;
    DXGI_ADAPTER_DESC ad;
    HRESULT hr = ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&xd);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(xd, &g_adapter);
    REL(xd);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetDesc(g_adapter, &ad);
    if (FAILED(hr)) return say("frame bridge: the game's GPU could not be identified - off"), drop(), 0;
    g_vendor = ad.VendorId;
    lstrcpynW(g_gpu_name, ad.Description, 128);
    if (ad.VendorId != 0x10DE) {
        if (!g_tech || !amd_files(exe))
            return say("frame bridge: the game runs on a GPU that is not NVIDIA (vendor 0x%04X) - off, the game renders as usual", ad.VendorId), drop(), 0;
        say("frame bridge: the game runs on a GPU that is not NVIDIA (vendor 0x%04X) - AMD FSR for upscaling and frame generation", ad.VendorId);
        g_tech = 2;
    }
    if (FAILED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device5, (void **)&g_d5)) ||
        FAILED(ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11DeviceContext4, (void **)&g_c4)))
        return say("frame bridge: no D3D11.4 device - off"), drop(), 0;
    g_dev = (ID3D11Device *)g_d5, g_ctx = (ID3D11DeviceContext *)g_c4;

    // each name must be new: an object made first by another process under it would be read and written by us
    int taken = 0;
    SetLastError(0), g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(FgbShared), name(L"map"));
    taken |= GetLastError() == ERROR_ALREADY_EXISTS;
    SetLastError(0), g_wake[0] = CreateEventW(NULL, FALSE, FALSE, name(L"wake"));
    taken |= GetLastError() == ERROR_ALREADY_EXISTS;
    SetLastError(0), g_wake[1] = CreateEventW(NULL, FALSE, FALSE, name(L"wake2"));
    taken |= GetLastError() == ERROR_ALREADY_EXISTS;
    if (taken) return say("frame bridge: a shared object with the bridge's name already exists - off"), drop(), 0;
    if (!g_map || !g_wake[0] || !g_wake[1] || !(g_sh = MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FgbShared))))
        return say("frame bridge: the shared block was not made (%lu) - off", GetLastError()), drop(), 0;

    UINT ro = D3D11_BIND_SHADER_RESOURCE, rwb = ro | D3D11_BIND_UNORDERED_ACCESS;
    // hudless takes unordered access too: the sharpening writes into it once the helper's SR has read it (fgb_hudless)
    if (!make_fences(0) || !shared_tex(T_FINAL, fmt, ro) || !shared_tex(T_HUD, fmt, rwb) || !shared_tex(T_DEPTH, DXGI_FORMAT_R32_FLOAT, rwb) ||
        !shared_tex(T_MVEC, DXGI_FORMAT_R16G16_FLOAT, rwb | D3D11_BIND_RENDER_TARGET) || !shared_tex(T_SR0, fmt, rwb) || !shared_tex(T_SR1, fmt, rwb) ||
        !shared_tex(T_REACT, DXGI_FORMAT_R8_UNORM, rwb | D3D11_BIND_RENDER_TARGET))
        return say("frame bridge: shared fence / textures not created - off"), drop(), 0;
    static const unsigned char *const bc[CS] = {hb_mv, hb_sharp, hb_fill, hb_react};
    static const SIZE_T bn[CS] = {sizeof hb_mv, sizeof hb_sharp, sizeof hb_fill, sizeof hb_react};
    D3D11_DEPTH_STENCIL_DESC dd = {TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_ALWAYS, FALSE, 0, 0, {0}, {0}};
    D3D11_RASTERIZER_DESC rd = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
    D3D11_BUFFER_DESC cd = {sizeof g_k, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    int ok = 1;
    for (int i = 0; i < CS; i++) ok = ok && SUCCEEDED(ID3D11Device_CreateComputeShader(g_dev, bc[i], bn[i], NULL, &g_cs[i]));
    for (int i = T_HUD; i <= T_REACT; i++)
        ok = ok && (i == T_SR0 || i == T_SR1 ? SUCCEEDED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_tex[i], NULL, &g_srv[i]))
                                              : SUCCEEDED(ID3D11Device_CreateUnorderedAccessView(g_dev, (ID3D11Resource *)g_tex[i], NULL, &g_uav[i])));
    if (!ok || FAILED(ID3D11Device_CreateVertexShader(g_dev, hb_up_vs, sizeof hb_up_vs, NULL, &g_up_vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(g_dev, hb_up_ps, sizeof hb_up_ps, NULL, &g_up_ps)) ||
        FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &dd, &g_up_ds)) || FAILED(ID3D11Device_CreateRasterizerState(g_dev, &rd, &g_up_rs)) ||
        FAILED(ID3D11Device_CreateBuffer(g_dev, &cd, NULL, &g_cb)))
        return say("frame bridge: compute shader not built - off"), drop(), 0;
    static const float zero[4];
    ID3D11DeviceContext_ClearUnorderedAccessViewFloat(g_ctx, g_uav[T_REACT], zero);

    memset(g_sh, 0, sizeof *g_sh);
    g_sh->width = w, g_sh->height = h, g_sh->format = fmt, g_sh->hwnd = (uint32_t)(uintptr_t)hwnd;
    g_sh->luid_lo = ad.AdapterLuid.LowPart, g_sh->luid_hi = ad.AdapterLuid.HighPart;
    g_sh->fg_frames = fg;
    g_sh->render_w = rw(), g_sh->render_h = rh(), g_sh->sr_on = g_sr, g_sh->sr_preset = g_preset, g_sh->vsync_off = g_vsync_off;
    g_sh->frame_limit_us = g_limit, g_sh->tech = g_tech;
    STORE(proto, FGB_PROTO);   // last: the helper reads the block once it sees the protocol

    _snwprintf(g_cmd, sizeof g_cmd / sizeof *g_cmd, L"\"%ls\" bridge %lu \"%ls\" \"%ls\"", exe, (unsigned long)GetCurrentProcessId(), sl_dir, log_dir);
    if (!launch()) return drop(), 0;
    g_live = 1;
    if (fg > g_sh->fg_max) {
        say("frame bridge: frame generation %ux asked, this GPU allows %ux at most - using that", fg + 1, g_sh->fg_max + 1);
        g_sh->fg_frames = g_sh->fg_max;
    }
    say("frame bridge on: %ux%u format %u, frame generation %ux (this GPU allows %s)", w, h, fmt, g_sh->fg_frames + 1,
        !g_sh->fg_max ? "none" : g_sh->fg_max == 1 ? "2x" : g_sh->fg_max == 2 ? "up to 3x" : "up to 4x");
    say("frame bridge: upscaling %s, frame generation %s%s", k_be[fgb_sr_backend() % 3], k_be[fgb_fg_backend() % 3],
        g_tech && !(g_sh->helper_caps & FGB_CAP_FSR) ? " (the add-on's helper is older and has no AMD FSR)" : "");
    return 1;
}

void fgb_stop(void) {
    if (!g_sh) return;
    end_helper(5000);   // a frozen one is not left on the window
    release_gpu_waits();
    drop();
}
// the game's device goes: nothing of this file may keep it (the bridge cannot outlive it)
void fgb_release_gpu(void) { fgb_stop(), fgb_fallback_close(); }

// ---- settings and answers
void fgb_set_tech(unsigned tech) { g_tech = tech; }   // given to the next start or restart (the helper reads it once)
void fgb_set_sr(int on, UINT render_w, UINT render_h) {
    g_sr = on && render_w && render_h, g_ask_w = render_w, g_ask_h = render_h;
    if (g_sh) g_sh->render_w = rw(), g_sh->render_h = rh(), g_sh->sr_on = g_sr;
}
void fgb_set_fg(unsigned n) { if (g_sh) g_sh->fg_frames = n > g_sh->fg_max ? g_sh->fg_max : n; }
void fgb_set_preset(unsigned preset) { g_preset = preset; if (g_sh) g_sh->sr_preset = preset; }
void fgb_set_sharpness(float con) { g_sharpness = con; }
void fgb_set_vsync(int on) { g_vsync_off = !on; if (g_sh) g_sh->vsync_off = g_vsync_off; }
void fgb_set_frame_limit(unsigned us) { g_limit = us; if (g_sh) g_sh->frame_limit_us = us; }
void fgb_set_motion(int (*pass)(ID3D11Resource *, float, float)) { g_motion = pass; }
unsigned fgb_fg_max(void) { return g_sh ? g_sh->fg_max : 0; }
unsigned fgb_sr_backend(void) { return g_sh && g_sh->helper_ok ? (g_sh->sr_backend ? g_sh->sr_backend : 1) : 0; }   // an older helper leaves 0: NVIDIA
unsigned fgb_fg_backend(void) { return g_sh && g_sh->helper_ok && g_sh->fg_max ? (g_sh->fg_backend ? g_sh->fg_backend : 1) : 0; }
unsigned fgb_frames(void) { return g_n; }
unsigned fgb_shown(void) { return g_sh ? g_sh->shown : 0; }
UINT fgb_render_w(void) { return rw(); }
UINT fgb_render_h(void) { return rh(); }
int fgb_helper_has_presets(void) { return g_sh && (g_sh->helper_caps & FGB_CAP_PRESET); }
int fgb_helper_has_vsync(void) { return g_sh && (g_sh->helper_caps & FGB_CAP_VSYNC); }
int fgb_driver_vsync(void) { return g_sh && g_sh->helper_ok ? (int)g_sh->driver_vsync : 0; }
int fgb_depth_failed(void) { return g_dfail.Width != 0; }
ID3D11Texture2D *fgb_mv_texture(void) { return g_tex[T_MVEC]; }
const wchar_t *fgb_gpu_name(void) { return g_gpu_name; }
// The panel's choices: DLSS upscaling on an RTX, frame generation on an RTX 40 / 50 by the name; while NVIDIA's frame
// generation runs, the helper's own answer. shortcut: workstation cards without a 4-digit number (RTX A6000) get no frame
// generation by the name; ask the helper if a player with one reports it.
void fgb_gpu_caps(int *dlss_sr, int *dlss_fg) {
    const wchar_t *r = g_vendor == 0x10DE ? wcsstr(g_gpu_name, L"RTX") : NULL, *d = r ? r + 3 : NULL;
    while (d && *d == L' ') d++;
    *dlss_sr = r != NULL;
    *dlss_fg = d && d[0] >= L'4' && d[0] <= L'9' && d[1] >= L'0' && d[1] <= L'9' && d[2] >= L'0' && d[2] <= L'9' && d[3] >= L'0' && d[3] <= L'9';
    if (g_sh && g_sh->helper_ok && g_sh->fg_max && g_sh->fg_backend <= 1) *dlss_fg = 1;
}
// After a failed start only (it loads D3D12 into the game): 0 when the game's GPU has no Direct3D 12 feature level 12_0,
// which the helper's device needs (a player's helper log ended at D3D12CreateDevice 0x887a0004). No device is made.
int fgb_d3d12_ok(ID3D11Device *dev) {
    HMODULE m = LoadLibraryExW(L"d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_D3D12_CREATE_DEVICE create = m ? (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(m, "D3D12CreateDevice") : NULL;
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *ad = NULL;
    if (!create) return 0;
    HRESULT hr = SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&xd)) && SUCCEEDED(IDXGIDevice_GetAdapter(xd, &ad))
                     ? create((IUnknown *)ad, D3D_FEATURE_LEVEL_12_0, &IID_ID3D12Device, NULL) : S_OK;
    REL(ad), REL(xd);
    return SUCCEEDED(hr);
}

// ---- a frame
static float halton(unsigned i, unsigned b) {
    float f = 1, r = 0;
    for (; i; i /= b) { f /= b; r += f * (i % b); }
    return r;
}
// Halton(2, 3) - 0.5 in render pixels (x right, y down), 8 x (output / render)^2 phases (NVIDIA's guide); 0 with SR off
void fgb_jitter(float *jx, float *jy) {
    if (!g_sr || !fgb_active()) { *jx = *jy = 0; return; }
    unsigned phases = (unsigned)(8.0f * ((float)g_w / g_ask_w) * ((float)g_h / g_ask_h) + 0.5f);
    unsigned i = g_n % (phases ? phases : 8) + 1;
    *jx = g_jx = halton(i, 2) - 0.5f;
    *jy = g_jy = halton(i, 3) - 0.5f;
}

// The shared inputs are written again only once the helper has read the previous frame's; the GPU wait is queued only
// when it has not yet (a wait every frame: 75 instead of 120-135 fps, AL 109).
static void wait_previous(void) {
    if (g_waited) return;
    g_waited = 1;
    if (g_n && ID3D11Fence_GetCompletedValue(g_fence[2]) < g_n) ID3D11DeviceContext4_Wait(g_c4, g_fence[2], g_n);
}

// A compute pass in slots CS 0..1 (views), 0..2 (unordered access) and constants 0, the game's put back afterwards.
static void dispatch(int cs, ID3D11ShaderResourceView *a, ID3D11ShaderResourceView *b, ID3D11UnorderedAccessView *u0, ID3D11UnorderedAccessView *u1,
                     ID3D11UnorderedAccessView *u2, UINT w, UINT h) {
    static const UINT keep[3] = {~0u, ~0u, ~0u};   // the game's append / consume counters stay
    static ID3D11ShaderResourceView *const none[2];
    ID3D11DeviceContext *c = g_ctx;
    ID3D11ComputeShader *ocs;
    ID3D11ShaderResourceView *osrv[2], *srv[2] = {a, b};
    ID3D11UnorderedAccessView *ouav[3], *uav[3] = {u0, u1, u2};
    ID3D11Buffer *ocb;
    ID3D11DeviceContext_CSGetShader(c, &ocs, NULL, NULL);   // the game binds no class instances (notes/helper.md 1)
    ID3D11DeviceContext_CSGetShaderResources(c, 0, 2, osrv);
    ID3D11DeviceContext_CSGetUnorderedAccessViews(c, 0, 3, ouav);
    ID3D11DeviceContext_CSGetConstantBuffers(c, 0, 1, &ocb);
    ID3D11DeviceContext_UpdateSubresource(c, (ID3D11Resource *)g_cb, 0, NULL, &g_k, 0, 0);
    ID3D11DeviceContext_CSSetShader(c, g_cs[cs], NULL, 0);
    ID3D11DeviceContext_CSSetShaderResources(c, 0, 2, srv);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(c, 0, 3, uav, NULL);
    ID3D11DeviceContext_CSSetConstantBuffers(c, 0, 1, &g_cb);
    ID3D11DeviceContext_Dispatch(c, (w + 7) / 8, (h + 7) / 8, 1);
    ID3D11DeviceContext_CSSetShaderResources(c, 0, 2, none);
    ID3D11DeviceContext_CSSetShader(c, ocs, NULL, 0);
    ID3D11DeviceContext_CSSetShaderResources(c, 0, 2, osrv);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(c, 0, 3, ouav, keep);
    ID3D11DeviceContext_CSSetConstantBuffers(c, 0, 1, &ocb);
    REL(ocs), REL(osrv[0]), REL(osrv[1]), REL(ouav[0]), REL(ouav[1]), REL(ouav[2]), REL(ocb);
}

static int inverse4(const double *m, double *out) {   // Gauss-Jordan, row-major
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 8; c++) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r);
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++)
            if ((a[r][c] < 0 ? -a[r][c] : a[r][c]) > (a[p][c] < 0 ? -a[p][c] : a[p][c])) p = r;
        if ((a[p][c] < 0 ? -a[p][c] : a[p][c]) < 1e-12) return 0;
        for (int k = 0; k < 8; k++) { double t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
        double d = a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            double f = a[r][c];
            for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[r * 4 + c] = a[r][c + 4];
    return 1;
}

// AMD backends only; the motion pass calls begin after its wind draws (camera-only vectors kept), this file calls end
// after the pass drew (fgb_make_vectors)
static int fill_wanted(void) { return fgb_sr_backend() == 2 || fgb_fg_backend() == 2; }
void fgb_fill_begin(void) {
    D3D11_TEXTURE2D_DESC d = {g_w, g_h, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    if (!fgb_active() || !fill_wanted() || !own_tex(O_MVCAM, &d) || !own_tex(O_MVOBJ, &d)) return;
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_own[O_MVCAM], (ID3D11Resource *)g_tex[T_MVEC]);
    g_fill_frame = g_n;
}
void fgb_fill_end(UINT w, UINT h) {
    if (g_fill_frame != g_n || !fgb_active()) return;
    g_fill_frame = ~0u;
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_own[O_MVOBJ], (ID3D11Resource *)g_tex[T_MVEC]);
    g_k.fill_w = w, g_k.fill_h = h, g_k.unitk = fgb_sr_backend() == 2 ? 0.5f : 0;   // moving units in FSR's reactive mask
    dispatch(C_FILL, g_own_srv[O_MVCAM], g_own_srv[O_MVOBJ], g_uav[T_MVEC], g_uav[T_DEPTH], g_uav[T_REACT], w, h);
    if (g_k.unitk > 0) g_react_frame = g_n;   // the mask holds this frame's units: the HUD-less step keeps it
}

// AMD FSR's reactive mask (AL 163): the HDR scene's render rectangle at the entry of the transparent-effects stage and of
// the stage after it; where the effects changed it, relative to its brightness, up to 0.9
static int react_copy(int i, ID3D11Resource *src) {
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)src, &d);
    if (d.SampleDesc.Count != 1 || d.ArraySize != 1) return 0;
    d.MipLevels = 1, d.Usage = D3D11_USAGE_DEFAULT, d.BindFlags = D3D11_BIND_SHADER_RESOURCE, d.CPUAccessFlags = 0, d.MiscFlags = 0;
    if (!own_tex(i, &d)) return 0;
    D3D11_BOX box = {0, 0, 0, rw() < d.Width ? rw() : d.Width, rh() < d.Height ? rh() : d.Height, 1};
    ID3D11DeviceContext_CopySubresourceRegion(g_ctx, (ID3D11Resource *)g_own[i], 0, 0, 0, 0, src, 0, &box);
    return 1;
}
void fgb_react_begin(ID3D11Resource *hdr) {
    if (!hdr || !fgb_active() || fgb_sr_backend() != 2 || !react_copy(O_OPQ, hdr)) return;
    REL(g_react_hdr);
    g_react_hdr = hdr;
    ID3D11Resource_AddRef(hdr);
    g_react_begun = g_n;
}
void fgb_react_end(void) {
    ID3D11Resource *hdr = g_react_hdr;
    g_react_hdr = NULL;
    if (hdr && g_react_begun == g_n && fgb_active() && react_copy(O_CUR, hdr)) {
        wait_previous();   // the helper may still read the previous frame's mask
        g_k.mask_w = rw(), g_k.mask_h = rh();
        dispatch(C_REACT, g_own_srv[O_OPQ], g_own_srv[O_CUR], g_uav[T_REACT], NULL, NULL, rw(), rh());
        g_react_frame = g_n;
    }
    REL(hdr);
}

// This frame's depth (R32F) and camera motion vectors, then the motion pass: once a frame, at the first call (another
// mod's early request through the export, or the HUD-less point). 1: made.
int fgb_make_vectors(ID3D11Resource *depth, const float vp[16]) {
    if (!fgb_active()) return 0;
    if (g_mv_frame == g_n) return 1;
    D3D11_TEXTURE2D_DESC dd;
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)depth, &dd);
    if (!memcmp(&dd, &g_dfail, sizeof dd)) return 0;   // tried and logged once
    wait_previous();
    if (memcmp(&dd, &g_ddesc, sizeof dd)) {   // the copy, read as R24 (MSAA or another format: AL 135)
        D3D11_TEXTURE2D_DESC own = dd;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = {0, 1}};
        own.Usage = D3D11_USAGE_DEFAULT, own.CPUAccessFlags = 0, own.MiscFlags = 0;
        REL(g_own_srv[O_DEPTH]), REL(g_own[O_DEPTH]);
        memset(&g_ddesc, 0, sizeof g_ddesc);
        if (dd.Format != DXGI_FORMAT_R24G8_TYPELESS || FAILED(ID3D11Device_CreateTexture2D(g_dev, &own, NULL, &g_own[O_DEPTH])) ||
            FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_own[O_DEPTH], &sd, &g_own_srv[O_DEPTH]))) {
            REL(g_own[O_DEPTH]);
            g_dfail = dd;
            say("frame bridge: depth format %u with %u samples not supported - no motion vectors", dd.Format, dd.SampleDesc.Count);
            return 0;
        }
        g_ddesc = dd;
    }
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_own[O_DEPTH], depth);
    // previous pixel = (prev_vp x inverse(vp)) x ndc, the product in double (in float a still picture moved 0.1-0.35 px)
    double vd[16], inv[16];
    for (int i = 0; i < 16; i++) vd[i] = vp[i];
    if (!inverse4(vd, inv)) return 0;
    const float *pv = g_have_prev ? g_prev_vp : vp;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double t = 0;
            for (int k = 0; k < 4; k++) t += pv[i * 4 + k] * inv[k * 4 + j];
            g_k.reproj[i * 4 + j] = (float)t;
        }
    float jx = g_sr ? g_jx : 0, jy = g_sr ? g_jy : 0;
    g_k.w = (float)rw(), g_k.h = (float)rh(), g_k.jx = jx, g_k.jy = jy;
    dispatch(C_MV, g_own_srv[O_DEPTH], NULL, g_uav[T_DEPTH], g_uav[T_MVEC], NULL, rw(), rh());
    if (g_motion && g_motion(depth, jx, jy)) fgb_fill_end(rw(), rh());
    memcpy((void *)g_sh->vp, vp, 64);
    memcpy((void *)g_sh->prev_vp, pv, 64);
    memcpy(g_prev_vp, vp, 64);
    g_have_prev = 1;
    g_mv_frame = g_n;
    return 1;
}

// Below native size the depth buffer holds the scene in its top-left corner, and what the game draws after this point is
// full size and depth tested (half the unit icons were hidden, AL 103): a full-screen triangle writes each pixel's depth
// from the copy (nearest render pixel) into the bound depth target. Colour, stencil, the bound targets and unordered-access
// views (the KEEP form: a plain OMSetRenderTargets drops those) and every other state as found.
static void depth_upscale(void) {
    ID3D11DeviceContext *c = g_ctx;
    ID3D11RenderTargetView *rtv[8];
    ID3D11DepthStencilView *dsv;
    ID3D11DeviceContext_OMGetRenderTargets(c, 8, rtv, &dsv);
    if (dsv) {
        D3D11_VIEWPORT vp[16], full = {0, 0, (float)g_w, (float)g_h, 0, 1};
        UINT nvp = 16, ref, nrt = 0;
        ID3D11RasterizerState *rs;
        ID3D11DepthStencilState *ds;
        ID3D11VertexShader *vs;
        ID3D11PixelShader *ps;
        ID3D11GeometryShader *gs;
        ID3D11HullShader *hs;
        ID3D11DomainShader *dm;
        ID3D11InputLayout *il;
        D3D11_PRIMITIVE_TOPOLOGY topo;
        ID3D11ShaderResourceView *srv;
        ID3D11Buffer *cb;
        ID3D11DeviceContext_RSGetViewports(c, &nvp, vp);
        ID3D11DeviceContext_RSGetState(c, &rs);
        ID3D11DeviceContext_OMGetDepthStencilState(c, &ds, &ref);
        ID3D11DeviceContext_VSGetShader(c, &vs, NULL, NULL);
        ID3D11DeviceContext_PSGetShader(c, &ps, NULL, NULL);
        ID3D11DeviceContext_GSGetShader(c, &gs, NULL, NULL);
        ID3D11DeviceContext_HSGetShader(c, &hs, NULL, NULL);
        ID3D11DeviceContext_DSGetShader(c, &dm, NULL, NULL);
        ID3D11DeviceContext_IAGetInputLayout(c, &il);
        ID3D11DeviceContext_IAGetPrimitiveTopology(c, &topo);
        ID3D11DeviceContext_PSGetShaderResources(c, 0, 1, &srv);
        ID3D11DeviceContext_PSGetConstantBuffers(c, 0, 1, &cb);
        ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews(c, 0, NULL, dsv, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, NULL, NULL);
        ID3D11DeviceContext_RSSetViewports(c, 1, &full);
        ID3D11DeviceContext_RSSetState(c, g_up_rs);
        ID3D11DeviceContext_OMSetDepthStencilState(c, g_up_ds, 0);
        ID3D11DeviceContext_VSSetShader(c, g_up_vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(c, g_up_ps, NULL, 0);
        ID3D11DeviceContext_GSSetShader(c, NULL, NULL, 0);
        ID3D11DeviceContext_HSSetShader(c, NULL, NULL, 0);
        ID3D11DeviceContext_DSSetShader(c, NULL, NULL, 0);
        ID3D11DeviceContext_IASetInputLayout(c, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_PSSetShaderResources(c, 0, 1, &g_own_srv[O_DEPTH]);
        ID3D11DeviceContext_PSSetConstantBuffers(c, 0, 1, &g_cb);
        ID3D11DeviceContext_Draw(c, 3, 0);
        for (UINT i = 0; i < 8; i++)
            if (rtv[i]) nrt = i + 1;
        ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews(c, nrt, rtv, dsv, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, NULL, NULL);
        ID3D11DeviceContext_RSSetViewports(c, nvp, vp);
        ID3D11DeviceContext_RSSetState(c, rs);
        ID3D11DeviceContext_OMSetDepthStencilState(c, ds, ref);
        ID3D11DeviceContext_VSSetShader(c, vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(c, ps, NULL, 0);
        ID3D11DeviceContext_GSSetShader(c, gs, NULL, 0);
        ID3D11DeviceContext_HSSetShader(c, hs, NULL, 0);
        ID3D11DeviceContext_DSSetShader(c, dm, NULL, 0);
        ID3D11DeviceContext_IASetInputLayout(c, il);
        ID3D11DeviceContext_IASetPrimitiveTopology(c, topo);
        ID3D11DeviceContext_PSSetShaderResources(c, 0, 1, &srv);
        ID3D11DeviceContext_PSSetConstantBuffers(c, 0, 1, &cb);
        REL(rs), REL(ds), REL(vs), REL(ps), REL(gs), REL(hs), REL(dm), REL(il), REL(srv), REL(cb), REL(dsv);
    }
    for (int i = 0; i < 8; i++) REL(rtv[i]);
}

// With the viewport shifted left (jx < 0) / up (jy < 0) the render's last column / row was never drawn (DLSS smeared it
// into lines along the right edge, AL 149): it gets the one before from the back buffer.
static void edge_fill(ID3D11Resource *dst, ID3D11Resource *src, UINT w, UINT h, float jx, float jy) {
    UINT dx = jx < 0 && w > 1, dy = jy < 0 && h > 1;
    D3D11_BOX col = {w - 2, 0, 0, w - 1, h - dy, 1}, row = {0, h - 2, 0, w - dx, h - 1, 1}, corner = {w - 2, h - 2, 0, w - 1, h - 1, 1};
    if (dx) ID3D11DeviceContext_CopySubresourceRegion(g_ctx, dst, 0, w - 1, 0, 0, src, 0, &col);
    if (dy) ID3D11DeviceContext_CopySubresourceRegion(g_ctx, dst, 0, 0, h - 1, 0, src, 0, &row);
    if (dx && dy) ID3D11DeviceContext_CopySubresourceRegion(g_ctx, dst, 0, w - 1, h - 1, 0, src, 0, &corner);
}

void fgb_hudless(ID3D11Resource *bb, ID3D11Resource *depth, const float vp[16]) {
    if (!fgb_active()) return;
    static const float zero[4];
    wait_previous();
    if (g_react_frame != g_n) ID3D11DeviceContext_ClearUnorderedAccessViewFloat(g_ctx, g_uav[T_REACT], zero);   // no mask this frame
    UINT w = rw(), h = rh();
    float jx = g_sr ? g_jx : 0, jy = g_sr ? g_jy : 0;
    D3D11_BOX box = {0, 0, 0, w, h, 1};
    ID3D11Resource *hud = (ID3D11Resource *)g_tex[T_HUD];
    ID3D11DeviceContext_CopySubresourceRegion(g_ctx, hud, 0, 0, 0, 0, bb, 0, &box);
    edge_fill(hud, bb, w, h, jx, jy);
    if (!fgb_make_vectors(depth, vp)) return;
    g_hud_done = 1;
    if (!g_sr) return;
    // the SR round trip: inputs ready (fence 2n+1) -> the helper's output n % 2 (fsr n+1) -> into the back buffer, then the UI
    g_sh->jitter_x = jx, g_sh->jitter_y = jy;
    ID3D11DeviceContext4_Signal(g_c4, g_fence[0], 2ull * g_n + 1);
    ID3D11DeviceContext_Flush(g_ctx);
    STORE(sr_frames, g_n + 1);
    wake();
    // The GPU wait below must never wait for a helper that is gone: on the CPU first until it has taken the request. A slow
    // output is not a dead helper (a GPU stall while ReShade compiles): given up only on its error, its end or after 3 s
    // (a frozen one is ended here: it would hold fgb_stop 5 s).
    ULONGLONG t0 = GetTickCount64(), ms = 0;
    for (unsigned i = 0; LOAD(sr_done) < g_n + 1; i++) {
        ms = GetTickCount64() - t0;
        if (g_sh->error || (((i & 63) == 0 || ms > 20) && (ms > 3000 || !alive()))) {
            say("frame bridge: no DLSS output from the helper for frame %u (%u ms, helper %s) - bridge off", g_n, (unsigned)ms,
                g_sh->error ? "failed" : alive() ? "running" : "gone");
            TerminateProcess(g_helper, 1);
            g_live = 0;
            return;
        }
        if (i < 2000) YieldProcessor(); else Sleep(ms > 20);
    }
    ms = GetTickCount64() - t0;
    if (ms > 250 && g_slow++ < 20) say("frame bridge: DLSS output for frame %u came after %u ms (the GPU was busy) - kept going", g_n, (unsigned)ms);
    ID3D11DeviceContext4_Wait(g_c4, g_fence[1], g_n + 1);
    ID3D11Resource *out = (ID3D11Resource *)g_tex[T_SR0 + g_n % 2];
    if (g_sharpness > 0) {
        // RCAS into hudless, free now (the helper's SR read it before fsr n+1; frame generation reads it only in a frame
        // fgb_hud_post writes it again), then back into the SR output: frame generation finds the UI by comparing that with
        // the final picture, a sharpened final against an unsharpened copy would be UI everywhere
        g_k.k[0] = g_sharpness;
        dispatch(C_SHARP, g_srv[T_SR0 + g_n % 2], NULL, g_uav[T_HUD], NULL, NULL, g_w, g_h);
        ID3D11DeviceContext_CopyResource(g_ctx, out, hud);
    }
    ID3D11DeviceContext_CopyResource(g_ctx, bb, out);
    if (w < g_w || h < g_h) depth_upscale();
}

// after ReShade's effects on the SR output: the back buffer, still without the UI, is frame generation's HUD-less image
// (an older helper without HUD_POST keeps its SR output)
void fgb_hud_post(ID3D11Resource *bb) {
    if (!fgb_active() || !g_hud_done || !(g_sh->helper_caps & FGB_CAP_HUD_POST)) return;
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_tex[T_HUD], bb);
    g_hud_post = 1;
}

void fgb_present(ID3D11Resource *bb) {
    if (!fgb_active()) return;
    g_tid = GetCurrentThreadId();
    wait_previous();
    if (!g_hud_done) ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_tex[T_HUD], bb);   // no HUD-less point (menu, loading)
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_tex[T_FINAL], bb);
    ID3D11DeviceContext4_Signal(g_c4, g_fence[0], 2ull * g_n + 2);
    ID3D11DeviceContext_Flush(g_ctx);
    g_sh->reset = !g_hud_done || g_reset_next;
    g_reset_next = 0;
    uint32_t bit = 1u << g_n % 32;
    g_sh->hud_post = g_hud_post && g_hud_done ? g_sh->hud_post | bit : g_sh->hud_post & ~bit;
    if (!g_hud_done) g_have_prev = 0;   // the next scene frame: the camera not moved (AL 115: a smear after every menu)
    STORE(frames, g_n + 1);
    wake();
    // one frame of lead (the block's single-slot fields rest on it): frame n is left when the helper has shown n - 1
    ULONGLONG t0 = GetTickCount64();
    for (unsigned i = 0; LOAD(done) < g_n; i++) {
        if (g_sh->error || ((i & 63) == 0 && GetTickCount64() - t0 > 250)) break;
        if (i < 200) YieldProcessor(); else Sleep(0);
    }
    __atomic_store_n(&g_n, g_n + 1, __ATOMIC_RELAXED);
    g_hud_done = g_waited = g_hud_post = 0;
    g_jx = g_jy = 0;   // a frame that never asks fgb_jitter is not jittered
}

// ---- restart (the F11 switch, AL 165-167) and lost fences (AL 166, 173)
static LRESULT CALLBACK child_proc(HWND h, UINT m, WPARAM w, LPARAM l) { return m == WM_NCHITTEST ? HTTRANSPARENT : DefWindowProcW(h, m, w, l); }
static HWND child(const wchar_t *cls) {   // over the game window's client area; the mouse goes through to the game
    WNDCLASSW wc = {0};
    RECT rc = {0};
    wc.lpfnWndProc = child_proc, wc.hInstance = GetModuleHandleW(NULL), wc.lpszClassName = cls;
    RegisterClassW(&wc);
    GetClientRect(g_hwnd, &rc);
    return CreateWindowExW(WS_EX_NOPARENTNOTIFY, cls, L"", WS_CHILD | WS_VISIBLE, 0, 0, rc.right, rc.bottom, g_hwnd, NULL, wc.hInstance, NULL);
}
int fgb_can_restart(void) { return fgb_active() && (g_sh->helper_caps & FGB_CAP_RESTART); }
int fgb_fences_lost(void) {   // the helper's D3D12 device was lost: Windows completes its shared fences for good
    return fgb_active() && (ID3D11Fence_GetCompletedValue(g_fence[1]) == UINT64_MAX || ID3D11Fence_GetCompletedValue(g_fence[2]) == UINT64_MAX);
}
static int restart_off(void) {
    g_live = 0;
    release_gpu_waits();
    return -1;
}
// At the end of a Present only, once the helper has shown what it was given: it is ended and a new one started on the same
// names with the new technology, from the frame the old one stopped at (FGB_CAP_RESTART). 1 switched, 0 not possible,
// -1 the new one did not start (the bridge is off, the GPU waits released).
int fgb_restart(unsigned tech) {
    if (!fgb_can_restart()) return 0;
    DisableProcessWindowsGhosting();   // the switch holds the window for a second: no "Not Responding" ghost a player would close
    uint32_t f = LOAD(frames);
    for (ULONGLONG t0 = GetTickCount64(); LOAD(done) < f && GetTickCount64() - t0 < 1000;) Sleep(1);
    ID3D11DeviceContext_Flush(g_ctx);
    end_helper(2000);   // gone before its fences' names are made again
    if (LOAD(done) < f) release_gpu_waits();   // waits queued on the old fences would never end once they are replaced
    // a fresh window: on one that had the old helper's swap chain Windows refuses another process's (0x80070005, AL 166).
    // shortcut: it keeps its size when the game window changes size; follow WM_SIZE if a player who switches and resizes reports a cut picture
    if (g_switch) DestroyWindow(g_switch);
    if (!(g_switch = child(L"fgb_switch"))) return say("frame bridge: switch window not made (%lu)", GetLastError()), restart_off();
    g_sh->hwnd = (uint32_t)(uintptr_t)g_switch;
    g_sh->helper_ok = g_sh->error = g_sh->helper_caps = g_sh->fg_max = g_sh->driver_vsync = g_sh->sr_backend = g_sh->fg_backend = 0;
    g_sh->tech = g_tech = tech;
    if (!make_fences(f)) return say("frame bridge: switch fences not made - off"), restart_off();
    g_sh->done = f;
    STORE(frames, f);
    g_reset_next = 1;   // no history across the switch
    if (!wcsstr(g_cmd, L" append")) wcscat(g_cmd, L" append");   // the new helper's log goes on after the old one's
    if (!launch()) return restart_off();
    if (g_sh->fg_frames > g_sh->fg_max) g_sh->fg_frames = g_sh->fg_max;
    say("frame bridge: switched - upscaling %s, frame generation %s (frame generation up to %ux)", k_be[fgb_sr_backend() % 3],
        k_be[fgb_fg_backend() % 3], g_sh->fg_max + 1);
    return 1;
}

// ---- after the bridge, while the game's swap chain sits on its hidden window (AL 107): each frame is copied into a swap
// chain of this file's on a click-through child over the game's client area (one on the game's window itself after the
// helper's is never shown: presents succeed, the window keeps the helper's last frame). Device and context are the back
// buffer's own (a settings change may bring a new device: a copy with the first one's context removed the device).
static IDXGISwapChain *g_fb_sc;
static HWND g_fb_wnd;
static RECT g_fb_rc;
static D3D11_TEXTURE2D_DESC g_fb_src;
static unsigned g_fb_tries;
static ID3D11Device *g_fb_dev;
static ID3D11DeviceContext *g_fb_ctx;
static HRESULT(STDMETHODCALLTYPE *g_fb_present)(IDXGISwapChain *, UINT, UINT);   // DXGI's own Present for it
static uint8_t *g_fb_watch;   // that Present when it is DXGI's code itself: looked up again once another mod jumps over its start
IDXGISwapChain *fgb_fallback_sc(void) { return g_fb_sc; }
HWND fgb_fallback_window(void) { return g_fb_wnd; }
void fgb_fallback_close(void) {
    REL(g_fb_sc), REL(g_fb_ctx), REL(g_fb_dev);
    g_fb_present = NULL, g_fb_watch = NULL;
    if (g_fb_wnd) DestroyWindow(g_fb_wnd), g_fb_wnd = NULL;
}

// n bytes at an RVA of a loaded module as its file has them
static int file_read(HANDLE f, const IMAGE_NT_HEADERS32 *nt, uint32_t rva, void *out, DWORD n) {
    const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    DWORD off = rva < nt->OptionalHeader.SizeOfHeaders ? rva : ~0u, got = 0;
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (rva - s[i].VirtualAddress < s[i].SizeOfRawData) off = rva - s[i].VirtualAddress + s[i].PointerToRawData;
    return off != ~0u && SetFilePointer(f, (LONG)off, NULL, FILE_BEGIN) == off && ReadFile(f, out, n, &got, NULL) && got == n;
}
// The function in slot `slot` of a DXGI object's table as DXGI's file has it, past a jump another mod put over its start.
// Why (AL 107): the Steam overlay and the 4K UI mod hook DXGI's tables (the overlay early and again on top later), and a
// jump was found over dxgi's own code; called through them, the fallback's swap chain was taken for the game's and their
// Present hooks led back into the add-on (a nested-Present loop: frames dropped, before that a stack overflow). The table
// entry comes from the file (the table in memory may hold another mod's function; the loaded header's ImageBase is the
// load address, the file's is the one the entry is relative to); a jump is gone past only over the hot-patch start
// 8B FF 55 8B EC (mov edi,edi; push ebp; mov ebp,esp: whole instructions without a relative operand; this PC's 32-bit
// dxgi.dll starts CreateSwapChain and Present so) with the next 3 bytes as in the file. NULL: it does not fit. *direct:
// 1 when it is DXGI's code itself (no jump over it), which another mod may still hook later.
static const uint8_t k_hot[10] = {0x8B, 0xFF, 0x55, 0x8B, 0xEC};
static void *dxgi_own(void *object, unsigned slot, int *direct) {
    static uint8_t *s_fn[4], *s_past[4];   // the stubs past a jump, one per function
    uint8_t *entry = (uint8_t *)(*(void ***)object + slot), *m = NULL, *fn = NULL, code[8];
    wchar_t path[MAX_PATH];
    uint32_t v, base;
    *direct = 0;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)entry, (HMODULE *)&m) ||
        !GetModuleFileNameW((HMODULE)m, path, MAX_PATH))
        return NULL;
    const IMAGE_NT_HEADERS32 *nt = (const void *)(m + ((const IMAGE_DOS_HEADER *)m)->e_lfanew);
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    if (file_read(f, nt, (uint32_t)(entry - m), &v, 4) && file_read(f, nt, (uint32_t)((uint8_t *)&nt->OptionalHeader.ImageBase - m), &base, 4) &&
        v - base < nt->OptionalHeader.SizeOfImage - 8 && file_read(f, nt, v - base, code, 8)) {
        fn = m + (v - base);
        if (!memcmp(fn, k_hot, 5)) *direct = 1;
        else if (memcmp(code, k_hot, 5) || memcmp(fn + 5, code + 5, 3)) fn = NULL;
        else {
            int i = 0;
            while (i < 4 && s_fn[i] && s_fn[i] != fn) i++;
            if (i < 4 && !s_fn[i] && (s_past[i] = stub(k_hot, 10))) jump(s_past[i] + 5, fn + 5, 5), s_fn[i] = fn;
            fn = i < 4 && s_fn[i] == fn ? s_past[i] : NULL;
        }
    }
    CloseHandle(f);
    return fn;
}

static IDXGISwapChain *fb_create(const D3D11_TEXTURE2D_DESC *s) {
    typedef HRESULT(STDMETHODCALLTYPE * create_fn)(IDXGIFactory *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory *f = NULL;
    IDXGISwapChain *sc = NULL;
    create_fn create = NULL;
    int direct;
    HRESULT hr = ID3D11Device_QueryInterface(g_fb_dev, &IID_IDXGIDevice, (void **)&xd);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(xd, &ad);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&f);
    if (SUCCEEDED(hr) && !(create = (create_fn)dxgi_own(f, 10, &direct))) {   // CreateSwapChain is slot 10
        say("frame bridge: DXGI's CreateSwapChain starts with a jump the mod cannot go past - it calls the hooked function");
        create = f->lpVtbl->CreateSwapChain;
    }
    if (SUCCEEDED(hr) && !(g_fb_wnd = child(L"fgb_fallback"))) hr = HRESULT_FROM_WIN32(GetLastError());
    if (SUCCEEDED(hr)) {
        // flip model (the window's other swap chain, the helper's, was flip too); its buffers take no _SRGB format
        DXGI_FORMAT ff = s->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM
                       : s->Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : s->Format;
        DXGI_SWAP_CHAIN_DESC d = {{s->Width, s->Height, {0, 1}, ff, 0, 0}, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2, g_fb_wnd, TRUE, DXGI_SWAP_EFFECT_FLIP_DISCARD, 0};
        GetClientRect(g_hwnd, &g_fb_rc);
        if (FAILED(hr = create(f, (IUnknown *)g_fb_dev, &d, &sc))) {   // a format flip model does not take: blit
            d.BufferDesc.Format = s->Format, d.BufferCount = 1, d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            hr = create(f, (IUnknown *)g_fb_dev, &d, &sc);
        }
        if (SUCCEEDED(hr)) IDXGIFactory_MakeWindowAssociation(f, g_fb_wnd, DXGI_MWA_NO_WINDOW_CHANGES);   // the game runs its window
    }
    if (FAILED(hr)) {
        sc = NULL;
        if (g_fb_wnd) DestroyWindow(g_fb_wnd), g_fb_wnd = NULL;
        say("frame bridge: the mod's own swapchain on the game window failed (0x%08lx), retrying", hr);
    }
    REL(f), REL(ad), REL(xd);
    return sc;
}
IDXGISwapChain *fgb_fallback_frame(ID3D11Resource *src) {
    D3D11_TEXTURE2D_DESC s;
    ID3D11Device *dev = NULL;
    ID3D11Resource *bb = NULL;
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)src, &s);
    ID3D11Resource_GetDevice(src, &dev);
    if (s.SampleDesc.Count != 1 || !dev) return REL(dev), NULL;
    if (g_fb_sc && (s.Width != g_fb_src.Width || s.Height != g_fb_src.Height || s.Format != g_fb_src.Format || dev != g_fb_dev)) {
        if (dev != g_fb_dev) say("frame bridge: the game's frames come from another D3D11 device now - the mod's swapchain follows");
        fgb_fallback_close();
    }
    if (!g_fb_sc) {
        if (g_fb_tries++ % 120) return REL(dev), NULL;   // after a failure: again 120 frames later
        REL(g_fb_ctx), REL(g_fb_dev);
        g_fb_dev = dev, dev = NULL;   // the reference GetDevice gave
        ID3D11Device_GetImmediateContext(g_fb_dev, &g_fb_ctx);
        if (!(g_fb_sc = fb_create(&s))) return NULL;
        g_fb_src = s, g_fb_tries = 0;
        say("frame bridge: the game's frames now go to its window through the mod's own swapchain (%ux%u)", s.Width, s.Height);
    }
    REL(dev);
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    if (rc.right != g_fb_rc.right || rc.bottom != g_fb_rc.bottom) g_fb_rc = rc, MoveWindow(g_fb_wnd, 0, 0, rc.right, rc.bottom, FALSE);   // the game resized its window
    if (FAILED(IDXGISwapChain_GetBuffer(g_fb_sc, 0, &IID_ID3D11Resource, (void **)&bb))) return NULL;
    ID3D11DeviceContext_CopyResource(g_fb_ctx, bb, src);
    REL(bb);
    return g_fb_sc;
}
// Through DXGI's own Present (AL 107): through other mods' hooks the fallback's frames went round into them a second time
// and, nested, were dropped. The swap chain was made by DXGI's own CreateSwapChain, so it is DXGI's object, no wrapper.
HRESULT fgb_fallback_present(UINT sync) {
    if (!g_fb_sc) return DXGI_ERROR_INVALID_CALL;
    if (!g_fb_present || (g_fb_watch && memcmp(g_fb_watch, k_hot, 5))) {
        int direct;
        void *own = dxgi_own(g_fb_sc, 8, &direct);   // Present is slot 8
        if (!own) say("frame bridge: DXGI's Present starts with a jump the mod cannot go past - it calls the hooked function");
        g_fb_present = own ? own : (void *)g_fb_sc->lpVtbl->Present;
        g_fb_watch = own && direct ? own : NULL;
    }
    return g_fb_present(g_fb_sc, sync, 0);
}
