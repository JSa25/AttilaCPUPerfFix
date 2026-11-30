// Flag Wave: banners, standards and pennants as cloth in the wind. A flag pack (a mod pack that carries
// flagwave\flag_wave.txt with a 1) puts a marker vertex into each flag mesh and codes the cloth into its vertices'
// POSITION.w; the game's three rigid prop vertex shaders are then made from ours (src/flag.hlsl.h: the game's code
// instruction for instruction plus the cloth), and a cloth simulation runs on the GPU once a frame for the flags that
// were drawn. Without such a pack nothing of this exists in the game: no hook, no table, no shader.
//
// In the game (the same code in both builds; notes/flag.md):
// - Every vertex shader is made by fw_vs_create, which calls the create function fw_vs_make pushes for it: the 9-byte
//   thunk to the device's CreateVertexShader, (device, bytes, length, 0, &out). That pushed address is made ours.
// - Every vertex buffer the game binds was made by the vertex buffer class's create (D3D's buffer at +20h, the data it
//   was made with at +1Ch, its size at +8) and is let go by that class's release (its destructor's way too).
// - The context object keeps D3D's bound vertex shader at +10h and, per input slot, D3D's buffer, stride and offset at
//   +4Ch + 12 x slot; every DrawIndexedInstanced of the game goes through its method (gfx.h), with start instance 0.
// - The game's prop shaders (their bytecode as the game made them): the main view's binds its wind block at b2 (the
//   twin's at b1), the shadow one binds b0 only, so the shadow pass's cloth gets the wind lent.
//@ fw_vs_push    0x17A2C9B 0x11   push ebx; push esi; push <the shader thunk> (operand at +3); push edi; lea ecx,[esp+20h]; call fw_vs_create at +0xC
//@ fw_vs_create  0x1797D30 0x17B  thiscall (job; cache, create function, two more), ret 10h: the create function at +0x34 as (device [job+4], bytes, length, 0, &out)
//@ fw_vs_thunk   0x1799BE3 0x9    mov eax,[esp+4]; mov eax,[eax]; jmp [eax+30h]: the device's CreateVertexShader
//@ fw_vb_create  0x17A1820 0x85   thiscall, al = made: CreateBuffer (size [this+8], vertex buffer, data [this+1Ch] or none) into [this+20h]
//@ fw_vb_release 0x17A35C0 0x19   thiscall: Release of [this+20h], then 0 there
//@ fw_ctx_vs     0x179C4D0 0x58   the context object's set vertex shader: D3D's shader to [this+10h]
//@ fw_ctx_setvb  0x179B760 0xFD   its set vertex buffers: per slot D3D's buffer, stride, offset to [this+4Ch+12*slot]
#include "gfx.h"
#include "flag.hlsl.h"
#include "flag.bc.h"
#include "flag.sites.h"
#include <stdio.h>

int diag_mods_text(const wchar_t *dir, char *text, int cap);   // diag.c: the launcher's mod list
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
        _snwprintf(path, P, L"%ls\\data\\%ls", g_dir, name), path[P - 1] = 0;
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

// ---- what is known, and its lock: shaders and buffers may be made on another thread than the one that draws
static SRWLOCK g_lock = SRWLOCK_INIT;   // every change of the tables below; the mesh table's reads (shared)
static uint8_t *g_mem;                  // the tables, allocated when the fix goes in

// Our shader objects by address: the pointer with its kind in the low two bits. Read without the lock on every
// instanced draw (a word is written whole); a reference is held on each, so its address cannot pass to another object
// while it is listed. One only we hold any more (the game let it go) is let go and taken out (sweep), the words after it
// moved back; while that runs g_vs_ver is odd, and a reader that met a change reads again. (The table this replaces only
// marked let-go words and reused them on their own way: copies made and let go at new addresses filled it, on the 64-bit
// test's copies at copy 5,184 with 576 held; rewrite/enginefix64/notes/flag.md.)
enum { SHADERS = 4096, SWEEP = 64 };
static uintptr_t *g_vs;
static unsigned g_vs_used;
static volatile LONG g_vs_ver;
static unsigned vs_home(uintptr_t p) { return (unsigned)((p >> 4) * 0x9E3779B1u) >> 20; }
static int kind_of(const void *vs) {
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
static int keep_vs(ID3D11VertexShader *vs, int k) {   // under the lock; 0: no room (three quarters in use)
    uintptr_t p = (uintptr_t)vs;
    unsigned h = vs_home(p);
    if (p & 3 || g_vs_used >= SHADERS / 4 * 3) return 0;
    while (g_vs[h]) h = (h + 1) & (SHADERS - 1);
    ID3D11VertexShader_AddRef(vs);
    __atomic_store_n(&g_vs[h], p | (unsigned)k, __ATOMIC_RELEASE), g_vs_used++;
    return 1;
}
static void sweep(void) {   // under the lock: ours that only we still hold, let go and taken out
    __atomic_store_n(&g_vs_ver, g_vs_ver + 1, __ATOMIC_RELEASE), __atomic_thread_fence(__ATOMIC_SEQ_CST);   // odd: readers wait
    for (unsigned h = 0; h < SHADERS;) {
        IUnknown *u = (IUnknown *)(g_vs[h] & ~(uintptr_t)3);
        if (!u || (IUnknown_AddRef(u), IUnknown_Release(u) != 1)) { h++; continue; }
        IUnknown_Release(u), g_vs_used--;
        unsigned i = h, j = h;   // every later word whose home is not after i (in its run) moves back into the gap
        for (;;) {
            j = (j + 1) & (SHADERS - 1);
            if (!g_vs[j]) break;
            if (((vs_home(g_vs[j]) - i - 1) & (SHADERS - 1)) >= ((j - i) & (SHADERS - 1))) __atomic_store_n(&g_vs[i], g_vs[j], __ATOMIC_RELAXED), i = j;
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

// a vertex buffer the game made with this data: its marker vertices ("FwSimV01", then the six numbers) at any byte offset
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

// the game lets this buffer go: its address may be the next buffer's, which must not be taken for these meshes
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

// ---- the game's code, redirected
static HRESULT(WINAPI *g_thunk)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11VertexShader **);
static uint32_t(__thiscall *g_vb_make)(uint8_t *), (__thiscall *g_vb_free)(uint8_t *);
static void(__thiscall *g_draw)(uint8_t *, UINT, UINT, UINT, INT, UINT);

// The game's three prop shaders (hash and length of their bytecode, from the game: notes/flag.md) and ours for each.
static const struct { uint64_t hash; uint32_t len, ours_len; const unsigned char *ours; const char *name; } KIND[3] = {
    {0x55ca645c65c0fbe6ull, 4788, sizeof flag_main_vs, flag_main_vs, "main view"},
    {0xeb3006be08a96700ull, 2200, sizeof flag_shadow_vs, flag_shadow_vs, "shadow"},
    {0x0cae34c7869ca505ull, 4784, sizeof flag_twin_vs, flag_twin_vs, "main view twin"}};
static unsigned g_made[3];

static uint64_t fnv64(const uint8_t *p, SIZE_T n) {
    uint64_t h = 1469598103934665603ull;
    while (n--) h = (h ^ *p++) * 1099511628211ull;
    return h;
}
static HRESULT WINAPI make_vs(ID3D11Device *d, const void *bc, SIZE_T n, ID3D11ClassLinkage *l, ID3D11VertexShader **out) {
    int k = 0;
    while (k < 3 && (n != KIND[k].len || fnv64(bc, n) != KIND[k].hash)) k++;
    if (k == 3) return g_thunk(d, bc, n, l, out);
    HRESULT hr = g_thunk(d, KIND[k].ours, KIND[k].ours_len, l, out);
    if (FAILED(hr)) return say("flag wave: ours refused (0x%08lx) - the game's own", (unsigned long)hr), g_thunk(d, bc, n, l, out);
    AcquireSRWLockExclusive(&g_lock);
    unsigned nth = ++g_made[k];
    if (nth % SWEEP == 0) sweep();
    int kept = keep_vs(*out, k);
    ReleaseSRWLockExclusive(&g_lock);
    if (nth == 1) say("flag wave: %s shader created from ours", KIND[k].name);
    if (kept) return hr;
    // no room to know this copy by: the game's own, whose flags draw rigid (ours, unknown, would draw them without the cloth)
    static volatile LONG told;
    if (!InterlockedExchange(&told, 1)) say("flag wave: %s shader made from ours %u times - more than remembered; further copies are the game's own", KIND[k].name, nth);
    ID3D11VertexShader_Release(*out), *out = NULL;
    return g_thunk(d, bc, n, l, out);
}

static uint32_t __thiscall vb_make(uint8_t *vb) {
    uint32_t ok = g_vb_make(vb);
    if (ok & 0xFF) learn(*(void **)(vb + 0x20), *(const uint8_t **)(vb + 0x1C), *(uint32_t *)(vb + 8));
    return ok;
}
static uint32_t __thiscall vb_free(uint8_t *vb) {
    forget(*(void **)(vb + 0x20));
    return g_vb_free(vb);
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
    ID3D11Device *d = gfx_device();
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

// A draw with one of our shaders whose first buffer may hold a flag. A flag: the mesh starts where the draw reads
// (offset + base vertex x stride) and the instances come as 112-byte records. Around its draw the simulation's views are
// lent to t14 / t15 and, in the shadow pass, the game's wind block to b2 (the game binds it for the main view only);
// what was there goes back after it, so D3D holds what the game set.
static __attribute__((noinline)) void __thiscall flag_draw(uint8_t *ctx, UINT indices, UINT instances, UINT start, INT base, UINT v5) {
    int k = kind_of(*(void **)(ctx + 0x10));
    ID3D11DeviceContext *c = *(ID3D11DeviceContext **)(ctx + 8);
    ID3D11Buffer *inst = *(ID3D11Buffer **)(ctx + 0x58);
    float prm[6];
    if (!inst || *(UINT *)(ctx + 0x5C) != 112 || !is_flag(*(void **)(ctx + 0x4C), *(UINT *)(ctx + 0x54) + (UINT)base * *(UINT *)(ctx + 0x50), prm)) {
        g_draw(ctx, indices, instances, start, base, v5);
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
    if (views && k != 1) gather(c, inst, *(UINT *)(ctx + 0x60), instances, prm);   // the shadow pass takes no slots: the main view owns the cloth
    g_draw(ctx, indices, instances, start, base, v5);
    if (views) ID3D11DeviceContext_VSSetShaderResources(c, 14, 2, was), drop(&was[0]), drop(&was[1]);
    if (wind) ID3D11DeviceContext_VSSetConstantBuffers(c, 2, 1, &cb), drop(&cb);
}
// every DrawIndexedInstanced of the game: a draw with a shader that is not ours goes straight on (both ways are jumps)
static void __thiscall draw(uint8_t *ctx, UINT indices, UINT instances, UINT start, INT base, UINT v5) {
    if (kind_of(*(void **)(ctx + 0x10)) >= 0 && maybe(*(void **)(ctx + 0x4C))) flag_draw(ctx, indices, instances, start, base, v5);
    else g_draw(ctx, indices, instances, start, base, v5);
}

// the device goes (a mode change, exit): every D3D object of ours, and everything known about the old device's objects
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
    g_ready = 0, g_ng = 0, g_sim_at = g_wind_at = -1;
}

int flag_install(void) {
    char *mods = HeapAlloc(GetProcessHeap(), 0, 65536), who[160] = "";
    int sw = -1;
    if (mods) diag_mods_text(g_dir, mods, 65536), sw = pack_switch(mods, who), HeapFree(GetProcessHeap(), 0, mods);
    // the old DLL's wording without the add-on (heapfix.c), as most players' logs have it
    if (sw < 0) return say("flag wave not installed: no loaded pack carries the flag switch file (a flag pack does)"), 0;
    if (!sw) return say("flag wave not installed: a loaded pack's flag switch file says 0"), 0;
    uint8_t *push = site(&S_fw_vs_push), *thunk = site(&S_fw_vs_thunk), *make = site(&S_fw_vb_create), *free_ = site(&S_fw_vb_release);
    uint8_t *create = site(&S_fw_vs_create), *set_vs = site(&S_fw_ctx_vs), *set_vb = site(&S_fw_ctx_setvb);   // every one asked: each that differs is logged
    if (!push || !thunk || !make || !free_ || !create || !set_vs || !set_vb || !gfx_method(GFX_DRAW_INDEXED_INSTANCED))
        return say("flag wave not installed: the game's code is not the known one (details above)"), 0;
    enum { BYTES = SHADERS * sizeof *g_vs + MESHES * sizeof *g_mesh + BITS / 8 + FS_GATHER * 8 * sizeof(float) };
    if (!(g_mem = VirtualAlloc(NULL, BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) || !gfx_on_device_gone(gone))
        return say("flag wave not installed: no memory for its tables, or the renderer takes no more listeners"), 0;
    g_mesh = (struct mesh *)g_mem, g_vs = (uintptr_t *)(g_mesh + MESHES), g_bits = (uint32_t *)(g_vs + SHADERS), g_gp = (float *)(g_bits + BITS / 32);
    g_thunk = (void *)thunk;
    // each write leaves the game whole: a release looks only at what was learnt, buffers are learnt before any draw
    // looks, the draw is in before any shader is ours
    if (!(g_vb_free = detour(free_, vb_free, 6)) || !(g_vb_make = detour(make, vb_make, 5)))   // push esi; mov esi,ecx; mov edx,[esi+20h] / sub esp,24h; push esi; push edi
        return say("flag wave not installed: no room for its code"), 0;
    g_draw = gfx_wrap(GFX_DRAW_INDEXED_INSTANCED, draw);
    void *ours = (void *)make_vs;
    poke(push + 3, &ours, 4);
    say("flag wave on: %s carries " SWITCH_FILE " = 1; the game's prop shaders 55ca645c / 0cae34c7 (main view) and eb3006be (shadows) are made from ours", who);
    return 1;
}
