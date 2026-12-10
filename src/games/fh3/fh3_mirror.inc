/* ---------------------------------------------------------------- FH3 rear-view mirrors: bookkeeping
   Included by hooks.c, before fh3_mirror_dlaa.inc. FH3 shows rear-view mirrors only in cockpit view; the mirror
   meshes in the scene use pixel shader 46DBDD13 and sample the rear camera's image (rendered at 3x by
   fh3_rear_scale.inc). To find that image at the mirror draw, the resource behind each SRV descriptor and the SRV
   tables of each root signature are tracked. */

#define FHM_MASK 2 /* fh_mirror_draw: draw it again into the world mask (fh3_mirror_dlaa.inc) */

static int fhm_is_fh3(void) {
    const GameProfile *p = game_profile_active();
    return p && p->id && !strcmp(p->id, "fh3");
}
/* Descriptor/root-signature tracking must start before the profile is known (resources are created early). */
static int fhm_tracking(void) {
    if (!fh_engine()) return 0;
    const GameProfile *p = game_profile_active();
    return !p || (p->id && (!strcmp(p->id, "fh3") || !strcmp(p->id, "fh2")));
}
static int fhm_is_fh2(void) {
    const GameProfile *p = game_profile_active();
    return p && p->id && !strcmp(p->id, "fh2");
}
static int fhm_live(void) { return engine_state() == ENGINE_FH && (fhm_is_fh3() || fhm_is_fh2()); }
/* Rear-view mirror material: FH3 PS 46DBDD13, FH2 PS 79BBA6DB. */
static int fhm_mirror_ps(DWORD ps0) { return ps0 == 0x46dbdd13u || ps0 == 0x79bba6dbu; }

/* ---------------- SRV descriptor metadata (the resource behind each CBV/SRV/UAV descriptor) */
typedef struct {
    SIZE_T handle;
    ID3D12Resource *res; /* identity only: never dereferenced after creation */
    DXGI_FORMAT fmt;
} FhmDesc;
#define FHM_DESC_BITS 18u
#define FHM_DESC_CAP (1u << FHM_DESC_BITS)
#define FHM_DESC_PROBE 64
static FhmDesc fhm_desc[FHM_DESC_CAP];
static SRWLOCK fhm_desc_lock = SRWLOCK_INIT;

static UINT fhm_desc_hash(SIZE_T h) { return (UINT)(((UINT64)h * 0x9E3779B97F4A7C15ull) >> (64u - FHM_DESC_BITS)); }

static void fhm_desc_store(const FhmDesc *d) {
    if (!d->handle) return;
    UINT base = fhm_desc_hash(d->handle);
    AcquireSRWLockExclusive(&fhm_desc_lock);
    FhmDesc *slot = NULL;
    for (UINT i = 0; i < FHM_DESC_PROBE; ++i) {
        FhmDesc *e = &fhm_desc[(base + i) & (FHM_DESC_CAP - 1)];
        if (e->handle == d->handle || !e->handle) { slot = e; break; }
    }
    if (slot) *slot = *d;
    ReleaseSRWLockExclusive(&fhm_desc_lock);
}

static int fhm_desc_get(SIZE_T h, FhmDesc *out) {
    int ok = 0;
    UINT base = fhm_desc_hash(h);
    AcquireSRWLockShared(&fhm_desc_lock);
    for (UINT i = 0; i < FHM_DESC_PROBE; ++i) {
        const FhmDesc *e = &fhm_desc[(base + i) & (FHM_DESC_CAP - 1)];
        if (e->handle == h) { *out = *e; ok = 1; break; }
        if (!e->handle) break;
    }
    ReleaseSRWLockShared(&fhm_desc_lock);
    return ok;
}

static void fhm_desc_clear(SIZE_T h) {
    FhmDesc d;
    memset(&d, 0, sizeof(d));
    d.handle = h;
    fhm_desc_store(&d);
}

static void fhm_desc_copy(SIZE_T dst, SIZE_T src) {
    FhmDesc d;
    if (!fhm_desc_get(src, &d)) { fhm_desc_clear(dst); return; }
    d.handle = dst;
    fhm_desc_store(&d);
}

static void(STDMETHODCALLTYPE *real_CreateShaderResourceView)(ID3D12Device *, ID3D12Resource *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CreateConstantBufferView)(ID3D12Device *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CreateUnorderedAccessView)(ID3D12Device *, ID3D12Resource *, ID3D12Resource *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CopyDescriptors)(ID3D12Device *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, D3D12_DESCRIPTOR_HEAP_TYPE);
static void(STDMETHODCALLTYPE *real_CopyDescriptorsSimple)(ID3D12Device *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
static HRESULT(STDMETHODCALLTYPE *real_CreateRootSignature)(ID3D12Device *, UINT, const void *, SIZE_T, REFIID, void **);

static void STDMETHODCALLTYPE hook_CreateShaderResourceView(ID3D12Device *dev, ID3D12Resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_CreateShaderResourceView(dev, res, desc, h);
    if (!fhm_tracking()) return;
    FhmDesc d;
    memset(&d, 0, sizeof(d));
    d.handle = h.ptr;
    d.res = res;
    if (res) {
        D3D12_RESOURCE_DESC rd;
        res->lpVtbl->GetDesc(res, &rd);
        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            d.fmt = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : rd.Format;
        } else {
            d.res = NULL; /* buffers / 3D textures are not interesting here */
        }
    }
    fhm_desc_store(&d);
}

static void STDMETHODCALLTYPE hook_CreateConstantBufferView(ID3D12Device *dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
                                                            D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_CreateConstantBufferView(dev, desc, h);
    if (fhm_tracking()) fhm_desc_clear(h.ptr);
}

static void STDMETHODCALLTYPE hook_CreateUnorderedAccessView(ID3D12Device *dev, ID3D12Resource *res, ID3D12Resource *counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_CreateUnorderedAccessView(dev, res, counter, desc, h);
    if (fhm_tracking()) fhm_desc_clear(h.ptr);
}

static void STDMETHODCALLTYPE hook_CopyDescriptorsSimple(ID3D12Device *dev, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst,
        D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    real_CopyDescriptorsSimple(dev, count, dst, src, type);
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !fhm_tracking()) return;
    UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, type);
    for (UINT i = 0; i < count; ++i) fhm_desc_copy(dst.ptr + (SIZE_T)i * inc, src.ptr + (SIZE_T)i * inc);
}

static void STDMETHODCALLTYPE hook_CopyDescriptors(ID3D12Device *dev, UINT num_dst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst_starts,
        const UINT *dst_sizes, UINT num_src, const D3D12_CPU_DESCRIPTOR_HANDLE *src_starts, const UINT *src_sizes,
        D3D12_DESCRIPTOR_HEAP_TYPE type) {
    real_CopyDescriptors(dev, num_dst, dst_starts, dst_sizes, num_src, src_starts, src_sizes, type);
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !fhm_tracking() || !dst_starts || !src_starts) return;
    UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, type);
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < num_dst && si < num_src) {
        UINT dn = dst_sizes ? dst_sizes[di] : 1;
        UINT sn = src_sizes ? src_sizes[si] : 1;
        if (doff >= dn) { ++di; doff = 0; continue; }
        if (soff >= sn) { ++si; soff = 0; continue; }
        fhm_desc_copy(dst_starts[di].ptr + (SIZE_T)doff * inc, src_starts[si].ptr + (SIZE_T)soff * inc);
        ++doff;
        ++soff;
    }
}

/* ---------------- root signatures: which descriptors of each table are pixel-shader SRVs (register tN) */
typedef struct { UINT reg, count, offset; } FhmRange;
typedef struct {
    ID3D12RootSignature *rs;
    BYTE nranges[32];
    FhmRange r[32][4];
} FhmRootSig;
#define FHM_RS_CAP 1024
static FhmRootSig fhm_rs[FHM_RS_CAP];
static volatile LONG fhm_rs_n;
static SRWLOCK fhm_rs_lock = SRWLOCK_INIT;

static int fhm_rd32(const BYTE *base, SIZE_T size, SIZE_T off, UINT *v) {
    if (off + 4 > size) return 0;
    memcpy(v, base + off, 4);
    return 1;
}

static void fhm_rs_record(ID3D12RootSignature *rs, const void *blob, SIZE_T size) {
    const BYTE *b = (const BYTE *)blob, *c = b;
    SIZE_T cs = size;
    if (!b || size < 24) return;
    if (!memcmp(b, "DXBC", 4)) { /* container: find the RTS0 chunk */
        UINT nchunks = 0, off = 0, fourcc = 0, csize = 0;
        if (!fhm_rd32(b, size, 28, &nchunks)) return;
        c = NULL;
        for (UINT i = 0; i < nchunks && i < 32; ++i) {
            if (!fhm_rd32(b, size, 32 + 4 * i, &off) || !fhm_rd32(b, size, off, &fourcc) || !fhm_rd32(b, size, off + 4, &csize)) return;
            if (!memcmp(&fourcc, "RTS0", 4) && (SIZE_T)off + 8 + csize <= size) { c = b + off + 8; cs = csize; break; }
        }
        if (!c) return;
    }
    UINT ver = 0, np = 0, po = 0;
    if (!fhm_rd32(c, cs, 0, &ver) || !fhm_rd32(c, cs, 4, &np) || !fhm_rd32(c, cs, 8, &po)) return;
    FhmRootSig info;
    memset(&info, 0, sizeof(info));
    info.rs = rs;
    for (UINT p = 0; p < np && p < 32; ++p) {
        UINT type = 0, vis = 0, payload = 0;
        SIZE_T ph = (SIZE_T)po + 12 * p;
        if (!fhm_rd32(c, cs, ph, &type) || !fhm_rd32(c, cs, ph + 4, &vis) || !fhm_rd32(c, cs, ph + 8, &payload)) return;
        if (type != 0 /* table */ || (vis != 0 && vis != 5) /* ALL or PIXEL */) continue;
        UINT nr = 0, ro = 0;
        if (!fhm_rd32(c, cs, payload, &nr) || !fhm_rd32(c, cs, (SIZE_T)payload + 4, &ro)) return;
        UINT stride = ver >= 2 ? 24 : 20, running = 0;
        for (UINT k = 0; k < nr && k < 16; ++k) {
            SIZE_T r = (SIZE_T)ro + (SIZE_T)stride * k;
            UINT rtype = 0, num = 0, reg = 0, offset = 0;
            if (!fhm_rd32(c, cs, r, &rtype) || !fhm_rd32(c, cs, r + 4, &num) || !fhm_rd32(c, cs, r + 8, &reg) ||
                !fhm_rd32(c, cs, r + stride - 4, &offset)) return;
            if (offset == 0xFFFFFFFFu) offset = running;
            UINT n = num == 0xFFFFFFFFu ? 16 : num;
            running = offset + n;
            if (rtype != 0 /* SRV */ || info.nranges[p] >= 4) continue;
            info.r[p][info.nranges[p]].reg = reg;
            info.r[p][info.nranges[p]].count = n > 16 ? 16 : n;
            info.r[p][info.nranges[p]].offset = offset;
            ++info.nranges[p];
        }
    }
    AcquireSRWLockExclusive(&fhm_rs_lock);
    LONG n = fhm_rs_n, slot = -1;
    for (LONG i = 0; i < n; ++i) if (fhm_rs[i].rs == rs) { slot = i; break; }
    if (slot < 0 && n < FHM_RS_CAP) { slot = n; InterlockedExchange(&fhm_rs_n, n + 1); }
    if (slot >= 0) fhm_rs[slot] = info;
    ReleaseSRWLockExclusive(&fhm_rs_lock);
}

static int fhm_rs_get(ID3D12RootSignature *rs, FhmRootSig *out) {
    int ok = 0;
    if (!rs) return 0;
    AcquireSRWLockShared(&fhm_rs_lock);
    LONG n = fhm_rs_n;
    for (LONG i = 0; i < n; ++i) if (fhm_rs[i].rs == rs) { *out = fhm_rs[i]; ok = 1; break; }
    ReleaseSRWLockShared(&fhm_rs_lock);
    return ok;
}

static HRESULT STDMETHODCALLTYPE hook_CreateRootSignature(ID3D12Device *dev, UINT mask, const void *blob, SIZE_T size,
                                                          REFIID riid, void **out) {
    HRESULT hr = real_CreateRootSignature(dev, mask, blob, size, riid, out);
    if (SUCCEEDED(hr) && out && *out && fhm_tracking()) {
        ID3D12RootSignature *rs = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12RootSignature, (void **)&rs))) {
            fhm_rs_record(rs, blob, size);
            ID3D12RootSignature_Release(rs);
        }
    }
    return hr;
}

/* ---------------- mirror PSOs (pixel shader 46DBDD13) and their world-mask variants */
typedef struct {
    ID3D12PipelineState *volatile pso;
    ID3D12PipelineState *mask_pso;  /* variant that writes the world mask (fh3_mirror_dlaa.inc) */
    ID3D12PipelineState *color_pso; /* FH2: variant that draws the mirror colour unjittered, no depth test */
} FhmPso;
static ID3D12PipelineState *fhd_make_mask_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc);
static ID3D12PipelineState *fhd_make_color_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc);
static void fhd_latch_camera(const ListState *s, LONG64 frame);
static int fhd_mirror_draw(ID3D12GraphicsCommandList *cl, ListState *s, FhmPso *e, LONG64 frame);
#define FHM_PSO_CAP 64
static FhmPso fhm_pso[FHM_PSO_CAP];
static volatile LONG fhm_pso_n;
static SRWLOCK fhm_pso_lock = SRWLOCK_INIT;

static void fhm_pso_record(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, ID3D12PipelineState *pso) {
    if (!d || !pso || !fhm_tracking()) return;
    DWORD ps0 = 0;
    if (d->PS.pShaderBytecode && d->PS.BytecodeLength >= 20 && !memcmp(d->PS.pShaderBytecode, "DXBC", 4))
        memcpy(&ps0, (const BYTE *)d->PS.pShaderBytecode + 4, 4);
    if (!fhm_mirror_ps(ps0)) return;
    ID3D12PipelineState *mask = fhd_make_mask_pso(d);
    ID3D12PipelineState *color = fhr_is_fh2() ? fhd_make_color_pso(d) : NULL;
    AcquireSRWLockExclusive(&fhm_pso_lock);
    LONG n = fhm_pso_n, slot = -1;
    for (LONG i = 0; i < n; ++i) if (fhm_pso[i].pso == pso) { slot = i; break; }
    if (slot < 0 && n < FHM_PSO_CAP) {
        slot = n;
        fhm_pso[slot].mask_pso = mask;
        fhm_pso[slot].color_pso = color;
        MemoryBarrier();
        fhm_pso[slot].pso = pso;
        InterlockedExchange(&fhm_pso_n, n + 1);
    } else if (slot >= 0) {
        fhm_pso[slot].mask_pso = mask;
        fhm_pso[slot].color_pso = color;
    }
    ReleaseSRWLockExclusive(&fhm_pso_lock);
}

static FhmPso *fhm_pso_find(ID3D12PipelineState *pso) {
    if (!pso) return NULL;
    LONG n = fhm_pso_n;
    for (LONG i = 0; i < n; ++i) if (fhm_pso[i].pso == pso) return &fhm_pso[i];
    return NULL;
}

/* ---------------- descriptor tables of a draw: CPU address of a GPU descriptor handle */
typedef struct { ID3D12DescriptorHeap *heap; UINT64 gpu, span; SIZE_T cpu; UINT inc; } FhmHeap;
static FhmHeap fhm_heaps[4];
static SRWLOCK fhm_heap_lock = SRWLOCK_INIT;

static int fhm_cpu_for_gpu(const ListState *s, UINT64 gpu, SIZE_T *cpu, UINT *inc) {
    for (UINT i = 0; i < s->num_heaps; ++i) {
        ID3D12DescriptorHeap *heap = s->heaps[i];
        if (!heap) continue;
        FhmHeap h;
        int have = 0;
        AcquireSRWLockShared(&fhm_heap_lock);
        for (int k = 0; k < 4; ++k) if (fhm_heaps[k].heap == heap) { h = fhm_heaps[k]; have = 1; break; }
        ReleaseSRWLockShared(&fhm_heap_lock);
        if (!have || gpu < h.gpu || gpu >= h.gpu + h.span) {
            D3D12_DESCRIPTOR_HEAP_DESC hd;
            heap->lpVtbl->GetDesc(heap, &hd);
            if (hd.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
            D3D12_GPU_DESCRIPTOR_HANDLE gs;
            D3D12_CPU_DESCRIPTOR_HANDLE cs;
            heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(heap, &gs);
            heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &cs);
            h.heap = heap;
            h.gpu = gs.ptr;
            h.cpu = cs.ptr;
            h.inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_device, hd.Type);
            h.span = (UINT64)hd.NumDescriptors * h.inc;
            AcquireSRWLockExclusive(&fhm_heap_lock);
            static int next;
            int slot = -1;
            for (int k = 0; k < 4; ++k) if (fhm_heaps[k].heap == heap) { slot = k; break; }
            if (slot < 0) slot = next++ & 3;
            fhm_heaps[slot] = h;
            ReleaseSRWLockExclusive(&fhm_heap_lock);
        }
        if (gpu >= h.gpu && gpu < h.gpu + h.span && ((gpu - h.gpu) % h.inc) == 0) {
            *cpu = h.cpu + (SIZE_T)(gpu - h.gpu);
            *inc = h.inc;
            return 1;
        }
    }
    return 0;
}

/* ---------------- per draw (every draw that is not the MV pass or the resolve) */
static int fh_mirror_draw(ID3D12GraphicsCommandList *cl, ListState *s, int indexed, UINT count, UINT inst) {
    (void)inst;
    if (!s->pso || !s->num_rtv || !fhm_live()) return 0;
    LONG sw = fh_scene_w, sh = fh_scene_h;
    if (!sw) return 0;
    LONG64 frame = fh_frame;
    if (s->rear_geom) { /* rear camera scene */
        if (indexed && count >= 100) fhd_latch_camera(s, frame);
        return 0;
    }
    FhmPso *e = fhm_pso_find(s->pso);
    if (!e) return 0;
    const ViewEntry *rt = view_find(s->rtv[0].ptr);
    if (!rt || (LONG)rt->width != sw || (LONG)rt->height != sh) return 0;
    return fhd_mirror_draw(cl, s, e, frame);
}
