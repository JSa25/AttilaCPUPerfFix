// Flag Wave: banners, standards and pennants as cloth in the wind. A flag pack (a mod pack that carries
// flagwave\flag_wave.txt with a 1) puts a marker vertex into each flag mesh and codes the cloth into its vertices'
// POSITION.w; the game's rigid prop vertex shaders are then made from ours (the 32-bit build's src/flag.hlsl.h: the
// game's code instruction for instruction plus the cloth), and a cloth simulation runs on the GPU once a frame for the
// flags that were drawn. Without such a pack nothing of this exists in the game: no wrapper, no table, no shader.
// Ctrl+Shift+F in game: the flags still (every prop drawn by the game's own shader) or waving again; they start still
// with attila64\flagwave_off.txt (the loader's "Waving flags" unticked), waving without it.
//
// What it relies on (notes/flag.md section 1: Sol's loader source 1.3.20, the installed 1.3.33 attila64.exe, data.pack):
// - The loader makes every vertex shader with its device's CreateVertexShader from the DXBC of the game's .fxc file and
//   keeps the game's bytes for its own name -> slot lookups and for CreateInputLayout: ours have the game's input and
//   output signatures and bind what the game's bind, plus t14 / t15.
// - It makes every vertex buffer with its device's CreateBuffer (vertex buffer bind, the game's data as initial data),
//   and lets go of them itself (Release, which nothing of ours sees): a buffer's address is forgotten when a new buffer
//   gets it.
// - It draws through its context: VSSetShader (not again for the shader already set), IASetVertexBuffers before draws,
//   DrawIndexedInstanced with start instance 0; constant blocks and views one slot at a time and only when they change
//   (its own record of them: what is lent here around a flag draw is given back after it).
// - data.pack's prop shaders: main view 55ca645c (sm_3_0 and sm_4_0) and 30a8b161 (sm_4_1: the same program), its twin
//   0cae34c7 (wind block at b1), shadow eb3006be (b0 only: the shadow pass's cloth gets the main view's wind lent at b2).
#include "gfx.h"
#include "../../32bit/src/flag.hlsl.h"   // the cloth's sizes, shared with the shaders
#include "../../32bit/src/flag.bc.h"     // the shaders, built by the 32-bit build's tools/flag_gen.c (the same bytes for both)
#include <stdio.h>

#define SWITCH_FILE "flagwave\\flag_wave.txt"

// ---- the pack switch: the loaded packs are asked in load order; the first that carries the file decides

// 1 / 0: the pack carries the switch file and its first byte is / is not a 1; -1: no such file in it, or not a pack this
// reads (PFH4 with a plain index: magic, flags, pack list count and size, file count, index size, time; 0x90 = encrypted)
static int pack_says(const wchar_t *path) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    int r = -1;
    uint32_t h[7];
    DWORD n;
    char *idx = NULL;
    LARGE_INTEGER at = {.QuadPart = 28};
    if (ReadFile(f, h, 28, &n, NULL) && n == 28 && h[0] == 0x34484650 && !(h[1] & 0x90) && h[5] && h[5] < (64u << 20) &&
        (at.QuadPart += h[3], SetFilePointerEx(f, at, NULL, FILE_BEGIN)) && (idx = HeapAlloc(GetProcessHeap(), 0, h[5] + 1)) &&
        ReadFile(f, idx, h[5], &n, NULL) && n == h[5]) {
        idx[h[5]] = 0;
        uint64_t off = 28ull + h[3] + h[5];   // where the files' bytes begin, in index order
        unsigned pos = 0, skip = h[1] & 0x40 ? 8 : 4;   // each entry: size, (a time,) the name
        for (unsigned i = 0; i < h[4] && pos + skip < h[5]; i++) {
            uint32_t size;
            memcpy(&size, idx + pos, 4);
            const char *name = idx + pos + skip;
            size_t len = strlen(name), k = 0;
            for (; len == sizeof SWITCH_FILE - 1 && k < len; k++) {
                char a = name[k] == '/' ? '\\' : name[k];
                if ((a >= 'A' && a <= 'Z' ? a + 32 : a) != SWITCH_FILE[k]) break;
            }
            if (len == sizeof SWITCH_FILE - 1 && k == len) {
                char c = 0;
                at.QuadPart = (LONGLONG)off;
                r = size && SetFilePointerEx(f, at, NULL, FILE_BEGIN) && ReadFile(f, &c, 1, &n, NULL) && n == 1 && c == '1';   // empty or damaged: off
                break;
            }
            pos += skip + (unsigned)len + 1;
            off += size;
        }
    }
    if (idx) HeapFree(GetProcessHeap(), 0, idx);
    CloseHandle(f);
    return r;
}

// the value between the quotes of the next `key "value";` line at or after *q (at most 250 bytes), NULL when none
static const char *line(const char **q, const char *key, int *len) {
    size_t kl = strlen(key);
    for (const char *p = *q; (p = strstr(p, key)) != NULL; p++) {
        if ((p != *q && p[-1] != '\n' && p[-1] != '\r') || p[kl] != ' ' || p[kl + 1] != '"') continue;
        const char *e = strchr(p + kl + 2, '"');
        if (!e || e - (p + kl + 2) > 250) continue;
        *len = (int)(e - (p + kl + 2));
        *q = e;
        return p + kl + 2;
    }
    return NULL;
}

// 1 on, 0 off, -1 no loaded pack has the file; who: the deciding pack. A mod is looked for in <game>\data, then (when
// there is no such file) in each add_working_directory folder in turn, as the game looks for it.
static int pack_switch(const char *text, char who[160]) {
    enum { P = MAX_PATH * 2 };
    const char *q = text, *m, *w;
    int ml, wl;
    while ((m = line(&q, "mod", &ml)) != NULL) {
        wchar_t name[260], dir[MAX_PATH], path[P];
        int n = MultiByteToWideChar(CP_UTF8, 0, m, ml, name, 259);
        if (n <= 0) continue;
        name[n] = 0;
        _snwprintf(path, P, L"%ls\\data\\%ls", g_root, name), path[P - 1] = 0;
        int r = pack_says(path);
        for (const char *d = text; r < 0 && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES && (w = line(&d, "add_working_directory", &wl)) != NULL;) {
            if ((n = MultiByteToWideChar(CP_UTF8, 0, w, wl, dir, MAX_PATH - 1)) <= 0) continue;
            dir[n] = 0;
            _snwprintf(path, P, L"%ls\\%ls", dir, name), path[P - 1] = 0;
            r = pack_says(path);
        }
        if (r >= 0) return _snprintf(who, 159, "%.*s", ml, m), who[159] = 0, r;
    }
    return -1;
}

// The game's packs this start: the list the loader writes for the game, <game>\used_mods_64.txt, before plugins load
// (its own packs folder first, then the player's mod list). A copy older than this process is an earlier start's: the
// game of this start was given no list. At most cap - 1 bytes; empty when there is none.
static void mods_text(char *t, DWORD cap) {
    wchar_t p[MAX_PATH];
    FILETIME made, wrote, x;
    DWORD n = 0;
    _snwprintf(p, MAX_PATH, L"%ls\\used_mods_64.txt", g_root), p[MAX_PATH - 1] = 0;
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        if (!GetFileTime(f, NULL, NULL, &wrote) || !GetProcessTimes(GetCurrentProcess(), &made, &x, &x, &x) || CompareFileTime(&wrote, &made) < 0 ||
            !ReadFile(f, t, cap - 1, &n, NULL))
            n = 0;
        CloseHandle(f);
    }
    t[n] = 0;
}

// ---- what is known, and its lock: shaders and buffers may be made on another thread than the one that draws
static SRWLOCK g_lock = SRWLOCK_INIT;   // every change of the tables below; the mesh table's reads (shared)
static uint8_t *g_mem;                  // the tables, allocated when the fix goes in

// Our shader objects by address: the pointer with its row of GAME (below) in the low two bits. Read without the lock (a word is
// written whole); a reference is held on each, so its address cannot pass to another object while it is listed. One
// only we hold any more (the game let it go) is let go and taken out (sweep), the words after it moved back; while that
// runs g_vs_ver is odd, and a reader that met a change reads again.
enum { SHADERS = 4096, SWEEP = 64 };
static uintptr_t *g_vs;
static unsigned g_vs_used;
static volatile LONG g_vs_ver;
static unsigned vs_home(uintptr_t p) { return (unsigned)((p >> 4) * 0x9E3779B1u) >> 20; }
static int row_of(const void *vs) {
    for (;;) {
        LONG v = __atomic_load_n(&g_vs_ver, __ATOMIC_ACQUIRE);
        int k = -1;
        for (unsigned h = vs_home((uintptr_t)vs);; h = (h + 1) & (SHADERS - 1)) {
            uintptr_t e = __atomic_load_n(&g_vs[h], __ATOMIC_RELAXED);
            if (!e) break;
            if ((e & ~(uintptr_t)3) == (uintptr_t)vs) { k = (int)(e & 3); break; }
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!(v & 1) && __atomic_load_n(&g_vs_ver, __ATOMIC_RELAXED) == v) return k;
    }
}
static int keep_vs(ID3D11VertexShader *vs, int r) {   // under the lock; 0: no room (three quarters in use)
    uintptr_t p = (uintptr_t)vs;
    unsigned h = vs_home(p);
    if (p & 3 || g_vs_used >= SHADERS / 4 * 3) return 0;
    while (g_vs[h]) h = (h + 1) & (SHADERS - 1);
    ID3D11VertexShader_AddRef(vs);
    __atomic_store_n(&g_vs[h], p | (unsigned)r, __ATOMIC_RELEASE), g_vs_used++;
    return 1;
}
static void sweep(void) {   // under the lock: ours that only we still hold, let go and taken out
    __atomic_store_n(&g_vs_ver, g_vs_ver + 1, __ATOMIC_RELEASE), __atomic_thread_fence(__ATOMIC_SEQ_CST);   // odd: readers wait
    for (unsigned h = 0; h < SHADERS;) {
        IUnknown *u = (IUnknown *)(g_vs[h] & ~(uintptr_t)3);
        if (!u || (IUnknown_AddRef(u), IUnknown_Release(u) != 1)) { h++; continue; }
        IUnknown_Release(u), g_vs_used--;
        unsigned i = h, j = h;   // as forget(): every later word that belongs at or before i moves back into the gap
        for (;;) {
            j = (j + 1) & (SHADERS - 1);
            if (!g_vs[j]) break;
            unsigned k = vs_home(g_vs[j]);
            if (i <= j ? k <= i || k > j : k <= i && k > j) __atomic_store_n(&g_vs[i], g_vs[j], __ATOMIC_RELAXED), i = j;
        }
        __atomic_store_n(&g_vs[i], 0, __ATOMIC_RELAXED);   // h is looked at again: a word may have moved into it
    }
    __atomic_store_n(&g_vs_ver, g_vs_ver + 1, __ATOMIC_RELEASE);
}

// The flag meshes: (D3D's vertex buffer, byte offset of the marker) -> its six numbers. Open hashing on the buffer, so a
// buffer's meshes lie together and are found again when it goes; a removal moves the rest back (nothing left behind).
// A bit per buffer address, set for every buffer that holds a flag mesh and cleared only with the whole table, is read
// without the lock: a draw from any other buffer looks no further.
enum { MESHES = 16384, MAX_MESHES = 8192, BITS = 1 << 16 };
static struct mesh { void *buf; uint32_t off; float prm[6]; } *g_mesh;
static unsigned g_meshes;
static uint32_t *g_bits;
static volatile LONG g_found;
static unsigned mesh_home(const void *b) { return (unsigned)(((uintptr_t)b >> 4) * 0x9E3779B1u) >> 18; }
static unsigned bit_of(const void *b) { return (unsigned)(((uintptr_t)b >> 4) * 0x85EBCA6Bu) >> 16; }
static int maybe(const void *b) { unsigned i = bit_of(b); return __atomic_load_n(&g_bits[i >> 5], __ATOMIC_RELAXED) >> (i & 31) & 1; }

static int is_flag(void *buf, uint32_t off, float prm[6]) {
    int r = 0;
    AcquireSRWLockShared(&g_lock);
    for (unsigned h = mesh_home(buf); g_mesh[h].buf; h = (h + 1) & (MESHES - 1))
        if (g_mesh[h].buf == buf && g_mesh[h].off == off) { memcpy(prm, g_mesh[h].prm, 24), r = 1; break; }
    ReleaseSRWLockShared(&g_lock);
    return r;
}

// a vertex buffer made with this data: its marker vertices ("FwSimV01", then the six numbers) at any byte offset
static void learn(void *buf, const uint8_t *d, uint32_t size) {
    int found = 0;
    if (!buf || !d || size < 32) return;
    for (uint32_t o = 0; o + 32 <= size; o++) {
        const uint8_t *p = memchr(d + o, 'F', size - 32 - o + 1);
        if (!p) break;
        o = (uint32_t)(p - d);
        if (memcmp(p, "FwSimV01", 8)) continue;
        AcquireSRWLockExclusive(&g_lock);
        if (g_meshes < MAX_MESHES) {   // (a full table: this mesh draws as the plain model)
            unsigned h = mesh_home(buf), i = bit_of(buf);
            while (g_mesh[h].buf) h = (h + 1) & (MESHES - 1);
            g_mesh[h].off = o, memcpy(g_mesh[h].prm, p + 8, 24);
            g_mesh[h].buf = buf, g_meshes++, found++;
            __atomic_store_n(&g_bits[i >> 5], g_bits[i >> 5] | 1u << (i & 31), __ATOMIC_RELEASE);
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (found && InterlockedExchangeAdd(&g_found, found) == 0) say("flag sim: first flag meshes found in a new vertex buffer (%d)", found);
}

// a buffer at this address is no longer the one learnt there (a new buffer got it): its meshes must not be taken for it
static void forget(void *buf) {
    if (!buf || !maybe(buf)) return;
    AcquireSRWLockExclusive(&g_lock);
    for (unsigned h = mesh_home(buf); g_mesh[h].buf;) {
        if (g_mesh[h].buf != buf) { h = (h + 1) & (MESHES - 1); continue; }
        unsigned i = h, j = h;   // remove the entry at h; every later one that belongs at or before i moves back into the gap
        for (;;) {
            j = (j + 1) & (MESHES - 1);
            if (!g_mesh[j].buf) break;
            unsigned k = mesh_home(g_mesh[j].buf);
            if (i <= j ? k <= i || k > j : k <= i && k > j) g_mesh[i] = g_mesh[j], i = j;
        }
        g_mesh[i].buf = NULL, g_meshes--;   // h is looked at again: an entry may have moved into it
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// ---- the loader's device: its shaders and vertex buffers
typedef HRESULT(STDMETHODCALLTYPE *cvs_fn)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11VertexShader **);
typedef HRESULT(STDMETHODCALLTYPE *cbuf_fn)(ID3D11Device *, const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **);
static cvs_fn g_cvs;
static cbuf_fn g_cbuf;

// The game's prop shaders (hash and length of the DXBC the loader passes, from data.pack: notes/flag.md) and their kind
// (0 main view, 1 shadow, 2 the main view's twin); ours for each kind; per row the game's own, made once a device from
// the game's bytes on the real device, drawn while the flags are still.
static const struct { uint64_t hash; uint32_t len; int kind; const char *name; } GAME[4] = {
    {0x55ca645c65c0fbe6ull, 4788, 0, "main view 55ca645c"},
    {0x30a8b1615efd57cbull, 4792, 0, "main view 30a8b161 (sm_4_1)"},
    {0xeb3006be08a96700ull, 2200, 1, "shadow eb3006be"},
    {0x0cae34c7869ca505ull, 4784, 2, "main view twin 0cae34c7"}};
static const struct { const unsigned char *bc; uint32_t len; } OURS[3] = {
    {flag_main_vs, sizeof flag_main_vs}, {flag_shadow_vs, sizeof flag_shadow_vs}, {flag_twin_vs, sizeof flag_twin_vs}};
static unsigned g_made[4];
static ID3D11VertexShader *g_own[4];

static uint64_t fnv64(const uint8_t *p, SIZE_T n) {
    uint64_t h = 1469598103934665603ull;
    while (n--) h = (h ^ *p++) * 1099511628211ull;
    return h;
}
static HRESULT STDMETHODCALLTYPE make_vs(ID3D11Device *d, const void *bc, SIZE_T n, ID3D11ClassLinkage *l, ID3D11VertexShader **out) {
    int r = 0;
    while (r < 4 && (n != GAME[r].len || fnv64(bc, n) != GAME[r].hash)) r++;
    if (r == 4 || !out) return g_cvs(d, bc, n, l, out);
    int k = GAME[r].kind;
    HRESULT hr = g_cvs(d, OURS[k].bc, OURS[k].len, l, out);
    if (FAILED(hr)) return say("flag wave: ours refused (0x%08lx) - the game's own", (unsigned long)hr), g_cvs(d, bc, n, l, out);
    AcquireSRWLockExclusive(&g_lock);
    unsigned nth = ++g_made[r];
    if (nth % SWEEP == 0) sweep();
    int kept = keep_vs(*out, r);
    if (!g_own[r]) ID3D11Device_CreateVertexShader(gfx_device(), bc, n, NULL, &g_own[r]);
    ReleaseSRWLockExclusive(&g_lock);
    if (nth == 1) say("flag wave: %s shader created from ours", GAME[r].name);
    if (kept) return hr;
    // no room to know this copy by: the game's own, whose flags draw rigid (ours, unknown, would draw them without the cloth)
    static volatile LONG told;
    if (!InterlockedExchange(&told, 1)) say("flag wave: %s shader made from ours %u times - more than remembered; further copies are the game's own", GAME[r].name, nth);
    ID3D11VertexShader_Release(*out), *out = NULL;
    return g_cvs(d, bc, n, l, out);
}

static HRESULT STDMETHODCALLTYPE make_buf(ID3D11Device *d, const D3D11_BUFFER_DESC *bd, const D3D11_SUBRESOURCE_DATA *sd, ID3D11Buffer **out) {
    HRESULT hr = g_cbuf(d, bd, sd, out);
    if (SUCCEEDED(hr) && out && *out) {
        forget(*out);
        if (bd->BindFlags & D3D11_BIND_VERTEX_BUFFER && sd) learn(*out, sd->pSysMem, bd->ByteWidth);
    }
    return hr;
}

// ---- the cloth simulation (its D3D objects exist from the first flag draw until the device goes)
static ID3D11ComputeShader *g_match, *g_step;
static ID3D11Buffer *g_gather, *g_gparam, *g_slot, *g_grid, *g_cb, *g_wind;   // g_wind: the game's wind_VS block (held)
static ID3D11ShaderResourceView *g_gather_srv, *g_gparam_srv, *g_slot_srv, *g_grid_srv;
static ID3D11UnorderedAccessView *g_slot_uav, *g_grid_uav;
static float *g_gp;                  // per gathered instance: x range, size, side, pole y / z, pass (0), 0
static unsigned g_ng, g_frame;       // gathered since the last run; the simulation's frame (from 101)
static int g_ready;                  // 1 set up, -1 not possible (logged), 0 not yet
static LONG g_sim_at = -1, g_wind_at = -1;   // g_frames at the last run / wind read
static LARGE_INTEGER g_t0, g_t1, g_freq;
// wind speed scale, air pressure, skin drag, still-air damping; turbulence, shear, bending, gust size: setting D
static const float TUNE[8] = {5.0f, 0.8f, 0.03f, 0.8f, 0.45f, 0.08f, 0.005f, 0.35f};

static ID3D11Buffer *buffer(ID3D11Device *d, UINT bytes, UINT bind, UINT misc, UINT stride) {
    D3D11_BUFFER_DESC bd = {bytes, D3D11_USAGE_DEFAULT, bind, 0, misc, stride};
    ID3D11Buffer *b = NULL;
    return SUCCEEDED(ID3D11Device_CreateBuffer(d, &bd, NULL, &b)) ? b : NULL;
}
static ID3D11ShaderResourceView *srv(ID3D11Device *d, ID3D11Buffer *b, UINT n, int raw) {
    D3D11_SHADER_RESOURCE_VIEW_DESC v = {raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN, D3D11_SRV_DIMENSION_BUFFEREX,
                                         .BufferEx = {0, n, raw ? D3D11_BUFFEREX_SRV_FLAG_RAW : 0}};
    ID3D11ShaderResourceView *r = NULL;
    return b && SUCCEEDED(ID3D11Device_CreateShaderResourceView(d, (ID3D11Resource *)b, &v, &r)) ? r : NULL;
}
static ID3D11UnorderedAccessView *uav(ID3D11Device *d, ID3D11Buffer *b, UINT n) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER, .Buffer = {0, n, 0}};
    ID3D11UnorderedAccessView *r = NULL;
    return b && SUCCEEDED(ID3D11Device_CreateUnorderedAccessView(d, (ID3D11Resource *)b, &u, &r)) ? r : NULL;
}
static void drop(void *pp) {   // a D3D object of ours (or one we were given) let go, its pointer cleared
    IUnknown **p = pp;
    if (*p) IUnknown_Release(*p), *p = NULL;
}

static void set_up(ID3D11DeviceContext *c) {
    ID3D11Device *d = gfx_device();   // the real device: nothing of ours reaches a wrapper
    enum { NSLOT = FS_SLOTS * FS_SLOT4 + 1 + 2 * FS_NB, NGRID = FS_SLOTS * FS_N * 2 };   // slots, header, the lookup lists; positions, previous
    if (d) ID3D11Device_CreateComputeShader(d, flag_match_cs, sizeof flag_match_cs, NULL, &g_match), ID3D11Device_CreateComputeShader(d, flag_step_cs, sizeof flag_step_cs, NULL, &g_step);
    g_gather = d ? buffer(d, FS_GATHER * 112, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0) : NULL;
    g_gparam = d ? buffer(d, FS_GATHER * 32, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16) : NULL;
    g_slot = d ? buffer(d, NSLOT * 16, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16) : NULL;
    g_grid = d ? buffer(d, NGRID * 16, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16) : NULL;
    g_cb = d ? buffer(d, 80, D3D11_BIND_CONSTANT_BUFFER, 0, 0) : NULL;
    g_gather_srv = d ? srv(d, g_gather, FS_GATHER * 112 / 4, 1) : NULL;
    g_gparam_srv = d ? srv(d, g_gparam, FS_GATHER * 2, 0) : NULL;
    g_slot_srv = d ? srv(d, g_slot, NSLOT, 0) : NULL;
    g_grid_srv = d ? srv(d, g_grid, FS_SLOTS * FS_N, 0) : NULL;   // the vertex shader reads the positions only
    g_slot_uav = d ? uav(d, g_slot, NSLOT) : NULL;
    g_grid_uav = d ? uav(d, g_grid, NGRID) : NULL;
    g_ready = g_match && g_step && g_cb && g_gather_srv && g_gparam_srv && g_slot_srv && g_grid_srv && g_slot_uav && g_grid_uav ? 1 : -1;
    if (g_ready > 0) {   // every slot unused, every particle unset: zeros, as the shaders expect at the start
        static const UINT zero[4];
        ID3D11DeviceContext_ClearUnorderedAccessViewUint(c, g_slot_uav, zero);
        ID3D11DeviceContext_ClearUnorderedAccessViewUint(c, g_grid_uav, zero);
    }
    g_frame = 100, g_ng = 0;
    QueryPerformanceFrequency(&g_freq), QueryPerformanceCounter(&g_t0), g_t1 = g_t0;
    say(g_ready > 0 ? "flag sim set up" : "flag sim NOT set up: buffers / views not created");
}

// once a frame, at the first flag drawn: the previous frame's gathered flags, with the game's compute state put back after
static void simulate(ID3D11DeviceContext *c) {
    if (!g_ready) set_up(c);
    if (g_ready < 0) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = (float)(now.QuadPart - g_t1.QuadPart) / (float)g_freq.QuadPart, t = (float)(now.QuadPart - g_t0.QuadPart) / (float)g_freq.QuadPart;
    g_t1 = now;
    dt = dt < 1.0f / 240 ? 1.0f / 240 : dt > 1.0f / 30 ? 1.0f / 30 : dt;
    float cb[20] = {(float)g_ng, dt, t, (float)++g_frame};   // sim0, tune0, tune1; tune2 and sim1 are read by neither shader
    memcpy(cb + 4, TUNE, sizeof TUNE);
    ID3D11DeviceContext_UpdateSubresource(c, (ID3D11Resource *)g_cb, 0, NULL, cb, 0, 0);
    if (g_ng) {
        D3D11_BOX box = {0, 0, 0, g_ng * 32, 1, 1};
        ID3D11DeviceContext_UpdateSubresource(c, (ID3D11Resource *)g_gparam, 0, &box, g_gp, 0, 0);
    }
    ID3D11ComputeShader *cs = NULL;
    ID3D11ClassInstance *ci[256];
    UINT nci = 256;
    ID3D11Buffer *cbs[3] = {0}, *mine[3] = {g_cb, g_wind, NULL};
    ID3D11ShaderResourceView *views[2] = {0}, *in[2] = {g_gather_srv, g_gparam_srv};
    ID3D11UnorderedAccessView *uavs[2] = {0}, *outv[2] = {g_slot_uav, g_grid_uav};
    ID3D11DeviceContext_CSGetShader(c, &cs, ci, &nci);
    ID3D11DeviceContext_CSGetConstantBuffers(c, 0, 3, cbs);
    ID3D11DeviceContext_CSGetShaderResources(c, 0, 2, views);
    ID3D11DeviceContext_CSGetUnorderedAccessViews(c, 0, 2, uavs);
    ID3D11DeviceContext_CSSetConstantBuffers(c, 0, 3, mine);
    ID3D11DeviceContext_CSSetShaderResources(c, 0, 2, in);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(c, 0, 2, outv, NULL);
    ID3D11DeviceContext_CSSetShader(c, g_match, NULL, 0);
    ID3D11DeviceContext_Dispatch(c, 1, 1, 1);
    ID3D11DeviceContext_CSSetShader(c, g_step, NULL, 0);
    ID3D11DeviceContext_Dispatch(c, FS_SLOTS, 1, 1);
    ID3D11DeviceContext_CSSetShader(c, cs, nci ? ci : NULL, nci);
    ID3D11DeviceContext_CSSetConstantBuffers(c, 0, 3, cbs);
    ID3D11DeviceContext_CSSetShaderResources(c, 0, 2, views);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(c, 0, 2, uavs, NULL);
    drop(&cs);
    for (UINT i = 0; i < nci && i < 256; i++) drop(&ci[i]);
    for (int i = 0; i < 3; i++) drop(&cbs[i]);
    for (int i = 0; i < 2; i++) drop(&views[i]), drop(&uavs[i]);
    g_ng = 0;
}

// a main-view draw of a flag mesh: its instance records (112 bytes each) copied on the GPU for the next run, its
// numbers noted once per instance; what does not fit draws with the shader's own wave
static void gather(ID3D11DeviceContext *c, ID3D11Buffer *inst, UINT off, UINT n, const float *prm) {
    D3D11_BUFFER_DESC bd;
    ID3D11Buffer_GetDesc(inst, &bd);
    if (off >= bd.ByteWidth) return;
    if (n > FS_GATHER - g_ng) n = FS_GATHER - g_ng;
    if (n > (bd.ByteWidth - off) / 112) n = (bd.ByteWidth - off) / 112;
    if (!n) return;
    D3D11_BOX box = {off, 0, 0, off + n * 112, 1, 1};
    ID3D11DeviceContext_CopySubresourceRegion(c, (ID3D11Resource *)g_gather, 0, g_ng * 112, 0, 0, (ID3D11Resource *)inst, 0, &box);
    for (; n; n--, g_ng++) memcpy(g_gp + g_ng * 8, prm, 24), g_gp[g_ng * 8 + 6] = g_gp[g_ng * 8 + 7] = 0;
}

// ---- the loader's context: what it has bound (the shader's kind, input slots 0 and 1), and its instanced draws.
// Binds and draws come on the loader's drawing thread, in the order D3D gets them.
typedef void(STDMETHODCALLTYPE *vss_fn)(ID3D11DeviceContext *, ID3D11VertexShader *, ID3D11ClassInstance *const *, UINT);
typedef void(STDMETHODCALLTYPE *iavb_fn)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *, const UINT *, const UINT *);
typedef void(STDMETHODCALLTYPE *clear_fn)(ID3D11DeviceContext *);
typedef void(STDMETHODCALLTYPE *dii_fn)(ID3D11DeviceContext *, UINT, UINT, UINT, INT, UINT);
static vss_fn g_vss;
static iavb_fn g_iavb;
static clear_fn g_clear;
static dii_fn g_dii;
static int g_row = -1;               // the bound vertex shader's row; -1: not ours (a shader D3D holds bound is never swept)
static ID3D11VertexShader *g_set;    // the shader the loader set
static ID3D11DeviceContext *g_lc;    // its context (gfx's object)
static int g_off;                    // 1: the flags are still (Ctrl+Shift+F; flagwave_off.txt at start)
static struct { ID3D11Buffer *buf; UINT stride, off; } g_vb[2];

// what D3D draws with: the loader's shader, or while the flags are still the game's own for one of ours
static ID3D11VertexShader *shown(void) { return g_off && g_row >= 0 && g_own[g_row] ? g_own[g_row] : g_set; }
static void STDMETHODCALLTYPE set_vs(ID3D11DeviceContext *c, ID3D11VertexShader *vs, ID3D11ClassInstance *const *ci, UINT n) {
    g_lc = c, g_set = vs, g_row = vs ? row_of(vs) : -1;
    g_vss(c, shown(), ci, n);
}
static void STDMETHODCALLTYPE set_vb(ID3D11DeviceContext *c, UINT start, UINT n, ID3D11Buffer *const *b, const UINT *s, const UINT *o) {
    for (UINT i = start; i < 2 && i < start + n; i++) g_vb[i].buf = b[i - start], g_vb[i].stride = s[i - start], g_vb[i].off = o[i - start];
    g_iavb(c, start, n, b, s, o);
}
static void STDMETHODCALLTYPE clear(ID3D11DeviceContext *c) {
    g_row = -1, g_set = NULL, memset(g_vb, 0, sizeof g_vb);
    g_clear(c);
}

// A draw with one of our shaders whose first buffer may hold a flag. A flag: the mesh starts where the draw reads
// (offset + base vertex x stride) and the instances come as 112-byte records. Around its draw the simulation's views are
// lent to t14 / t15 and, in the shadow pass, the game's wind block to b2 (the game binds it for the main view only);
// what was there goes back after it, so D3D holds what the loader set. All of it on the real context: no wrapper sees it.
static __attribute__((noinline)) void flag_draw(ID3D11DeviceContext *lc, UINT indices, UINT instances, UINT start, INT base, UINT first) {
    ID3D11DeviceContext *c = gfx_context();
    int k = GAME[g_row].kind;
    float prm[6];
    if (!g_vb[1].buf || g_vb[1].stride != 112 || !is_flag(g_vb[0].buf, g_vb[0].off + (UINT)base * g_vb[0].stride, prm)) {
        g_dii(lc, indices, instances, start, base, first);
        return;
    }
    if (k != 1 && g_wind_at != g_frames) {   // the main view: the game has bound its wind block (b2; the twin's b1)
        ID3D11Buffer *b = NULL;
        g_wind_at = g_frames;
        ID3D11DeviceContext_VSGetConstantBuffers(c, k == 2 ? 1 : 2, 1, &b);
        if (b && b != g_wind) drop(&g_wind), g_wind = b;
        else drop(&b);
    }
    if (g_sim_at != g_frames) g_sim_at = g_frames, simulate(c);
    ID3D11ShaderResourceView *was[2] = {0}, *mine[2] = {g_slot_srv, g_grid_srv};
    ID3D11Buffer *cb = NULL;
    int views = g_ready > 0, wind = k == 1 && g_wind;
    if (views) ID3D11DeviceContext_VSGetShaderResources(c, 14, 2, was), ID3D11DeviceContext_VSSetShaderResources(c, 14, 2, mine);
    if (wind) ID3D11DeviceContext_VSGetConstantBuffers(c, 2, 1, &cb), ID3D11DeviceContext_VSSetConstantBuffers(c, 2, 1, &g_wind);
    if (views && k != 1) gather(c, g_vb[1].buf, g_vb[1].off, instances, prm);   // (start instance 0: the offset carries the start); the shadow pass takes no slots: the main view owns the cloth
    g_dii(lc, indices, instances, start, base, first);
    if (views) ID3D11DeviceContext_VSSetShaderResources(c, 14, 2, was), drop(&was[0]), drop(&was[1]);
    if (wind) ID3D11DeviceContext_VSSetConstantBuffers(c, 2, 1, &cb), drop(&cb);
}
// every DrawIndexedInstanced of the loader: a draw with a shader that is not ours, or while the flags are still, goes
// straight on
static void STDMETHODCALLTYPE draw(ID3D11DeviceContext *c, UINT indices, UINT instances, UINT start, INT base, UINT first) {
    if (g_row >= 0 && !g_off && maybe(g_vb[0].buf)) flag_draw(c, indices, instances, start, base, first);
    else g_dii(c, indices, instances, start, base, first);
}

// the device goes (the loader's dx_destroy): every D3D object of ours, and everything known about the old device's objects
static void gone(void) {
    AcquireSRWLockExclusive(&g_lock);
    for (unsigned i = 0; i < SHADERS; i++)
        if (g_vs[i]) IUnknown_Release((IUnknown *)(g_vs[i] & ~(uintptr_t)3));
    memset(g_vs, 0, SHADERS * sizeof *g_vs), g_vs_used = 0;
    memset(g_mesh, 0, MESHES * sizeof *g_mesh), g_meshes = 0;
    memset(g_bits, 0, BITS / 8);
    ReleaseSRWLockExclusive(&g_lock);
    drop(&g_match), drop(&g_step), drop(&g_gather_srv), drop(&g_gparam_srv), drop(&g_slot_srv), drop(&g_grid_srv), drop(&g_slot_uav), drop(&g_grid_uav);
    drop(&g_gather), drop(&g_gparam), drop(&g_slot), drop(&g_grid), drop(&g_cb), drop(&g_wind);
    for (int r = 0; r < 4; r++) drop(&g_own[r]);
    g_ready = 0, g_ng = 0, g_sim_at = g_wind_at = -1;
    g_row = -1, g_set = NULL, g_lc = NULL, memset(g_vb, 0, sizeof g_vb);
}

// Ctrl+Shift+F, once a frame: the flags still / waving, once per press, only while a window of this game is in front.
// D3D is given the shader for the new state at once (the loader does not set the one already set again).
static void hotkey(void) {
    static int was;
    DWORD pid = 0;
    int down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState('F') & 0x8000);
    if (down && !was && (GetWindowThreadProcessId(GetForegroundWindow(), &pid), pid == GetCurrentProcessId())) {
        g_off ^= 1;
        say("flag wave %s (Ctrl+Shift+F)", g_off ? "OFF" : "ON");
        if (g_row >= 0 && g_lc) g_vss(g_lc, shown(), NULL, 0);
    }
    was = down;
}

int flag_install(void) {
    char *mods = HeapAlloc(GetProcessHeap(), 0, 65536), who[160] = "";
    int sw = -1;
    if (mods) mods_text(mods, 65536), sw = pack_switch(mods, who), HeapFree(GetProcessHeap(), 0, mods);
    if (sw < 0) return say("flag wave not installed: no loaded pack carries the flag switch file (a flag pack does)"), 0;
    if (!sw) return say("flag wave not installed: a loaded pack's flag switch file says 0"), 0;
    enum { BYTES = SHADERS * sizeof *g_vs + MESHES * sizeof *g_mesh + BITS / 8 + FS_GATHER * 8 * sizeof(float) };
    if (!(g_mem = VirtualAlloc(NULL, BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) || !gfx_on_device_gone(gone))
        return say("flag wave not installed: no memory for its tables, or the D3D side takes no more listeners"), 0;
    g_mesh = (struct mesh *)g_mem, g_vs = (uintptr_t *)(g_mesh + MESHES), g_bits = (uint32_t *)(g_vs + SHADERS), g_gp = (float *)(g_bits + BITS / 32);
    g_cvs = (cvs_fn)gfx_wrap_dev(GFX_DEV(CreateVertexShader), (void *)make_vs), g_cbuf = (cbuf_fn)gfx_wrap_dev(GFX_DEV(CreateBuffer), (void *)make_buf);
    g_vss = (vss_fn)gfx_wrap(GFX_CTX(VSSetShader), (void *)set_vs), g_iavb = (iavb_fn)gfx_wrap(GFX_CTX(IASetVertexBuffers), (void *)set_vb);
    g_clear = (clear_fn)gfx_wrap(GFX_CTX(ClearState), (void *)clear), g_dii = (dii_fn)gfx_wrap(GFX_CTX(DrawIndexedInstanced), (void *)draw);
    each_frame(hotkey);
    say("flag wave on: %s carries " SWITCH_FILE " = 1; the game's prop shaders 55ca645c / 30a8b161 / 0cae34c7 (main view) and eb3006be (shadows) are made "
        "from ours", who);
    g_off = in_dir(L"flagwave_off.txt");
    say(g_off ? "flag wave: flags OFF at start (attila64\\flagwave_off.txt: \"Waving flags\" is unticked in the start window); Ctrl+Shift+F in game switches them on / off"
              : "flag wave: flags ON at start; Ctrl+Shift+F in game switches them off / on");
    return 1;
}
