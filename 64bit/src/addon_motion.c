// Moving models in the motion vectors of the upscaling add-on. DLSS / FSR frame generation and upscaling need to know how
// each pixel moved since the last frame: the camera's part comes from depth (addon_helper.c); this part adds what moves on
// its own - soldiers, horses, campaign armies, swaying trees and grass - so they do not smear or leave ghosts. After the
// camera's vectors, the models the game drew this frame are drawn once more into the vector texture, with this frame's
// and the last frame's placement, depth test EQUAL against the game's own depth.
// 64-bit: rewrite/enginefix32/src/motion.c line for line (its notes/motion.md is this file's), with the 64-bit game's
// table (notes/addon.md 1): the record is at item +88h, the animation texture's index at +6Ch, the pose at +70h; three
// calls copy the records; the vertex shaders the loader may make from data.pack (SM 3.0 / 4.0 / 4.1 / 5.0 builds) are
// known by hash; the copies are redirected at the add-on's install, while no game code runs.
//
// In the game (as on 32-bit, the offsets above aside):
// - Soldiers, horses and campaign models are drawn instanced by vertex shaders that skin from an animation texture (VS
//   t0, its row length in VS cb2 at byte 8) and a 120-byte record per model in vertex buffer slot 1 (world rows in floats
//   0-11, the first bone's texel in float 12); camera block VS cb0 (576 bytes). The add-on names each input layout's
//   shader by the FNV-1a 64 of its bytecode. Ours (motion.bc.h) repeat their position math for both frames.
// - Every model's record is copied from its item into the mapped instance buffer by the game's memcpy (destination, item
//   + 88h, the fill's stride). Those calls go to fgm_copy, which notes the item per 120-byte slot.
// - Trees and grass sway by the game's wind code, a function of the time (camera block c26.x) and the wind block (VS
//   cb1, 32 bytes): redrawn at this frame's and the last frame's time, without history of their own.
// Items and poses are pooled (nothing in them stays with one model), so a model's last record is the last frame's model
// nearest to it (< 0.35 m, same bone count). Those lookups run on up to three threads of ours while the game renders on;
// each instance writes only its own index and reads only the last frame's tables, so the result is one thread's.
//@ copy_task   0x354CA10 0x5D   TBB_RIGID_WRITE_MASTER_LIST_INSTANCE_DATA<WEIGHTED_INSTANCE>'s task: memcpy(list + (i - base) * stride, item + 88h, stride) at +43h
//@ copy_fill   0x353F05E 0x2F   INSTANCE_DATA_STREAM<..WEIGHTED_INSTANCE>::fill_instance_data: memcpy(buffer + offset, item + 88h, stride) at +2Ah
//@ copy_fill2  0x353F1AE 0x2F   the same function's this-adjusting copy: memcpy at +2Ah
#include "addon.h"
#include <d3d11_1.h>
#include <emmintrin.h>
#include "base.h"
#include "../../32bit/src/motion.bc.h"
#include "addon_motion.sites.h"

enum { REC = 120,           // record bytes: slot 1's stride in the skinned layouts
       MAPS = 32,           // dynamic vertex buffers followed (after a battle 10 were not enough: AGENT_LOG 100)
       LAYOUTS = 512,       // hash slots for the game's layouts; half of them are used at most
       DRAWS = 2048,        // redraws a frame (a captured battle frame: 241 units + 91-151 wind)
       TEX = 16,            // animation textures (a 1212 battle used indexes up to 9)
       WORKERS = 3,         // lookup threads (more once differed under load, cause not found: AGENT_LOG 228)
       CHUNK = 256, CAP0 = 4096, CAP_MAX = 65536, BUCKETS = 65536, CLAIM_BITS = 17, CLAIM_MASK = (1 << CLAIM_BITS) - 1, RETIRED = 64 };
_Static_assert(CAP_MAX <= CLAIM_MASK && LAYOUTS == 512, "the claim's count holds a frame's instances; lay_hash gives 9 bits");
#define CULL_PX 0.125f      // what moves on its own less than this many render pixels is not redrawn (Rome 2: 0.93-1.23 -> 0.52 ms a pass)
#define CELL 0.5f
#define RADIUS 0.35f        // a model moves < 0.2 m a frame even in a charge; models in formation stand >= 0.6 m apart
static void rel(IUnknown **p) { if (*p) IUnknown_Release(*p), *p = NULL; }
#define REL(p) rel((IUnknown **)&(p))

static const GUID IID_dev1 = {0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}};   // ID3D11Device1
static const GUID IID_ctx1 = {0xbb2c6faa, 0xb5fb, 0x4082, {0x8e, 0x6b, 0x38, 0x8b, 0x8c, 0xfa, 0x90, 0xe1}};   // ID3D11DeviceContext1

static ID3D11Device *m_dev;
static ID3D11DeviceContext *m_ctx;
static ID3D11DeviceContext1 *m_ctx1;
static ID3DDeviceContextState *m_state;   // NULL: the device gives none (the 4K UI mod's: 0x80070057), the game's state is saved instead
static volatile int m_on, m_enabled = 1;
static int m_hooked;
static GAME_CALL void *(*m_memcpy)(void *, const void *, size_t);   // the game's memcpy (its PLT entry)
static volatile LONG m_frame = 1;
static ID3D11Buffer *m_cb, *m_cam[2], *m_wind, *m_prev_buf;   // the pass's block; copies of the game's camera (this frame, last) and wind blocks
static int m_cam_have[2], m_wind_have;
static void heap_free(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }

// ---- the game's input layouts of the shaders above, each with ours
enum { SKIN2 = 1, SKIN4, TREE_A, TREE_B, GRASS };
static const struct { const unsigned char *bc; unsigned n; } BC[5] = {
    {fgm_vs_skin2, sizeof fgm_vs_skin2}, {fgm_vs_skin4, sizeof fgm_vs_skin4}, {fgm_vs_tree_a, sizeof fgm_vs_tree_a},
    {fgm_vs_tree_b, sizeof fgm_vs_tree_b}, {fgm_vs_grass, sizeof fgm_vs_grass}};
static ID3D11VertexShader *m_vs[5];
static ID3D11PixelShader *m_ps;
typedef struct { void *game; ID3D11InputLayout *ours; int kind; } Layout;   // the game's is kept referenced: its address cannot come back as another's
static Layout *m_lay;
static LONG m_nlay;

static int kind_of(unsigned long long h) {
    // the 32-bit file's 12 (skinning SM 3.0 = 4.0 builds; trees and grass SM 3.0 / 4.1 / 5.0), then the SM 4.1 skinning
    // builds the loader may make (tests/addon_motion_test.c: ours give their clip positions bit for bit)
    static const unsigned long long hash[16] = {0xa51431ebf7d15a22ull, 0x4b23a601f0f7b19bull, 0x520dbe181fbd767aull, 0x3d52a1037cfa96abull,
                                                0xd9228831741dc68eull, 0x6cd77149cd64a265ull, 0x8b29150b6008e5dfull, 0x0099406c17c7aff8ull,
                                                0x25b8fe1fa9738fe2ull, 0xe8899e58144778f2ull, 0xc272bdade21308b2ull, 0x20bbbad818a85073ull,
                                                0xa4eaf1c7fa343592ull, 0xee6b5c452f3afd62ull, 0x50a453c23f7ccb27ull, 0xb2abf30c55179bedull};
    static const char kind[16] = {SKIN2, SKIN2, SKIN4, SKIN4, TREE_A, TREE_A, TREE_A, TREE_B, TREE_B, TREE_B, GRASS, GRASS, SKIN2, SKIN2, SKIN4, SKIN4};
    for (int i = 0; i < 16; i++)
        if (h == hash[i]) return kind[i];
    return 0;
}
static unsigned lay_hash(const void *p) { return ((unsigned)(uintptr_t)p >> 3) * 2654435761u >> 23; }
static Layout *lay_find(const void *g) {
    for (unsigned h = lay_hash(g), n = 0; n < LAYOUTS && m_lay[h].game; n++, h = (h + 1) % LAYOUTS)
        if (m_lay[h].game == g) return &m_lay[h];
    return NULL;
}

void fgm_layout_created(const void *layout, const D3D11_INPUT_ELEMENT_DESC *e, UINT n, unsigned long long hash) {
    int kind = kind_of(hash), rows = 0;
    if (!m_on || !kind || !layout || n > D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT - 4) return;
    D3D11_INPUT_ELEMENT_DESC el[D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];
    memcpy(el, e, n * sizeof *e);
    if (kind <= SKIN4) {   // the record as the lookups read it: TEXCOORD0..3 = its first 64 bytes, per instance in slot 1; slot 2 is ours
        for (UINT i = 0; i < n; i++)
            if (e[i].InputSlot == 2) rows = -9;
            else if (!_stricmp(e[i].SemanticName, "TEXCOORD") && e[i].SemanticIndex < 4)
                rows += e[i].InputSlot == 1 && e[i].AlignedByteOffset == 16 * e[i].SemanticIndex && e[i].Format == DXGI_FORMAT_R32G32B32A32_FLOAT &&
                        e[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA && e[i].InstanceDataStepRate == 1;
        static const char prev[] = "PREV";
        for (UINT k = 0; k < 4; k++) el[n + k] = (D3D11_INPUT_ELEMENT_DESC){prev, k, DXGI_FORMAT_R32G32B32A32_FLOAT, 2, 16 * k, D3D11_INPUT_PER_INSTANCE_DATA, 1};
    }
    ID3D11InputLayout *ours = NULL;
    if ((kind <= SKIN4 && rows != 4) ||
        FAILED(ID3D11Device_CreateInputLayout(m_dev, el, n + (kind <= SKIN4 ? 4 : 0), BC[kind - 1].bc, BC[kind - 1].n, &ours))) {
        say("motion pass: input layout for shader %016llx not created", hash);
        return;
    }
    if (m_nlay >= LAYOUTS / 2) {
        if (m_nlay++ == LAYOUTS / 2) say("motion pass: %d input layouts recorded - models loaded from now get the camera's motion only", LAYOUTS / 2);
        ID3D11InputLayout_Release(ours);
        return;
    }
    unsigned h = lay_hash(layout);
    while (m_lay[h].game) h = (h + 1) % LAYOUTS;
    ID3D11InputLayout_AddRef((ID3D11InputLayout *)layout);
    m_lay[h].ours = ours;
    m_lay[h].kind = kind;
    __atomic_store_n(&m_lay[h].game, (void *)layout, __ATOMIC_RELEASE);   // last: fgm_draw looks for it
    m_nlay++;
}

// ---- the dynamic vertex buffers the game maps, and per 120-byte slot of the instance buffers the item copied there.
// A slot counts only with its buffer's stamp, which changes at every WRITE_DISCARD map, when the entry takes another
// buffer, and at every frame end: so only records copied this frame into this fill are believed (6.4's crashes came from
// items of freed units in slots the game had not refilled). Tables are made only for buffers a skinned draw read.
typedef struct { const void *item; unsigned stamp; } Slot;
typedef struct { UINT n; Slot s[]; } Table;
typedef struct { ID3D11Resource *res; uint8_t *base; UINT size; Table *tab; unsigned stamp; int want; unsigned last; } Map;
static Map m_map[MAPS];
static unsigned m_stamp, m_clock;
static struct { Table *t; LONG frame; } m_retired[RETIRED];   // replaced tables, freed 4 frames later (a copy may still hold one)
static unsigned m_nretired;

static void retire(Table *t) {
    unsigned i = m_nretired++ % RETIRED;
    heap_free(m_retired[i].t);   // 64 replacements ago: no copy holds it
    m_retired[i].t = t;
    m_retired[i].frame = m_frame;
}

void fgm_mapped(ID3D11Resource *r, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE *mp) {
    D3D11_RESOURCE_DIMENSION dim;
    D3D11_BUFFER_DESC bd;
    if (!m_on || !r || !mp || !mp->pData) return;
    ID3D11Resource_GetType(r, &dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return;
    ID3D11Buffer_GetDesc((ID3D11Buffer *)r, &bd);
    if (!(bd.BindFlags & D3D11_BIND_VERTEX_BUFFER) || bd.Usage != D3D11_USAGE_DYNAMIC || bd.ByteWidth < (64u << 10)) return;   // instance buffers: >= 64 KB (AGENT_LOG 99)
    Map *e = NULL;
    for (int i = 0; i < MAPS && !e; i++)
        if (m_map[i].res == r) e = &m_map[i];
    if (!e) {   // a new buffer takes the entry mapped longest ago (empty ones first)
        e = &m_map[0];
        for (int i = 1; i < MAPS; i++)
            if (m_map[i].last < e->last) e = &m_map[i];
        __atomic_store_n(&e->base, NULL, __ATOMIC_RELEASE);   // the copy hook stops matching it before it changes
        e->res = r;
        e->want = 0;
        type = D3D11_MAP_WRITE_DISCARD;   // whatever its slots say is another buffer's
    }
    UINT n = bd.ByteWidth / REC + 1;
    if (e->tab && e->tab->n != n) retire(e->tab), e->tab = NULL;
    if (!e->tab && e->want && (e->tab = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Table) + n * sizeof(Slot)))) e->tab->n = n;
    if (type == D3D11_MAP_WRITE_DISCARD) e->stamp = ++m_stamp;
    e->size = bd.ByteWidth;
    e->last = ++m_clock;
    __atomic_store_n(&e->base, (uint8_t *)mp->pData, __ATOMIC_RELEASE);   // last: the copy hook looks for it
}

// In place of the game's memcpy call in its record copy, on any of its job threads (22,000-48,000 copies a frame, and
// two thirds of them not at a multiple of 120 from the buffer's start): only the slot is noted. The buffers are mapped
// before the copies and unmapped after them (notes 1), so no entry changes while copies run.
GAME_CALL static void *fgm_copy(void *dst, const void *src, size_t n) {
    void *r = m_memcpy(dst, src, n);
    if (n != REC || !m_on || !m_enabled) return r;
    for (int i = 0; i < MAPS; i++) {
        uint8_t *b = __atomic_load_n(&m_map[i].base, __ATOMIC_ACQUIRE);
        if (b && (uint8_t *)dst >= b && (uint8_t *)dst + REC <= b + m_map[i].size) {
            Table *t = m_map[i].tab;
            UINT k = (UINT)((uint8_t *)dst - b) / REC;   // records never overlap: one slot each
            if (t && k < t->n) t->s[k] = (Slot){(const uint8_t *)src - 0x88, m_map[i].stamp};
            break;
        }
    }
    return r;
}
// at the add-on's install (no game code runs): each call must still go to the game's memcpy, in the known code
int fgm_install(void) {
    static struct site *const at[3] = {&S_copy_task, &S_copy_fill, &S_copy_fill2};
    static const uint8_t off[3] = {0x43, 0x2A, 0x2A};
    uint8_t *c[3];
    if (m_hooked) return 1;
    for (int i = 0; i < 3; i++)
        if (!(c[i] = site(at[i]))) return say("motion pass: the game's record copies are not the known code - off"), 0;
    m_memcpy = call_target(c[0] + off[0]);
    for (int i = 0; i < 3; i++) call_to(c[i] + off[i], (void *)fgm_copy);
    return m_hooked = 1;
}

// ---- animation textures: at each frame end the ones in use are copied into one slice each of an array, the last
// frame's bones for the next frame's draws. The array has as many slices as the highest index in use needs.
static struct { ID3D11Resource *res, *bad; LONG used; } m_anim[TEX];
static D3D11_TEXTURE2D_DESC m_anim_desc;   // the first texture's: every other one must fit the same array
static ID3D11Texture2D *m_prev_anim;
static ID3D11ShaderResourceView *m_prev_srv;
static UINT m_slices;
static int m_slice_ok[TEX];                // the slice holds the last frame's bones: written at frame ends only, read by the lookups

static int anim_known(int tex, ID3D11ShaderResourceView *srv) {
    ID3D11Resource *r = NULL;
    ID3D11ShaderResourceView_GetResource(srv, &r);
    int ok = r == m_anim[tex].res;
    if (!ok && r != m_anim[tex].bad) {
        D3D11_RESOURCE_DIMENSION dim;
        D3D11_TEXTURE2D_DESC td = {0};
        ID3D11Resource_GetType(r, &dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) ID3D11Texture2D_GetDesc((ID3D11Texture2D *)r, &td);
        ok = td.Width && td.MipLevels == 1 && td.ArraySize == 1 && td.SampleDesc.Count == 1 &&
             (!m_anim_desc.Width || (td.Width == m_anim_desc.Width && td.Height == m_anim_desc.Height && td.Format == m_anim_desc.Format));
        say("motion pass: animation texture %d: %ux%u format %u%s", tex, td.Width, td.Height, td.Format,
            !ok ? " - does not fit the copies, not redrawn" : m_anim[tex].res ? " (replaced)" : "");
        ID3D11Resource **keep = ok ? &m_anim[tex].res : &m_anim[tex].bad;
        REL(*keep);
        *keep = r;
        r = NULL;
        if (ok && !m_anim_desc.Width) m_anim_desc = td;
    }
    REL(r);
    if (ok) m_anim[tex].used = m_frame;
    return ok;
}

static void anim_frame_end(void) {
    UINT need = 0;
    for (int t = 0; t < TEX; t++) {   // one no draw read for 120 frames is let go (a battle's 6.3 MB each, else copied on the campaign map too)
        if (m_anim[t].res && m_frame - m_anim[t].used > 120) REL(m_anim[t].res);
        if (m_anim[t].res) need = t + 1;
    }
    if (!need && m_anim_desc.Width) {   // none left: the copies go, and the next textures may have another size
        for (int t = 0; t < TEX; t++) REL(m_anim[t].bad);
        REL(m_prev_srv), REL(m_prev_anim);
        m_slices = 0;
        memset(&m_anim_desc, 0, sizeof m_anim_desc);
    }
    if (need > m_slices) {
        D3D11_TEXTURE2D_DESC td = m_anim_desc;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd = {td.Format, D3D11_SRV_DIMENSION_TEXTURE2DARRAY, {{0}}};
        ID3D11Texture2D *a = NULL;
        ID3D11ShaderResourceView *v = NULL;
        td.ArraySize = vd.Texture2DArray.ArraySize = need;
        td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_SHADER_RESOURCE, td.CPUAccessFlags = td.MiscFlags = 0;
        vd.Texture2DArray.MipLevels = 1;
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(m_dev, &td, NULL, &a)) && SUCCEEDED(ID3D11Device_CreateShaderResourceView(m_dev, (ID3D11Resource *)a, &vd, &v))) {
            REL(m_prev_srv);   // every slice in use is copied anew below
            REL(m_prev_anim);
            m_prev_anim = a, m_prev_srv = v, m_slices = need;
        } else {
            REL(a);
            say("motion pass: no memory for %u animation texture copies - models of the textures beyond get the camera's motion only", need);
        }
    }
    for (int t = 0; t < TEX; t++)
        if ((m_slice_ok[t] = m_anim[t].res && (UINT)t < m_slices && m_enabled))
            ID3D11DeviceContext_CopySubresourceRegion(m_ctx, (ID3D11Resource *)m_prev_anim, (UINT)t, 0, 0, 0, m_anim[t].res, 0, NULL);
}

// ---- history: this frame's models (written at the draws) and the last frame's, in a grid of 0.5 m cells
typedef struct { float rec[13]; int tex, bones, next; } Ent;   // world rows and bone base, animation texture, bone count, grid chain
_Static_assert(sizeof(Ent) == 64, "");
static Ent *m_ent[2];              // [frame & 1]: this frame's, the other the last frame's
static float (*m_prev)[16];        // each instance's previous record for the GPU: rows, bone base (-1: none), slice
static void *m_block;              // the three above, m_cap each
static UINT m_cap, m_nent, m_nprev, m_want;
static int *m_bucket;              // the last frame's grid: first entry per cell hash
static volatile LONG m_grid_frame;
static SRWLOCK m_grid_lock = SRWLOCK_INIT;

static unsigned cell_hash(int x, int y, int z) { return ((unsigned)x * 73856093u ^ (unsigned)y * 19349663u ^ (unsigned)z * 83492791u) & (BUCKETS - 1); }
static int cell(float v) { float q = v / CELL; int i = (int)q; return i - (q < (float)i); }   // floor, for |v| < 1e6
static void build_grid(LONG f) {
    Ent *e = m_ent[(f - 1) & 1];
    memset(m_bucket, 0xff, BUCKETS * sizeof *m_bucket);
    for (UINT k = 0; k < m_nprev; k++) {
        unsigned h = cell_hash(cell(e[k].rec[3]), cell(e[k].rec[7]), cell(e[k].rec[11]));
        e[k].next = m_bucket[h];
        m_bucket[h] = (int)k;
    }
    __atomic_store_n(&m_grid_frame, f, __ATOMIC_RELEASE);
}
static const Ent *nearest(LONG f, const Ent *c) {
    const Ent *e = m_ent[(f - 1) & 1], *best = NULL;
    float x = c->rec[3], y = c->rec[7], z = c->rec[11], bd = RADIUS * RADIUS;
    const float R = RADIUS + 0.001f;   // float rounding at a cell edge
    if (!(x > -1e6f && x < 1e6f && y > -1e6f && y < 1e6f && z > -1e6f && z < 1e6f)) return NULL;   // NaN or off any map
    int x1 = cell(x + R), y0 = cell(y - R), y1 = cell(y + R), z0 = cell(z - R), z1 = cell(z + R);
    // only the cells the sphere reaches (all 27 cost ~8 ms a frame at ~39,000 models), in a fixed order with strict <: equal
    // distances always pick alike; at most 16 entries a cell (piled or zeroed positions made it n^2: AGENT_LOG 108, 228)
    for (int cx = cell(x - R); cx <= x1; cx++)
        for (int cy = y0; cy <= y1; cy++)
            for (int cz = z0; cz <= z1; cz++)
                for (int k = m_bucket[cell_hash(cx, cy, cz)], n = 0; k >= 0 && n < 16; k = e[k].next, n++) {
                    if (e[k].bones != c->bones) continue;
                    float ax = e[k].rec[3] - x, ay = e[k].rec[7] - y, az = e[k].rec[11] - z, d = ax * ax + ay * ay + az * az;
                    if (d < bd) bd = d, best = &e[k];
                }
    return best;
}
static void lookup(LONG f, LONG from, LONG to) {
    unsigned csr = _mm_getcsr();
    _mm_setcsr(0x1F80);   // Windows' default rounding on every thread: the main thread (the game's) helps here
    if (__atomic_load_n(&m_grid_frame, __ATOMIC_ACQUIRE) != f) {   // the last frame's grid, once, before any lookup of this frame
        AcquireSRWLockExclusive(&m_grid_lock);
        if (m_grid_frame != f) build_grid(f);
        ReleaseSRWLockExclusive(&m_grid_lock);
    }
    for (LONG i = from; i < to; i++) {
        const Ent *c = &m_ent[f & 1][i], *h = nearest(f, c);
        float *out = m_prev[i];
        if (h && h->tex >= 0 && h->tex < TEX && m_slice_ok[h->tex]) memcpy(out, h->rec, 52), out[13] = (float)h->tex;
        else memcpy(out, c->rec, 52), out[12] = -1, out[13] = 0;   // none: bone base -1, the shader leaves it out (no ghost of itself)
        out[14] = out[15] = 0;
    }
    _mm_setcsr(csr);
}

// ---- the lookup threads. Instances are claimed in chunks by a swap on a word holding the claimed count and, above it,
// the queue's generation: the queue starts again at each frame end, and a claim read before that must not succeed after.
static HANDLE m_thread[WORKERS], m_wake[WORKERS];
static volatile LONG m_sleeping[WORKERS], m_quit, m_queued, m_done, m_claim;
static int m_workers;

static int chunk(void) {
    for (;;) {
        LONG c = __atomic_load_n(&m_claim, __ATOMIC_ACQUIRE), q = __atomic_load_n(&m_queued, __ATOMIC_ACQUIRE), from = c & CLAIM_MASK;
        if (from >= q) return 0;
        LONG to = q - from > CHUNK ? from + CHUNK : q;
        if (InterlockedCompareExchange(&m_claim, (c & ~CLAIM_MASK) | to, c) != c) continue;
        lookup(m_frame, from, to);   // the frame advances only while every claim is done
        InterlockedExchangeAdd(&m_done, to - from);
        return 1;
    }
}
static DWORD WINAPI worker(void *arg) {
    int k = (int)(uintptr_t)arg;
    for (;;) {
        while (chunk()) {}
        InterlockedExchange(&m_sleeping[k], 1);
        if (m_quit) return 0;
        if ((LONG)(m_claim & CLAIM_MASK) < m_queued) { InterlockedExchange(&m_sleeping[k], 0); continue; }   // queued meanwhile: no lost wake
        WaitForSingleObject(m_wake[k], INFINITE);
        InterlockedExchange(&m_sleeping[k], 0);
    }
}
static void wait_lookups(void) {   // the main thread helps with what is left
    for (int i = 0; __atomic_load_n(&m_done, __ATOMIC_ACQUIRE) != m_queued; i++)
        if (!chunk()) { if (i > 64) Sleep(0); else YieldProcessor(); }
}

// room for need models a frame (from CAP0, doubling up to CAP_MAX); only at a frame end or at the start (no lookups run)
static void grow(UINT need) {
    UINT cap = m_cap ? m_cap : CAP0;
    while (cap < need && cap < CAP_MAX) cap *= 2;
    if (cap == m_cap) return;
    D3D11_BUFFER_DESC bd = {cap * 64, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    ID3D11Buffer *b = NULL;
    Ent *e = VirtualAlloc(NULL, (size_t)cap * 3 * sizeof(Ent), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!e || FAILED(ID3D11Device_CreateBuffer(m_dev, &bd, NULL, &b))) {
        if (e) VirtualFree(e, 0, MEM_RELEASE);
        say("motion pass: no memory for %u models a frame - those beyond %u get the camera's motion only", cap, m_cap);
        return;
    }
    if (m_block) memcpy(e + (m_frame & 1) * cap, m_ent[m_frame & 1], m_nent * sizeof(Ent)), VirtualFree(m_block, 0, MEM_RELEASE);   // the next frame's history
    m_block = e, m_ent[0] = e, m_ent[1] = e + cap, m_prev = (float (*)[16])(e + 2 * cap), m_cap = cap;
    REL(m_prev_buf);
    m_prev_buf = b;
}

// ---- this frame's redraws
typedef struct {
    Layout *lay;
    ID3D11Buffer *vb[2], *ib, *cb;   // cb: the game's variant_animation_size block (skinned)
    ID3D11ShaderResourceView *anim;
    UINT st[2], of[2], ib_off, idx, inst, start_idx, start_inst, first;
    INT base_v;
    DXGI_FORMAT ib_fmt;
    Map *map;                        // vb[1]'s entry and its stamp when recorded (NULL: a buffer not followed)
    unsigned stamp;
} Draw;
static Draw *m_draw;
static UINT m_ndraw;
static int m_passed;                 // this frame's pass ran: later draws only go into the history

static void release_draws(void) {
    for (UINT i = 0; i < m_ndraw; i++) {
        Draw *d = &m_draw[i];
        REL(d->vb[0]), REL(d->vb[1]), REL(d->ib), REL(d->cb), REL(d->anim);
    }
    m_ndraw = 0;
}
// a byte copy of this frame's camera block (the first redrawn draw's) and wind block, as the game's shaders read them
static int block_copy(ID3D11DeviceContext *c, UINT slot, UINT bytes, ID3D11Buffer *to, int *have) {
    ID3D11Buffer *cb = NULL;
    D3D11_BUFFER_DESC bd = {0};
    if (*have) return 1;
    ID3D11DeviceContext_VSGetConstantBuffers(c, slot, 1, &cb);
    if (cb) ID3D11Buffer_GetDesc(cb, &bd);
    if (cb && (slot ? bd.ByteWidth >= bytes : bd.ByteWidth == bytes)) {
        D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
        ID3D11DeviceContext_CopySubresourceRegion(c, (ID3D11Resource *)to, 0, 0, 0, 0, (ID3D11Resource *)cb, 0, &box);
        *have = 1;
    }
    REL(cb);
    return *have;
}

void fgm_draw(ID3D11DeviceContext *c, UINT idx, UINT inst, UINT start_idx, INT base_v, UINT start_inst) {
    if (!m_on || !m_enabled || c != m_ctx || !inst) return;
    ID3D11InputLayout *il = NULL;
    ID3D11DeviceContext_IAGetInputLayout(c, &il);
    if (!il) return;
    ID3D11InputLayout_Release(il);   // the table holds one
    Layout *L = lay_find(il);
    if (!L || (L->kind > SKIN4 && (m_passed || m_ndraw >= DRAWS))) return;   // the wind needs no history: only redraws
    Draw d = {.lay = L, .idx = idx, .inst = inst, .start_idx = start_idx, .base_v = base_v, .start_inst = start_inst, .first = m_nent};
    ID3D11DeviceContext_IAGetVertexBuffers(c, 0, 2, d.vb, d.st, d.of);
    for (int i = 0; i < MAPS && d.vb[1]; i++)
        if (m_map[i].res == (ID3D11Resource *)d.vb[1]) d.map = &m_map[i], d.stamp = m_map[i].stamp;
    int ok = d.vb[0] && d.vb[1];
    if (L->kind > SKIN4) ok = ok && block_copy(c, 1, 32, m_wind, &m_wind_have);
    else {
        Map *m = d.map;
        Table *t = m ? m->tab : NULL;
        UINT off = d.of[1] + start_inst * REC, lim = t ? ((t->n - 1) * REC < m->size ? (t->n - 1) * REC : m->size) : 0;
        if (m && !t) m->want = 1;   // a table from its next map on
        ok = ok && t && d.st[1] == REC && off <= lim && inst <= (lim - off) / REC;
        const Slot *s = ok ? &t->s[off / REC] : NULL;
        for (UINT k = 0; ok && k < inst; k++) ok = s[k].item && s[k].stamp == m->stamp;   // every record copied this frame into this fill
        if (ok) ID3D11DeviceContext_VSGetShaderResources(c, 0, 1, &d.anim);
        int tex = ok ? *(const int *)((const uint8_t *)s[0].item + 0x6C) : -1;   // one texture a draw (t0): every instance's bones are in it
        ok = ok && d.anim && tex >= 0 && tex < TEX && anim_known(tex, d.anim);
        if (ok && m_nent + inst > m_cap) m_want += inst, ok = 0;
        if (ok) {
            Ent *e = m_ent[m_frame & 1] + m_nent;
            for (UINT k = 0; k < inst; k++) {   // copied now: the game may free its records before the lookups (a worker read a freed pose, 6.3.2)
                const uint8_t *item = s[k].item, *pose = *(const uint8_t *const *)(item + 0x70);
                memcpy(e[k].rec, item + 0x88, sizeof e[k].rec);
                e[k].tex = *(const int *)(item + 0x6C);
                e[k].bones = (uintptr_t)pose >= 0x10000 ? *(const int *)(pose + 4) : -1;   // a small number is no pose (6.4 crashes); the lowest 64 KB are never mapped
            }
            m_nent += inst;
            if (!m_passed && m_ndraw < DRAWS) ID3D11DeviceContext_VSGetConstantBuffers(c, 2, 1, &d.cb);
            ok = d.cb != NULL;
            d.of[1] = off, d.start_inst = 0;   // our draw starts at instance 0 of the record it reads, in both slots
        }
    }
    if (ok) ID3D11DeviceContext_IAGetIndexBuffer(c, &d.ib, &d.ib_fmt, &d.ib_off);
    if (ok && d.ib && block_copy(c, 0, 576, m_cam[0], &m_cam_have[0])) {
        m_draw[m_ndraw++] = d;
        if (L->kind <= SKIN4) {
            __atomic_store_n(&m_queued, (LONG)m_nent, __ATOMIC_RELEASE);
            for (int k = 0; k < m_workers; k++)
                if (m_sleeping[k]) SetEvent(m_wake[k]);
        }
        return;
    }
    REL(d.vb[0]), REL(d.vb[1]), REL(d.ib), REL(d.cb), REL(d.anim);
}

// ---- the pass, after the camera's vectors and before the HUD-less copy
static ID3D11RenderTargetView *m_rtv;
static ID3D11Resource *m_depth;
static ID3D11DepthStencilView *m_dsv;
static ID3D11DepthStencilState *m_dss;
static ID3D11RasterizerState *m_rs;
static LARGE_INTEGER m_last;

typedef struct {   // what the pass changes, when it cannot have a context state of its own
    ID3D11InputLayout *il; ID3D11Buffer *vb[3]; UINT st[3], of[3]; ID3D11Buffer *ib; DXGI_FORMAT ibf; UINT ibo; D3D11_PRIMITIVE_TOPOLOGY topo;
    ID3D11VertexShader *vs; ID3D11Buffer *vcb[4]; ID3D11ShaderResourceView *vsrv[2];
    ID3D11GeometryShader *gs; ID3D11HullShader *hs; ID3D11DomainShader *ds; ID3D11PixelShader *ps; ID3D11Buffer *pcb;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]; UINT nvp; ID3D11RasterizerState *rs;
    ID3D11RenderTargetView *rtv[8]; ID3D11DepthStencilView *dsv; ID3D11UnorderedAccessView *uav[8]; ID3D11DepthStencilState *dss; UINT sref;
    ID3D11BlendState *bs; FLOAT bf[4]; UINT mask;
} Saved;
static void save(ID3D11DeviceContext *c, Saved *g) {
    ID3D11DeviceContext_IAGetInputLayout(c, &g->il);
    ID3D11DeviceContext_IAGetVertexBuffers(c, 0, 3, g->vb, g->st, g->of);
    ID3D11DeviceContext_IAGetIndexBuffer(c, &g->ib, &g->ibf, &g->ibo);
    ID3D11DeviceContext_IAGetPrimitiveTopology(c, &g->topo);
    ID3D11DeviceContext_VSGetShader(c, &g->vs, NULL, NULL);
    ID3D11DeviceContext_VSGetConstantBuffers(c, 0, 4, g->vcb);
    ID3D11DeviceContext_VSGetShaderResources(c, 0, 2, g->vsrv);
    ID3D11DeviceContext_GSGetShader(c, &g->gs, NULL, NULL);
    ID3D11DeviceContext_HSGetShader(c, &g->hs, NULL, NULL);
    ID3D11DeviceContext_DSGetShader(c, &g->ds, NULL, NULL);
    ID3D11DeviceContext_PSGetShader(c, &g->ps, NULL, NULL);
    ID3D11DeviceContext_PSGetConstantBuffers(c, 0, 1, &g->pcb);
    g->nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11DeviceContext_RSGetViewports(c, &g->nvp, g->vp);
    ID3D11DeviceContext_RSGetState(c, &g->rs);
    ID3D11DeviceContext_OMGetRenderTargetsAndUnorderedAccessViews(c, 8, g->rtv, &g->dsv, 0, 8, g->uav);   // setting targets unbinds the UAVs
    ID3D11DeviceContext_OMGetDepthStencilState(c, &g->dss, &g->sref);
    ID3D11DeviceContext_OMGetBlendState(c, &g->bs, g->bf, &g->mask);
    ID3D11DeviceContext_GSSetShader(c, NULL, NULL, 0);
    ID3D11DeviceContext_HSSetShader(c, NULL, NULL, 0);
    ID3D11DeviceContext_DSSetShader(c, NULL, NULL, 0);
    ID3D11DeviceContext_OMSetBlendState(c, NULL, NULL, 0xffffffff);
}
static void restore(ID3D11DeviceContext *c, Saved *g) {
    ID3D11DeviceContext_IASetInputLayout(c, g->il);
    ID3D11DeviceContext_IASetVertexBuffers(c, 0, 3, g->vb, g->st, g->of);
    ID3D11DeviceContext_IASetIndexBuffer(c, g->ib, g->ibf, g->ibo);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, g->topo);
    ID3D11DeviceContext_VSSetShader(c, g->vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(c, 0, 4, g->vcb);
    ID3D11DeviceContext_VSSetShaderResources(c, 0, 2, g->vsrv);
    ID3D11DeviceContext_GSSetShader(c, g->gs, NULL, 0);
    ID3D11DeviceContext_HSSetShader(c, g->hs, NULL, 0);
    ID3D11DeviceContext_DSSetShader(c, g->ds, NULL, 0);
    ID3D11DeviceContext_PSSetShader(c, g->ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(c, 0, 1, &g->pcb);
    ID3D11DeviceContext_RSSetViewports(c, g->nvp, g->vp);
    ID3D11DeviceContext_RSSetState(c, g->rs);
    UINT nrtv = 8, first = 0, keep[8] = {(UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1};   // -1: counters as they are
    while (first < 8 && !g->uav[first]) first++;
    while (nrtv > first && !g->rtv[nrtv - 1]) nrtv--;   // UAVs take the slots after the targets
    if (first < 8) ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews(c, nrtv, g->rtv, g->dsv, first, 8 - first, g->uav + first, keep);
    else ID3D11DeviceContext_OMSetRenderTargets(c, 8, g->rtv, g->dsv);
    ID3D11DeviceContext_OMSetDepthStencilState(c, g->dss, g->sref);
    ID3D11DeviceContext_OMSetBlendState(c, g->bs, g->bf, g->mask);
    REL(g->il), REL(g->ib), REL(g->vs), REL(g->gs), REL(g->hs), REL(g->ds), REL(g->ps), REL(g->pcb), REL(g->rs), REL(g->dsv), REL(g->dss), REL(g->bs);
    for (int i = 0; i < 8; i++) REL(g->rtv[i]), REL(g->uav[i]);
    for (int i = 0; i < 4; i++) REL(g->vcb[i]);
    for (int i = 0; i < 3; i++) REL(g->vb[i]);
    REL(g->vsrv[0]), REL(g->vsrv[1]);
}

static int depth_view(ID3D11Resource *depth) {   // a read-only view of the game's depth buffer
    static const DXGI_FORMAT as[8][2] = {{DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT}, {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT},
                                         {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT}, {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
                                         {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT}, {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT},
                                         {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM}, {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D16_UNORM}};
    if (depth == m_depth) return m_dsv != NULL;
    REL(m_dsv);
    m_depth = depth;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    D3D11_TEXTURE2D_DESC td = {0};
    if (depth) ID3D11Resource_GetType(depth, &dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) ID3D11Texture2D_GetDesc((ID3D11Texture2D *)depth, &td);
    D3D11_DEPTH_STENCIL_VIEW_DESC dvd = {DXGI_FORMAT_UNKNOWN, D3D11_DSV_DIMENSION_TEXTURE2D, D3D11_DSV_READ_ONLY_DEPTH, {{0}}};
    for (int i = 0; i < 8; i++)
        if (td.Format == as[i][0]) dvd.Format = as[i][1], dvd.Flags |= i < 4 ? D3D11_DSV_READ_ONLY_STENCIL : 0;
    if (!dvd.Format || td.ArraySize != 1 || td.SampleDesc.Count != 1 || FAILED(ID3D11Device_CreateDepthStencilView(m_dev, depth, &dvd, &m_dsv)))
        say("motion pass: no depth view of the game's depth (format %u, %u samples) - not drawn", td.Format, td.SampleDesc.Count);
    return m_dsv != NULL;
}

int fgm_pass(ID3D11Resource *depth, float jx, float jy) {   // 1: models were drawn into the vectors
    if (!m_on) return 0;
    m_passed = 1;
    if (!m_ndraw || !m_enabled || !m_cam_have[1] || !depth_view(depth)) return 0;   // no last camera (the first frame, after a menu): the camera's vectors stay
    ID3D11DeviceContext *c = m_ctx;
    wait_lookups();
    D3D11_BOX box = {0, 0, 0, (UINT)m_queued * 64, 1, 1};
    if (m_queued) ID3D11DeviceContext_UpdateSubresource(c, (ID3D11Resource *)m_prev_buf, 0, &box, m_prev, 0, 0);
    LARGE_INTEGER now, hz;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&hz);
    float dt = m_last.QuadPart ? (float)(now.QuadPart - m_last.QuadPart) / (float)hz.QuadPart : 0.1f;   // the limbs' allowance: seconds since the last pass
    UINT rw = fgb_render_w(), rh = fgb_render_h();
    float k[4] = {(float)rw, (float)rh, dt < 0.1f ? dt : 0.1f, CULL_PX};
    m_last = now;
    ID3D11DeviceContext_UpdateSubresource(c, (ID3D11Resource *)m_cb, 0, NULL, k, 0, 0);
    Saved g;
    ID3DDeviceContextState *game = NULL;
    if (m_state) ID3D11DeviceContext1_SwapDeviceContextState(m_ctx1, m_state, &game);
    else save(c, &g);
    D3D11_VIEWPORT v = {jx, jy, (float)rw, (float)rh, 0, 1};
    ID3D11DeviceContext_RSSetViewports(c, 1, &v);
    ID3D11DeviceContext_RSSetState(c, m_rs);
    ID3D11DeviceContext_OMSetDepthStencilState(c, m_dss, 0);
    ID3D11DeviceContext_OMSetRenderTargets(c, 1, &m_rtv, m_dsv);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_PSSetShader(c, m_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(c, 0, 1, &m_cb);
    ID3D11ShaderResourceView *srv[2] = {NULL, m_prev_srv};
    int drawn = 0;
    for (int skin = 0; skin < 2; skin++) {   // the trees and grass first, then the models
        if (skin) fgb_fill_begin();   // the hole fill's "camera only" copy after the wind: vegetation is not spread like units (AGENT_LOG 183)
        for (UINT i = 0; i < m_ndraw; i++) {
            Draw *d = &m_draw[i];
            if ((d->lay->kind <= SKIN4) != skin) continue;
            if (d->map && (d->map->res != (ID3D11Resource *)d->vb[1] || d->map->stamp != d->stamp)) continue;   // refilled since: other records there
            ID3D11Buffer *vb[3] = {d->vb[0], d->vb[1], m_prev_buf}, *cb[4] = {m_cb, m_cam[0], m_cam[1], skin ? d->cb : m_wind};
            UINT st[3] = {d->st[0], d->st[1], 64}, of[3] = {d->of[0], d->of[1], d->first * 64};
            ID3D11DeviceContext_IASetInputLayout(c, d->lay->ours);
            ID3D11DeviceContext_IASetVertexBuffers(c, 0, 2 + skin, vb, st, of);
            ID3D11DeviceContext_IASetIndexBuffer(c, d->ib, d->ib_fmt, d->ib_off);
            ID3D11DeviceContext_VSSetShader(c, m_vs[d->lay->kind - 1], NULL, 0);
            ID3D11DeviceContext_VSSetConstantBuffers(c, 0, 4, cb);
            if (skin) srv[0] = d->anim, ID3D11DeviceContext_VSSetShaderResources(c, 0, 2, srv);
            ID3D11DeviceContext_DrawIndexedInstanced(c, d->idx, d->inst, d->start_idx, d->base_v, d->start_inst);
            drawn++;
        }
    }
    if (m_state) {
        ID3D11DeviceContext_ClearState(c);   // ours holds nothing of the game's between passes
        ID3D11DeviceContext1_SwapDeviceContextState(m_ctx1, game, NULL);
        REL(game);
    } else restore(c, &g);
    release_draws();
    return drawn > 0;
}

// ---- frame end (at the game's Present): this frame becomes the last one
void fgm_frame_end(void) {
    if (!m_on) return;
    wait_lookups();
    release_draws();
    m_nprev = m_nent;   // none this frame: the next one starts without history
    if (m_want) grow(m_nent + m_want);
    anim_frame_end();
    if (m_cam_have[0]) ID3D11DeviceContext_CopyResource(m_ctx, (ID3D11Resource *)m_cam[1], (ID3D11Resource *)m_cam[0]);
    m_cam_have[1] = m_cam_have[0];
    m_cam_have[0] = m_wind_have = m_passed = 0;
    for (int i = 0; i < MAPS; i++) m_map[i].stamp = ++m_stamp;   // records copied before now are another frame's
    for (int i = 0; i < RETIRED; i++)
        if (m_retired[i].t && m_retired[i].frame + 4 <= m_frame) heap_free(m_retired[i].t), m_retired[i].t = NULL;
    m_nent = m_want = 0;
    // the queue starts again, in this order: with nothing queued nobody claims; then the count goes back to 0 under a new generation
    __atomic_store_n(&m_queued, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&m_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&m_claim, (LONG)(((ULONG)m_claim & ~(ULONG)CLAIM_MASK) + (1u << CLAIM_BITS)), __ATOMIC_RELEASE);
    __atomic_store_n(&m_frame, m_frame + 1, __ATOMIC_RELEASE);
}

void fgm_set_enabled(int on) { m_enabled = on; }

// The bridge ends or the game's device goes: every D3D object of this file, its threads and tables (on the game's render
// thread, outside its instance fills; not from DllMain: it waits for the threads).
void fgm_release(void) {
    m_on = 0;
    m_quit = 1;
    for (int k = 0; k < m_workers; k++) SetEvent(m_wake[k]);
    if (m_workers) WaitForMultipleObjects(m_workers, m_thread, TRUE, 5000);
    for (int k = 0; k < m_workers; k++) CloseHandle(m_thread[k]), CloseHandle(m_wake[k]);
    m_workers = 0;
    m_quit = 0;
    if (m_draw) release_draws();
    for (int i = 0; m_lay && i < LAYOUTS; i++)
        if (m_lay[i].game) REL(m_lay[i].ours), REL(m_lay[i].game);
    for (int t = 0; t < TEX; t++) REL(m_anim[t].res), REL(m_anim[t].bad), m_slice_ok[t] = 0;
    REL(m_prev_srv), REL(m_prev_anim), REL(m_rtv), REL(m_dsv), REL(m_dss), REL(m_rs), REL(m_cb), REL(m_cam[0]), REL(m_cam[1]), REL(m_wind);
    REL(m_prev_buf), REL(m_ps), REL(m_state), REL(m_ctx1);
    for (int k = 0; k < 5; k++) REL(m_vs[k]);
    for (int i = 0; i < MAPS; i++) heap_free(m_map[i].tab);
    for (int i = 0; i < RETIRED; i++) heap_free(m_retired[i].t);
    if (m_block) VirtualFree(m_block, 0, MEM_RELEASE);
    heap_free(m_lay), heap_free(m_draw), heap_free(m_bucket);
    memset(m_map, 0, sizeof m_map), memset(m_retired, 0, sizeof m_retired), memset(&m_anim_desc, 0, sizeof m_anim_desc);
    m_lay = NULL, m_draw = NULL, m_bucket = NULL, m_block = NULL, m_depth = NULL, m_dev = NULL, m_ctx = NULL;
    m_nlay = 0, m_slices = 0, m_cap = m_nent = m_nprev = m_want = 0, m_cam_have[0] = m_cam_have[1] = m_wind_have = m_passed = 0;
    m_queued = m_done = 0, m_last.QuadPart = 0;
}

int fgm_init(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *vectors, UINT w, UINT h) {
    fgm_release();
    if (!dev || !ctx || !vectors || !m_hooked) return 0;
    m_dev = dev, m_ctx = ctx;
    const char *what = NULL;
    HRESULT hr = S_OK;
#define STEP(name, call) if (!what && FAILED(hr = (call))) what = name
    for (int k = 0; k < 5; k++) STEP("vertex shader", ID3D11Device_CreateVertexShader(dev, BC[k].bc, BC[k].n, NULL, &m_vs[k]));
    STEP("pixel shader", ID3D11Device_CreatePixelShader(dev, fgm_ps, sizeof fgm_ps, NULL, &m_ps));
    D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    STEP("constant buffer", ID3D11Device_CreateBuffer(dev, &bd, NULL, &m_cb));
    bd.ByteWidth = 32;
    STEP("wind copy", ID3D11Device_CreateBuffer(dev, &bd, NULL, &m_wind));
    bd.ByteWidth = 576;
    STEP("camera copy", ID3D11Device_CreateBuffer(dev, &bd, NULL, &m_cam[0]));
    STEP("camera copy", ID3D11Device_CreateBuffer(dev, &bd, NULL, &m_cam[1]));
    D3D11_RENDER_TARGET_VIEW_DESC rvd = {DXGI_FORMAT_R16G16_FLOAT, D3D11_RTV_DIMENSION_TEXTURE2D, {{0}}};
    STEP("motion vector render target view", ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)vectors, &rvd, &m_rtv));
    D3D11_DEPTH_STENCIL_DESC dsd = {TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_EQUAL, FALSE, 0, 0, {0}, {0}};
    STEP("depth state", ID3D11Device_CreateDepthStencilState(dev, &dsd, &m_dss));
    D3D11_RASTERIZER_DESC rsd = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
    STEP("rasterizer state", ID3D11Device_CreateRasterizerState(dev, &rsd, &m_rs));
#undef STEP
    if (!what) {
        HANDLE heap = GetProcessHeap();
        m_lay = HeapAlloc(heap, HEAP_ZERO_MEMORY, LAYOUTS * sizeof *m_lay);
        m_draw = HeapAlloc(heap, HEAP_ZERO_MEMORY, DRAWS * sizeof *m_draw);
        m_bucket = HeapAlloc(heap, 0, BUCKETS * sizeof *m_bucket);
        if (m_lay && m_draw && m_bucket) grow(CAP0);
        if (!m_cap) what = "memory", hr = E_OUTOFMEMORY;
    }
    if (what) {
        say("motion pass: %s failed (0x%08lx) - off", what, (unsigned long)hr);
        fgm_release();
        return 0;
    }
    ID3D11Device1 *d1 = NULL;
    D3D_FEATURE_LEVEL fl = ID3D11Device_GetFeatureLevel(dev);
    UINT one = ID3D11Device_GetCreationFlags(dev) & D3D11_CREATE_DEVICE_SINGLETHREADED ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
    if (FAILED(hr = ID3D11Device_QueryInterface(dev, &IID_dev1, (void **)&d1)) ||
        FAILED(hr = ID3D11Device1_CreateDeviceContextState(d1, one, &fl, 1, D3D11_SDK_VERSION, &IID_dev1, NULL, &m_state)) ||
        FAILED(hr = ID3D11DeviceContext_QueryInterface(ctx, &IID_ctx1, (void **)&m_ctx1))) {
        say("motion pass: no separate D3D11.1 context state (0x%08lx): saving / restoring the game's state instead", (unsigned long)hr);
        REL(m_state), REL(m_ctx1);
    }
    REL(d1);
    DWORD_PTR mine = 0, all = 0;
    int cpus = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &mine, &all);
    for (; mine; mine &= mine - 1) cpus++;
    for (int k = 0; k < WORKERS && k < cpus - 1; k++) {   // the main thread is one of the CPUs: it helps when it waits
        if (!(m_wake[k] = CreateEventW(NULL, FALSE, FALSE, NULL))) break;
        if (!(m_thread[k] = CreateThread(NULL, 64 << 10, worker, (void *)(uintptr_t)k, 0, NULL))) { CloseHandle(m_wake[k]); break; }
        m_workers++;
    }
    m_on = 1;
    say("motion pass on: animated models redrawn with their own motion, trees and grass with their wind (render %ux%u)", w, h);
    return 1;
}
