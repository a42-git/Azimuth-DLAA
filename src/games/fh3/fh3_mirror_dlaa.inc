/* ---------------------------------------------------------------- FH3 rear-view mirror DLAA
   Included by hooks.c after fh3_mirror.inc. Works on top of fh3_rear_scale.inc (rear camera rendered at 3x).
     1. Jitter: the rear camera's scene draws (scaled colour + scaled depth bound) get an 8-phase Halton sub-pixel
        offset (fhr_set_viewports -> fhd_rear_jitter), while the mirror DLAA is running.
     2. Camera: on the first rear scene draw of a frame, root 22 is latched (rows 0-3 view, rows 4-7 view-projection).
        Current and previous view-projection give a clip-to-clip reprojection matrix; the rear viewport maps it to
        the scaled target.
     3. At the first mirror draw of the frame (PS 46DBDD13) the rear image it samples is run through its own DLAA
        feature: camera motion vectors from the rear depth (compute pass), NGX (bridge export
        azngx_evaluate_rear_inline, own history), result copied back in place. The mirror meshes then sample it.
     4. World DLAA: every mirror draw is drawn a second time (game shaders, blend ZERO/ZERO, depth EQUAL, so only the
        visible mirror pixels) into a scene-size R8 target cleared to 1; a compute pass turns it into the mirror mask.
        The mask goes to the world DLAA as the "bias current colour" input, and right after the world evaluation the
        mirror pixels of its output are replaced by its input (composite), so the world DLAA never smears them.
   Camera motion only: cars moving behind you get the camera's motion, not their own. */

/* ---------------- rear camera */
static SRWLOCK fhd_cam_lock = SRWLOCK_INIT;
static float fhd_view[16], fhd_prev_view[16], fhd_vp[16], fhd_prev_vp[16];
static LONG64 fhd_view_frame = -1, fhd_prev_frame = -10;
static volatile LONG fhd_cam_bad;

static volatile LONG fhd_live;                /* mirror DLAA ran on the previous frame: jitter the rear camera */
static volatile LONG64 fhd_jit_frame = -1;    /* frame the jitter below was used for */
static float fhd_jit_x, fhd_jit_y;
static volatile LONG64 fhd_eval_frame = -1, fhd_last_ok_frame = -10;

static float fhd_halton(int i, int base) {
    float f = 1.0f, r = 0.0f;
    while (i > 0) { f /= (float)base; r += f * (float)(i % base); i /= base; }
    return r;
}

static int fhd_rear_jitter(float *x, float *y) {
    if (!fhd_live || !dlss_enabled()) return 0;
    LONG64 frame = fh_frame;
    int i = (int)(frame & 7) + 1;
    float jx = fhd_halton(i, 2) - 0.5f, jy = fhd_halton(i, 3) - 0.5f;
    if (fhd_jit_frame != frame) { fhd_jit_x = jx; fhd_jit_y = jy; fhd_jit_frame = frame; }
    *x = jx;
    *y = jy;
    return 1;
}

/* First rear scene geometry draw of a frame. Root 22 of the rear camera's draws: rows 0-3 the view (column-vector
   form, translation in the 4th column), then (FH3: rows 4-7) the absolute view-projection (clip = VP * x; its row 3
   is the view's row 2, i.e. w = view depth). The VP block is searched in rows 4-15 (the sign of the whole matrix does
   not matter for the reprojection). */
static void fhd_latch_camera(const ListState *s, LONG64 frame) {
    if (fhd_view_frame == frame || !(s->cbv_mask & (1ull << 22))) return;
    float m[64], v[16], vp[16];
    UINT rows = 16;
    memset(m, 0, sizeof(m));
    if (!fh_read_gpu(s->cbv[22], m, sizeof(m))) {
        rows = 8;
        if (!fh_read_gpu(s->cbv[22], m, 32 * sizeof(float))) return;
    }
    memcpy(v, m, sizeof(v));
    int layout = fh_view_layout(v), ok = 0, block = 0;
    if (layout == 2) {
        for (UINT k = 1; k < rows / 4 && !ok; ++k) {
            const float *c = m + 16 * k;
            int match = fh_finite16(c), neg_ok = 1;
            for (int j = 0; j < 4 && match; ++j) /* VP row 3 == +/- view row 2 */
                if (fabsf(c[12 + j] - v[8 + j]) > 1.0e-3f * fmaxf(1.0f, fabsf(v[8 + j]))) match = 0;
            for (int j = 0; j < 4 && !match && neg_ok && fh_finite16(c); ++j)
                if (fabsf(c[12 + j] + v[8 + j]) > 1.0e-3f * fmaxf(1.0f, fabsf(v[8 + j]))) neg_ok = 0;
            if ((match || (neg_ok && fh_finite16(c))) && fabsf(c[5]) > 0.05f) {
                memcpy(vp, c, sizeof(vp));
                ok = 1;
                block = (int)k;
            }
        }
    }
    if (!ok) {
        if (!InterlockedExchange(&fhd_cam_bad, 1)) {
            fh_log("FH mirror DLAA: rear camera constants not as expected (view layout %d); mirror DLAA waits", layout);
            for (UINT r = 0; r < rows; r += 4)
                fh_log("FH mirror DLAA: rear root 22 rows %u-%u [%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]",
                       r, r + 3, m[r * 4], m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3], m[r * 4 + 4], m[r * 4 + 5], m[r * 4 + 6], m[r * 4 + 7],
                       m[r * 4 + 8], m[r * 4 + 9], m[r * 4 + 10], m[r * 4 + 11], m[r * 4 + 12], m[r * 4 + 13], m[r * 4 + 14], m[r * 4 + 15]);
        }
        return;
    }
    static volatile LONG found_logged;
    if (!InterlockedExchange(&found_logged, 1))
        fh_log("FH mirror DLAA: rear camera found (root 22 view + view-projection at rows %d-%d, P00 %.4f P11 %.4f)", block * 4, block * 4 + 3,
                sqrtf(vp[0] * vp[0] + vp[1] * vp[1] + vp[2] * vp[2]), sqrtf(vp[4] * vp[4] + vp[5] * vp[5] + vp[6] * vp[6]));
    AcquireSRWLockExclusive(&fhd_cam_lock);
    if (fhd_view_frame >= 0) {
        memcpy(fhd_prev_view, fhd_view, sizeof(v));
        memcpy(fhd_prev_vp, fhd_vp, sizeof(vp));
        fhd_prev_frame = fhd_view_frame;
    }
    memcpy(fhd_view, v, sizeof(v));
    memcpy(fhd_vp, vp, sizeof(vp));
    fhd_view_frame = frame;
    ReleaseSRWLockExclusive(&fhd_cam_lock);
}

static void fhd_mul(const double *a, const double *b, double *out) {
    double t[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            t[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
    memcpy(out, t, sizeof(t));
}

static int fhd_inverse(const double *in, double *out) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) a[r][c] = in[r * 4 + c];
        for (int c = 0; c < 4; ++c) a[r][4 + c] = r == c ? 1.0 : 0.0;
    }
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1.0e-14) return 0;
        if (p != c) for (int k = 0; k < 8; ++k) { double t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
        double inv = 1.0 / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= inv;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            double f = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) out[r * 4 + c] = a[r][4 + c];
    return 1;
}

/* prev_clip = R * cur_clip (column vectors). Returns 0 without a valid previous frame; *cut = big camera jump. */
static int fhd_reprojection(LONG64 frame, float *R, int *cut) {
    float v[16], pv[16], vp[16], pvp[16];
    LONG64 vf, pf;
    AcquireSRWLockShared(&fhd_cam_lock);
    memcpy(v, fhd_view, sizeof(v));
    memcpy(pv, fhd_prev_view, sizeof(pv));
    memcpy(vp, fhd_vp, sizeof(vp));
    memcpy(pvp, fhd_prev_vp, sizeof(pvp));
    vf = fhd_view_frame;
    pf = fhd_prev_frame;
    ReleaseSRWLockShared(&fhd_cam_lock);
    if (vf != frame || pf < 0) return 0;
    *cut = pf != vf - 1;
    /* Camera positions (-R^T t), not the view's translation column: that one swings by metres for tiny rotations far
       from the world origin, which made every turn at speed look like a camera cut (history reset). */
    float dt = 0.0f, dr = 0.0f;
    for (int i = 0; i < 3; ++i) {
        float a = -(v[i] * v[3] + v[4 + i] * v[7] + v[8 + i] * v[11]), b = -(pv[i] * pv[3] + pv[4 + i] * pv[7] + pv[8 + i] * pv[11]);
        dt += (a - b) * (a - b);
    }
    dt = sqrtf(dt);
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) dr = fmaxf(dr, fabsf(v[r * 4 + c] - pv[r * 4 + c]));
    if (dt > 10.0f || dr > 0.35f) *cut = 1; /* 10 m or ~20 degrees in one frame */
    double C[16], Cp[16], Ci[16], Rd[16];
    for (int i = 0; i < 16; ++i) { C[i] = vp[i]; Cp[i] = pvp[i]; }
    if (!fhd_inverse(C, Ci)) return 0;
    fhd_mul(Cp, Ci, Rd);
    for (int i = 0; i < 16; ++i) R[i] = (float)Rd[i];
    return fh_finite16(R);
}

/* ---------------- GPU objects: rear MV compute pass, world mask */
/* Composite descriptor tables, one per (scene colour, output) pair: descriptors are never rewritten while a frame
   that uses them may still be in flight (the scene colour can alternate between resources). */
#define FHD_COMP_TABLES 8
#define FHD_COMP_BASE 7
#define FHD_COMP_DESCS 4 /* src, mask, mirror colour (SRV), world output (UAV) */
#define FHD_HEAP_SIZE (FHD_COMP_BASE + FHD_COMP_DESCS * FHD_COMP_TABLES)

/* Root constants: r0-r3 reprojection rows, sz = target size, vp = rear camera viewport (x, y, w, h). */
#define FHD_CS_CONSTANTS 24
static const char FHD_MV_CS[] =
    "Texture2D<float> dep : register(t0);\n"
    "RWTexture2D<float2> mv : register(u0);\n"
    "cbuffer C : register(b0) { float4 r0; float4 r1; float4 r2; float4 r3; float4 sz; float4 vp; };\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "    if (id.x >= (uint)sz.x || id.y >= (uint)sz.y) return;\n"
    "    float2 n = (float2(id.xy) + 0.5 - vp.xy) / vp.zw;\n"
    "    if (any(n < 0.0) || any(n > 1.0)) { mv[id.xy] = float2(0, 0); return; }\n"
    "    float d = dep.Load(int3(id.xy, 0));\n"
    "    float4 c = float4(n.x * 2.0 - 1.0, 1.0 - n.y * 2.0, d, 1.0);\n"
    "    float4 p = float4(dot(r0, c), dot(r1, c), dot(r2, c), dot(r3, c));\n"
    "    float2 prev = abs(p.w) > 1e-7 ? p.xy / p.w : c.xy;\n"
    "    float2 m = prev - c.xy;\n"
    "    if (!(abs(m.x) < 4.0 && abs(m.y) < 4.0)) m = float2(0, 0);\n"
    "    mv[id.xy] = float2(m.x * 0.5 * vp.z / sz.x, -m.y * 0.5 * vp.w / sz.y);\n"
    "}\n";
/* World mask: the mirror draws write 0 into a target cleared to 1; this turns that into 1 = mirror pixel. */
static const char FHD_MASK_CS[] =
    "Texture2D<float> raw : register(t0);\n"
    "RWTexture2D<float> mk : register(u0);\n"
    "cbuffer C : register(b0) { float4 r0; float4 r1; float4 r2; float4 r3; float4 sz; float4 vp; };\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "    if (id.x >= (uint)sz.x || id.y >= (uint)sz.y) return;\n"
    "    mk[id.xy] = raw.Load(int3(id.xy, 0)) < 0.5 ? 1.0 : 0.0;\n"
    "}\n";

static ID3D12RootSignature *fhd_cs_rs;
static ID3D12PipelineState *fhd_cs_pso, *fhd_mask_cs_pso;
static ID3D12DescriptorHeap *fhd_srv_heap;   /* shader visible: 0 depth SRV, 1 MV UAV, 2 raw mask SRV, 3 mask UAV, 4-6 unused,
                                                 7.. composite tables (scene colour SRV, mask SRV, output UAV) */
static UINT fhd_srv_inc;
static ID3D12Resource *fhd_mv, *fhd_srv_for_depth, *fhd_uav_for_mv;
static UINT fhd_mv_w, fhd_mv_h;
static volatile LONG fhd_gpu_failed;
static SRWLOCK fhd_gpu_lock = SRWLOCK_INIT;

static int fhd_ensure_cs(void) {
    if (fhd_cs_pso) return 1;
    if (fhd_gpu_failed || !g_device) return 0;
    PFN_SerializeRS ser = (PFN_SerializeRS)(void *)GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature");
    D3D12_DESCRIPTOR_RANGE ranges[2];
    memset(ranges, 0, sizeof(ranges));
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER rp[2];
    memset(rp, 0, sizeof(rp));
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 2;
    rp[0].DescriptorTable.pDescriptorRanges = ranges;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.Num32BitValues = FHD_CS_CONSTANTS;
    D3D12_ROOT_SIGNATURE_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.NumParameters = 2;
    rd.pParameters = rp;
    ID3DBlob *blob = NULL, *err = NULL, *cs = NULL, *mcs = NULL;
    int ok = 0;
    if (ser && SUCCEEDED(ser(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) && blob &&
        SUCCEEDED(ID3D12Device_CreateRootSignature(g_device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                                   &IID_ID3D12RootSignature, (void **)&fhd_cs_rs)) &&
        (cs = compile(FHD_MV_CS, "main", "cs_5_0")) != NULL && (mcs = compile(FHD_MASK_CS, "main", "cs_5_0")) != NULL) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
        memset(&pd, 0, sizeof(pd));
        pd.pRootSignature = fhd_cs_rs;
        pd.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(cs);
        pd.CS.BytecodeLength = ID3D10Blob_GetBufferSize(cs);
        D3D12_DESCRIPTOR_HEAP_DESC hd;
        memset(&hd, 0, sizeof(hd));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = FHD_HEAP_SIZE;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        D3D12_COMPUTE_PIPELINE_STATE_DESC md = pd;
        md.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(mcs);
        md.CS.BytecodeLength = ID3D10Blob_GetBufferSize(mcs);
        ok = SUCCEEDED(ID3D12Device_CreateComputePipelineState(g_device, &pd, &IID_ID3D12PipelineState, (void **)&fhd_cs_pso)) &&
             SUCCEEDED(ID3D12Device_CreateComputePipelineState(g_device, &md, &IID_ID3D12PipelineState, (void **)&fhd_mask_cs_pso)) &&
             SUCCEEDED(ID3D12Device_CreateDescriptorHeap(g_device, &hd, &IID_ID3D12DescriptorHeap, (void **)&fhd_srv_heap));
        fhd_srv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (blob) ID3D10Blob_Release(blob);
    if (err) ID3D10Blob_Release(err);
    if (cs) ID3D10Blob_Release(cs);
    if (mcs) ID3D10Blob_Release(mcs);
    if (!ok) {
        fhd_cs_pso = NULL;
        InterlockedExchange(&fhd_gpu_failed, 1);
        log_msg("FH mirror DLAA: compute passes could not be created; mirror DLAA and world mask off");
        return 0;
    }
    fh_log("FH mirror DLAA: compute passes ready");
    return 1;
}

static DXGI_FORMAT fhd_depth_srv_format(ID3D12Resource *depth) {
    int i = fhr_index(depth);
    DXGI_FORMAT f = i >= 0 ? fhr_fmt[i] : DXGI_FORMAT_UNKNOWN;
    switch (f) {
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

/* MV texture and descriptors for this depth/size. Descriptors are rewritten only when the resources change. */
static int fhd_ensure_mv(ID3D12Resource *depth, UINT w, UINT h) {
    if (!fhd_ensure_cs()) return 0;
    if (!fhd_mv || fhd_mv_w != w || fhd_mv_h != h) {
        D3D12_HEAP_PROPERTIES hp;
        memset(&hp, 0, sizeof(hp));
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd;
        memset(&rd, 0, sizeof(rd));
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource *mv = NULL; /* an old one may be in flight: leaked (size changes are rare) */
        if (FAILED(ID3D12Device_CreateCommittedResource(g_device, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                        NULL, &IID_ID3D12Resource, (void **)&mv)) || !mv) {
            InterlockedExchange(&fhd_gpu_failed, 1);
            log_msg("FH mirror DLAA: motion-vector texture %ux%u failed", w, h);
            return 0;
        }
        ID3D12Resource_SetName(mv, L"AzimuthDLAA Mirror MotionVectors");
        fhd_mv = mv;
        fhd_mv_w = w;
        fhd_mv_h = h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpu_handle(fhd_srv_heap, 0, fhd_srv_inc);
    if (fhd_srv_for_depth != depth) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd;
        memset(&sd, 0, sizeof(sd));
        sd.Format = fhd_depth_srv_format(depth);
        if (sd.Format == DXGI_FORMAT_UNKNOWN) {
            InterlockedExchange(&fhd_gpu_failed, 1);
            log_msg("FH mirror DLAA: rear depth format %d not supported", (int)fhr_fmt[fhr_index(depth) >= 0 ? fhr_index(depth) : 0]);
            return 0;
        }
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        ID3D12Device_CreateShaderResourceView(g_device, depth, &sd, cpu);
        fhd_srv_for_depth = depth;
    }
    if (fhd_uav_for_mv != fhd_mv) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
        memset(&ud, 0, sizeof(ud));
        ud.Format = DXGI_FORMAT_R16G16_FLOAT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        cpu.ptr += fhd_srv_inc;
        ID3D12Device_CreateUnorderedAccessView(g_device, fhd_mv, NULL, &ud, cpu);
        fhd_uav_for_mv = fhd_mv;
    }
    return 1;
}

/* World mask. fhd_mask_raw: scene-size R8 render target, cleared to 1; the mirror draws are drawn again into it with
   blend ZERO/ZERO (writes 0 whatever the game's shader outputs) and depth EQUAL (only where the mirror is the
   visible surface). Before the world DLAA a compute pass turns it into fhd_mask (R8, 1 = mirror pixel). */
static ID3D12Resource *fhd_mask_raw, *fhd_mask, *fhd_mirror_buf; /* fhd_mirror_buf: FH2 only */
static const FLOAT fhd_zero[4] = {0, 0, 0, 0};
static UINT fhd_mask_w, fhd_mask_h;
static ID3D12DescriptorHeap *fhd_mask_rtv_heap;
static volatile LONG fhd_mask_written, fhd_mask_failed;
static int fhd_mirror_buf_used; /* the colour buffer was drawn this frame */

static ID3D12PipelineState *fhd_make_variant(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, int color) {
    if (!g_device || !desc) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = *desc; /* the game's shaders: signatures match */
    memset(&d.BlendState, 0, sizeof(d.BlendState));
    d.BlendState.RenderTarget[0].BlendEnable = color ? FALSE : TRUE;
    d.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.DepthStencilState.DepthEnable = color ? FALSE : TRUE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL; /* only where this mirror draw is the visible surface */
    d.DepthStencilState.StencilEnable = FALSE;
    if (color) d.DSVFormat = DXGI_FORMAT_UNKNOWN; /* colour variant: no depth buffer at all */
    d.StreamOutput.pSODeclaration = NULL;
    d.StreamOutput.NumEntries = 0;
    d.StreamOutput.pBufferStrides = NULL;
    d.StreamOutput.NumStrides = 0;
    d.StreamOutput.RasterizedStream = 0;
    d.CachedPSO.pCachedBlob = NULL;
    d.CachedPSO.CachedBlobSizeInBytes = 0;
    ID3D12PipelineState *pso = NULL;
    HRESULT hr = E_FAIL;
    /* 1: one R8 target. 2 (if 1 is refused): the game's target count, R8 in slot 0, other slots unbound at draw time. */
    for (int attempt = 0; attempt < 2 && !pso; ++attempt) {
        if (attempt == 1 && desc->NumRenderTargets <= 1) break;
        d.NumRenderTargets = attempt == 0 ? 1 : desc->NumRenderTargets;
        for (int i = 0; i < 8; ++i) d.RTVFormats[i] = attempt == 0 || i >= (int)d.NumRenderTargets ? DXGI_FORMAT_UNKNOWN : desc->RTVFormats[i];
        d.RTVFormats[0] = color ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R8_UNORM;
        d.BlendState.IndependentBlendEnable = attempt == 1;
        for (int i = 1; i < 8; ++i) {
            memset(&d.BlendState.RenderTarget[i], 0, sizeof(d.BlendState.RenderTarget[i]));
            d.BlendState.RenderTarget[i].LogicOp = D3D12_LOGIC_OP_NOOP;
        }
        hr = real_CreateGraphicsPipelineState(g_device, &d, &IID_ID3D12PipelineState, (void **)&pso);
        if (FAILED(hr)) pso = NULL;
    }
    if (!pso) log_msg("FH mirror DLAA: %s variant for a mirror PSO failed (0x%08lx)", color ? "colour" : "world mask", hr);
    fh_log("FH mirror DLAA: %s variant for a mirror PSO %s (0x%08lx; game targets %u fmt %d, dsv %d, samples %u)",
            color ? "colour" : "world mask", pso ? "ready" : "FAILED", hr, desc->NumRenderTargets, (int)desc->RTVFormats[0], (int)desc->DSVFormat, desc->SampleDesc.Count);
    return pso;
}

static ID3D12PipelineState *fhd_make_mask_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc) { return fhd_make_variant(desc, 0); }
static ID3D12PipelineState *fhd_make_color_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc) { return fhd_make_variant(desc, 1); }

static ID3D12Resource *fhd_make_tex(DXGI_FORMAT fmt, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, const FLOAT *clear,
                                    const wchar_t *name) {
    D3D12_HEAP_PROPERTIES hp;
    memset(&hp, 0, sizeof(hp));
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Flags = flags;
    D3D12_CLEAR_VALUE cv;
    memset(&cv, 0, sizeof(cv));
    cv.Format = rd.Format;
    if (clear) memcpy(cv.Color, clear, sizeof(cv.Color));
    ID3D12Resource *t = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(g_device, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, clear ? &cv : NULL,
                                                    &IID_ID3D12Resource, (void **)&t)))
        return NULL;
    if (t) ID3D12Resource_SetName(t, name);
    return t;
}

static const FLOAT fhd_one[4] = {1, 1, 1, 1};
static void fhd_world_post(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, ID3D12Resource *out, unsigned w, unsigned h, float jx, float jy);

/* Under fhd_gpu_lock. Returns 2 for fresh resources (raw target needs its first clear). */
static int fhd_ensure_mask(UINT w, UINT h) {
    if (fhd_mask && fhd_mask_w == w && fhd_mask_h == h) return 1;
    if (fhd_mask_failed || !g_device || !fhd_ensure_cs()) return 0;
    if (!fhd_mask_rtv_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd;
        memset(&hd, 0, sizeof(hd));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 2;
        if (FAILED(ID3D12Device_CreateDescriptorHeap(g_device, &hd, &IID_ID3D12DescriptorHeap, (void **)&fhd_mask_rtv_heap))) {
            InterlockedExchange(&fhd_mask_failed, 1);
            return 0;
        }
    }
    /* old ones may be in flight: leaked (size changes are rare) */
    ID3D12Resource *raw = fhd_make_tex(DXGI_FORMAT_R8_UNORM, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, fhd_one,
                                       L"AzimuthDLAA Mirror Mask Raw");
    ID3D12Resource *m = fhd_make_tex(DXGI_FORMAT_R8_UNORM, w, h, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL,
                                     L"AzimuthDLAA Mirror Mask");
    ID3D12Resource *mb = NULL;
    if (fhr_is_fh2()) /* unjittered mirror colour, R11G11B10 like the scene; 0 = not covered */
        mb = fhd_make_tex(DXGI_FORMAT_R11G11B10_FLOAT, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET,
                          fhd_zero, L"AzimuthDLAA Mirror Colour");
    if (!raw || !m) {
        InterlockedExchange(&fhd_mask_failed, 1);
        log_msg("FH mirror DLAA: world mask %ux%u failed", w, h);
        return 0;
    }
    ID3D12Device_CreateRenderTargetView(g_device, raw, NULL, cpu_handle(fhd_mask_rtv_heap, 0, 0));
    D3D12_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Format = DXGI_FORMAT_R8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView(g_device, raw, &sd, cpu_handle(fhd_srv_heap, 2, fhd_srv_inc));
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
    memset(&ud, 0, sizeof(ud));
    ud.Format = DXGI_FORMAT_R8_UNORM;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ID3D12Device_CreateUnorderedAccessView(g_device, m, NULL, &ud, cpu_handle(fhd_srv_heap, 3, fhd_srv_inc));
    if (mb) ID3D12Device_CreateRenderTargetView(g_device, mb, NULL, cpu_handle(fhd_mask_rtv_heap, 1, rtv_inc));
    dlss_set_post_eval(fhd_world_post);
    fhd_mirror_buf = mb;
    fhd_mask_raw = raw;
    fhd_mask = m;
    fhd_mask_w = w;
    fhd_mask_h = h;
    InterlockedExchange(&fhd_mask_written, 0);
    fh_log("FH mirror DLAA: world mask %ux%u ready", w, h);
    return 2;
}

/* After a mirror draw: the same draw again, into the raw mask, with the game's vertex/index buffers still bound. */
static void fhd_mask_replay(ID3D12GraphicsCommandList *cl, ListState *s, int indexed, UINT count, UINT inst, UINT start,
                            INT base_vertex, UINT start_inst) {
    FhmPso *e = fhm_pso_find(s->pso);
    if (!e || !e->mask_pso || !s->num_rtv || !s->has_dsv || !dlss_enabled()) return;
    const ViewEntry *rt = view_find(s->rtv[0].ptr);
    if (!rt) return;
    AcquireSRWLockExclusive(&fhd_gpu_lock);
    int m = fhd_ensure_mask(rt->width, rt->height);
    if (!m) { ReleaseSRWLockExclusive(&fhd_gpu_lock); return; }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_handle(fhd_mask_rtv_heap, 0, 0);
    if (m == 2) {
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl, rtv, fhd_one, 0, NULL);
        if (fhd_mirror_buf) ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_handle(fhd_mask_rtv_heap, 1, rtv_inc), fhd_zero, 0, NULL);
    }
    real_SetPipelineState(cl, e->mask_pso);
    real_OMSetRenderTargets(cl, 1, &rtv, FALSE, &s->dsv);
    if (indexed) real_DrawIndexedInstanced(cl, count, inst, start, base_vertex, start_inst);
    else real_DrawInstanced(cl, count, inst, start, start_inst);
    if (fhd_mirror_buf && e->color_pso && s->num_vp) {
        /* FH2: the same draw once more, without the world jitter and without depth, into the mirror colour buffer. The
           mask (jittered, depth tested) decides later which of these pixels are visible. */
        D3D12_CPU_DESCRIPTOR_HANDLE crtv = cpu_handle(fhd_mask_rtv_heap, 1, rtv_inc);
        real_SetPipelineState(cl, e->color_pso);
        real_OMSetRenderTargets(cl, 1, &crtv, FALSE, NULL);
        real_RSSetViewports(cl, s->num_vp, s->vp);
        if (indexed) real_DrawIndexedInstanced(cl, count, inst, start, base_vertex, start_inst);
        else real_DrawInstanced(cl, count, inst, start, start_inst);
        apply_viewports(cl, s);
        fhd_mirror_buf_used = 1;
    }
    real_SetPipelineState(cl, s->pso);
    real_OMSetRenderTargets(cl, s->num_rtv, s->rtv, s->rtv_single, s->has_dsv ? &s->dsv : NULL);
    InterlockedExchange(&fhd_mask_written, 1);
    ReleaseSRWLockExclusive(&fhd_gpu_lock);
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 3) fh_log("FH mirror DLAA: mirror draw copied into the world mask (indexed %d count %u)", indexed, count);
}

/* Composite: the bias mask alone does not stop the world DLAA from smearing the mirror surface, so right after the
   world evaluation the mirror pixels of its output are replaced by the scene colour it was given (the mirrors with
   their own DLAA image). Compute only, on the world DLAA output before it is copied back (dlss_set_post_eval).
   The mirrors keep the world jitter: the game's depth pre-pass is jittered, an unjittered mirror draw fails its
   depth test. */
static const char FHD_COMP_CS[] =
    "Texture2D<float4> src : register(t0);\n"
    "Texture2D<float> mk : register(t1);\n"
    "Texture2D<float4> mir : register(t2);\n"
    "RWTexture2D<float4> dst : register(u0);\n"
    "cbuffer C : register(b0) { uint2 sz; float2 jit; uint direct; };\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "    if (id.x >= sz.x || id.y >= sz.y) return;\n"
    "    if (mk.Load(int3(id.xy, 0)) < 0.5) return;\n"
    "    if (direct != 0) {\n"
    "        float4 m = mir.Load(int3(id.xy, 0));\n"
    "        if (any(m.rgb != 0.0)) { dst[id.xy] = m; return; }\n"
    "    }\n"
    "    int2 maxp = int2(sz) - 1;\n"
    "    float2 t = float2(id.xy) + jit;\n"
    "    int2 nearest = clamp(int2(floor(t + 0.5)), int2(0, 0), maxp);\n"
    "    if (all(jit == 0.0) || mk.Load(int3(nearest, 0)) < 0.5) { dst[id.xy] = src.Load(int3(id.xy, 0)); return; }\n"
    "    float2 f = frac(t);\n"
    "    int2 p0 = clamp(int2(floor(t)), int2(0, 0), maxp), p1 = clamp(p0 + 1, int2(0, 0), maxp);\n"
    "    float4 a = lerp(src.Load(int3(p0, 0)), src.Load(int3(int2(p1.x, p0.y), 0)), f.x);\n"
    "    float4 b = lerp(src.Load(int3(int2(p0.x, p1.y), 0)), src.Load(int3(p1, 0)), f.x);\n"
    "    dst[id.xy] = lerp(a, b, f.y);\n"
    "}\n";
static ID3D12RootSignature *fhd_comp_rs;
static ID3D12PipelineState *fhd_comp_pso;
static struct { ID3D12Resource *src, *dst, *mask, *mir; } fhd_comp_tab[FHD_COMP_TABLES];
static UINT fhd_comp_next;
static volatile LONG fhd_comp_failed;
static int fhd_comp_ready; /* this world run: mask built, composite in fhd_world_post */

static int fhd_ensure_comp(void) {
    if (fhd_comp_pso) return 1;
    if (fhd_comp_failed) return 0;
    PFN_SerializeRS ser = (PFN_SerializeRS)(void *)GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature");
    D3D12_DESCRIPTOR_RANGE r[2];
    memset(r, 0, sizeof(r));
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r[0].NumDescriptors = 3;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    r[1].NumDescriptors = 1;
    r[1].OffsetInDescriptorsFromTableStart = 3;
    D3D12_ROOT_PARAMETER rp[2];
    memset(rp, 0, sizeof(rp));
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 2;
    rp[0].DescriptorTable.pDescriptorRanges = r;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.Num32BitValues = 5;
    D3D12_ROOT_SIGNATURE_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.NumParameters = 2;
    rd.pParameters = rp;
    ID3DBlob *blob = NULL, *err = NULL, *cs = NULL;
    if (ser && SUCCEEDED(ser(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) && blob &&
        SUCCEEDED(ID3D12Device_CreateRootSignature(g_device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                                   &IID_ID3D12RootSignature, (void **)&fhd_comp_rs)) &&
        (cs = compile(FHD_COMP_CS, "main", "cs_5_0")) != NULL) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
        memset(&pd, 0, sizeof(pd));
        pd.pRootSignature = fhd_comp_rs;
        pd.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(cs);
        pd.CS.BytecodeLength = ID3D10Blob_GetBufferSize(cs);
        if (FAILED(ID3D12Device_CreateComputePipelineState(g_device, &pd, &IID_ID3D12PipelineState, (void **)&fhd_comp_pso))) fhd_comp_pso = NULL;
    }
    if (blob) ID3D10Blob_Release(blob);
    if (err) ID3D10Blob_Release(err);
    if (cs) ID3D10Blob_Release(cs);
    if (!fhd_comp_pso) {
        InterlockedExchange(&fhd_comp_failed, 1);
        log_msg("FH mirror DLAA: mirror composite could not be created; world DLAA keeps smearing the mirrors");
        return 0;
    }
    fh_log("FH mirror DLAA: mirror composite ready");
    return 1;
}

/* dlss_set_post_eval callback (world DLAA, after the evaluation). */
static void fhd_world_post(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, ID3D12Resource *out, unsigned w, unsigned h, float jx, float jy) {
    if (!fhd_comp_ready || w != fhd_mask_w || h != fhd_mask_h) return;
    AcquireSRWLockExclusive(&fhd_gpu_lock);
    if (fhd_ensure_comp()) {
        UINT t = 0;
        while (t < FHD_COMP_TABLES && !(fhd_comp_tab[t].src == color && fhd_comp_tab[t].dst == out && fhd_comp_tab[t].mask == fhd_mask && fhd_comp_tab[t].mir == fhd_mirror_buf)) ++t;
        if (t == FHD_COMP_TABLES) {
            t = fhd_comp_next++ % FHD_COMP_TABLES;
            UINT base = FHD_COMP_BASE + FHD_COMP_DESCS * t;
            D3D12_RESOURCE_DESC cd;
            color->lpVtbl->GetDesc(color, &cd);
            D3D12_SHADER_RESOURCE_VIEW_DESC sd;
            memset(&sd, 0, sizeof(sd));
            sd.Format = cd.Format;
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            ID3D12Device_CreateShaderResourceView(g_device, color, &sd, cpu_handle(fhd_srv_heap, base, fhd_srv_inc));
            sd.Format = DXGI_FORMAT_R8_UNORM;
            ID3D12Device_CreateShaderResourceView(g_device, fhd_mask, &sd, cpu_handle(fhd_srv_heap, base + 1, fhd_srv_inc));
            sd.Format = DXGI_FORMAT_R11G11B10_FLOAT;
            ID3D12Device_CreateShaderResourceView(g_device, fhd_mirror_buf ? fhd_mirror_buf : color, &sd, cpu_handle(fhd_srv_heap, base + 2, fhd_srv_inc));
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
            memset(&ud, 0, sizeof(ud));
            ud.Format = DXGI_FORMAT_R11G11B10_FLOAT; /* dlss.c output texture */
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            ID3D12Device_CreateUnorderedAccessView(g_device, out, NULL, &ud, cpu_handle(fhd_srv_heap, base + 3, fhd_srv_inc));
            fhd_comp_tab[t].src = color;
            fhd_comp_tab[t].dst = out;
            fhd_comp_tab[t].mask = fhd_mask;
            fhd_comp_tab[t].mir = fhd_mirror_buf;
        }
        D3D12_RESOURCE_BARRIER b;
        memset(&b, 0, sizeof(b));
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = out; /* after NGX's writes */
        cl->lpVtbl->ResourceBarrier(cl, 1, &b);
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        fhd_srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(fhd_srv_heap, &gpu);
        gpu.ptr += (UINT64)(FHD_COMP_BASE + FHD_COMP_DESCS * t) * fhd_srv_inc;
        /* FH2: the mirror pixels of the scene colour were rendered with the world jitter, which moves the mirror image
           by a sub-pixel every frame (visible shaking at rest). They are read back at the jittered position, which
           puts them where the true image is. FH3 is left as it was. */
        float j[2] = {0.0f, 0.0f};
        if (fhr_is_fh2()) { j[0] = jx; j[1] = jy; }
        UINT k[5] = {w, h, 0, 0, fhd_mirror_buf_used ? 1u : 0u};
        memcpy(k + 2, j, sizeof(j));
        real_SetDescriptorHeaps(cl, 1, &fhd_srv_heap);
        real_SetComputeRootSignature(cl, fhd_comp_rs);
        real_SetPipelineState(cl, fhd_comp_pso);
        cl->lpVtbl->SetComputeRootDescriptorTable(cl, 0, gpu);
        cl->lpVtbl->SetComputeRoot32BitConstants(cl, 1, 5, k, 0);
        cl->lpVtbl->Dispatch(cl, (w + 7) / 8, (h + 7) / 8, 1);
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 2) fh_log("FH mirror DLAA: mirror pixels put back over the world DLAA output");
    }
    ReleaseSRWLockExclusive(&fhd_gpu_lock);
}

/* World DLAA (run_dlss): build the mask and hand it over as the bias-current-colour input (and to the composite).
   The compute state set here is replaced by dlss_run and restored by restore_after_dlss. */
static ID3D12Resource *fhd_mask_begin(ID3D12GraphicsCommandList *cl) {
    fhd_comp_ready = 0;
    if (!fhd_mask || !fhd_mask_written) return NULL;
    if ((LONG)fhd_mask_w != fh_scene_w || (LONG)fhd_mask_h != fh_scene_h) { /* not used: start over */
        AcquireSRWLockExclusive(&fhd_gpu_lock);
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_handle(fhd_mask_rtv_heap, 0, 0), fhd_one, 0, NULL);
        if (fhd_mirror_buf) ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_handle(fhd_mask_rtv_heap, 1, rtv_inc), fhd_zero, 0, NULL);
        fhd_mirror_buf_used = 0;
        InterlockedExchange(&fhd_mask_written, 0);
        ReleaseSRWLockExclusive(&fhd_gpu_lock);
        return NULL;
    }
    const D3D12_RESOURCE_STATES rd = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    AcquireSRWLockExclusive(&fhd_gpu_lock);
    hooks_transition(cl, fhd_mask_raw, D3D12_RESOURCE_STATE_RENDER_TARGET, rd);
    if (fhd_mirror_buf) hooks_transition(cl, fhd_mirror_buf, D3D12_RESOURCE_STATE_RENDER_TARGET, rd);
    UINT k[FHD_CS_CONSTANTS];
    memset(k, 0, sizeof(k));
    float sz[4] = {(float)fhd_mask_w, (float)fhd_mask_h, 0, 0};
    memcpy(k + 16, sz, sizeof(sz));
    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
    fhd_srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(fhd_srv_heap, &gpu);
    gpu.ptr += 2ull * fhd_srv_inc;
    real_SetDescriptorHeaps(cl, 1, &fhd_srv_heap);
    real_SetComputeRootSignature(cl, fhd_cs_rs);
    real_SetPipelineState(cl, fhd_mask_cs_pso);
    cl->lpVtbl->SetComputeRootDescriptorTable(cl, 0, gpu);
    cl->lpVtbl->SetComputeRoot32BitConstants(cl, 1, FHD_CS_CONSTANTS, k, 0);
    cl->lpVtbl->Dispatch(cl, (fhd_mask_w + 7) / 8, (fhd_mask_h + 7) / 8, 1);
    hooks_transition(cl, fhd_mask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, rd);
    fhd_comp_ready = 1;
    ID3D12Resource *m = fhd_mask;
    ReleaseSRWLockExclusive(&fhd_gpu_lock);
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 2) fh_log("FH mirror DLAA: world mask handed to the world DLAA");
    return m;
}

static void fhd_mask_end(ID3D12GraphicsCommandList *cl, ID3D12Resource *used) {
    fhd_comp_ready = 0;
    if (!used) return;
    const D3D12_RESOURCE_STATES rd = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    AcquireSRWLockExclusive(&fhd_gpu_lock);
    hooks_transition(cl, used, rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    hooks_transition(cl, fhd_mask_raw, rd, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_handle(fhd_mask_rtv_heap, 0, 0), fhd_one, 0, NULL);
    if (fhd_mirror_buf) {
        hooks_transition(cl, fhd_mirror_buf, rd, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_handle(fhd_mask_rtv_heap, 1, rtv_inc), fhd_zero, 0, NULL);
    }
    fhd_mirror_buf_used = 0;
    InterlockedExchange(&fhd_mask_written, 0);
    ReleaseSRWLockExclusive(&fhd_gpu_lock);
}

/* ---------------- the mirror DLAA itself, at the first mirror draw of the frame */
static void fhd_run(ID3D12GraphicsCommandList *cl, ListState *s, LONG64 frame) {
    if (InterlockedExchange64(&fhd_eval_frame, frame) == frame) return;
    int ran = 0;
    ID3D12Resource *color = NULL, *depth = fhr_scene_depth;
    /* The rear image this mirror draw samples (a scaled R11G11B10 texture). */
    FhmRootSig rs;
    int have_rs = fhm_rs_get(s->graphics_rs, &rs);
    for (UINT p = 0; p < 32 && !color && have_rs; ++p) {
        if (!(s->tables_mask & (1u << p))) continue;
        SIZE_T base;
        UINT inc;
        if (!fhm_cpu_for_gpu(s, s->tables[p].ptr, &base, &inc)) continue;
        for (UINT r = 0; r < rs.nranges[p] && !color; ++r)
            for (UINT k = 0; k < rs.r[p][r].count; ++k) {
                FhmDesc d;
                if (fhm_desc_get(base + (SIZE_T)(rs.r[p][r].offset + k) * inc, &d) && d.res && fhr_is_scaled(d.res) &&
                    d.fmt == DXGI_FORMAT_R11G11B10_FLOAT) {
                    color = d.res;
                    break;
                }
            }
    }
    static volatile LONG why_logged;
    float R[16];
    int cut = 0;
    if (!color || !depth || !dlss_mirror_available() || fhd_gpu_failed) {
        if (InterlockedIncrement(&why_logged) <= 4)
            fh_log("FH mirror DLAA: not run (rear image %s, rear depth %s, bridge %s)", color ? "ok" : "not found",
                    depth ? "ok" : "not found", dlss_mirror_available() ? "ok" : "no azngx_evaluate_rear_inline / NGX not ready");
    } else if (!fhd_reprojection(frame, R, &cut)) {
        if (InterlockedIncrement(&why_logged) <= 4) fh_log("FH mirror DLAA: no rear camera for this frame yet");
    } else {
        D3D12_RESOURCE_DESC cd;
        color->lpVtbl->GetDesc(color, &cd);
        UINT w = (UINT)cd.Width, h = cd.Height;
        ListState saved = *s;
        AcquireSRWLockExclusive(&fhd_gpu_lock);
        if (fhd_ensure_mv(depth, w, h)) {
            D3D12_RESOURCE_STATES cs = fhr_get_state(color), ds = fhr_get_state(depth);
            const D3D12_RESOURCE_STATES rd = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (ds != rd) hooks_transition(cl, depth, ds, rd);
            /* rear motion vectors */
            UINT k[FHD_CS_CONSTANTS];
            memcpy(k, R, sizeof(R));
            float sz[8] = {(float)w, (float)h, 0, 0, 0, 0, (float)w, (float)h};
            if (fhr_rear_vp_set && fhr_rear_vp[2] >= 1.0f && fhr_rear_vp[3] >= 1.0f) memcpy(sz + 4, fhr_rear_vp, sizeof(fhr_rear_vp));
            memcpy(k + 16, sz, sizeof(sz));
            D3D12_GPU_DESCRIPTOR_HANDLE gpu;
            fhd_srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(fhd_srv_heap, &gpu);
            real_SetDescriptorHeaps(cl, 1, &fhd_srv_heap);
            real_SetComputeRootSignature(cl, fhd_cs_rs);
            real_SetPipelineState(cl, fhd_cs_pso);
            cl->lpVtbl->SetComputeRootDescriptorTable(cl, 0, gpu);
            cl->lpVtbl->SetComputeRoot32BitConstants(cl, 1, FHD_CS_CONSTANTS, k, 0);
            cl->lpVtbl->Dispatch(cl, (w + 7) / 8, (h + 7) / 8, 1);
            hooks_transition(cl, fhd_mv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, rd);
            float jx = 0.0f, jy = 0.0f;
            if (fhd_jit_frame == frame) { jx = fhd_jit_x; jy = fhd_jit_y; }
            int reset = cut || fhd_last_ok_frame != frame - 1;
            ran = dlss_run_mirror(cl, color, cs, depth, rd, fhd_mv, jx, jy, reset, fh_depth_inverted());
            hooks_transition(cl, fhd_mv, rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (ds != rd) hooks_transition(cl, depth, rd, ds);
        }
        ReleaseSRWLockExclusive(&fhd_gpu_lock);
        *s = saved;
        restore_after_dlss(cl, s);
    }
    /* A single frame without a run (no rear image that frame) keeps the jitter on; 30 in a row turn it off. */
    static LONG misses;
    if (ran) { fhd_last_ok_frame = frame; misses = 0; }
    else if (++misses < 30) return;
    if (InterlockedExchange(&fhd_live, ran) != ran) {
        static volatile LONG first;
        if (ran && !InterlockedExchange(&first, 1)) log_msg("FH mirror DLAA running (rear-view mirrors have their own DLAA)");
        else fh_log("FH mirror DLAA %s", ran ? "running" : "stopped");
    }
}

/* From fh_mirror_draw, for scene-size draws with a mirror PSO. Returns FHM_MASK when the draw should also go into
   the world mask. */
static int fhd_mirror_draw(ID3D12GraphicsCommandList *cl, ListState *s, FhmPso *e, LONG64 frame) {
    if (!dlss_enabled()) { InterlockedExchange(&fhd_live, 0); return 0; }
    fhd_run(cl, s, frame);
    return e->mask_pso ? FHM_MASK : 0;
}

