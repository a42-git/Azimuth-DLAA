/* ---------------------------------------------------------------- FH3 rear-view mirror render scale
   Included by hooks.c. The FH3 mirror chain:
     rear camera scene   480x160 R11G11B10 + D32S8 depth, camera at root 22 facing backwards
     -> copy             480x160 R11G11B10 (sampled by the mirror meshes)
     -> mirror meshes    PS 46DBDD13 in the 4K scene.
   DLAA cannot add detail to a 480x160 image, so the game renders the rear camera at a multiple of that size: every
   480x160 render-target/depth texture is created N times larger, and viewports and scissors set while one of them is
   bound are scaled by N. The 512x512 mirror texture can be scaled too (option "big").
   Settings (optional): fh3_mirror_scale.txt next to dxgi.dll, read once at start. First digit = factor 1..4
   (default 3, 1 = off). The word "big" also scales the 512x512 mirror texture. Example contents: "3 big". */

#define FHR_MAX 32
static ID3D12Resource *volatile fhr_res[FHR_MAX];
static volatile LONG fhr_scale[FHR_MAX];        /* render scale of each tracked resource (1 = tracked at its normal size) */
static volatile LONG fhr_state[FHR_MAX];        /* current state, from creation and the game's barriers */
static DXGI_FORMAT fhr_fmt[FHR_MAX];             /* resource format as the game asked for it */
static ID3D12Resource *volatile fhr_scene_color;  /* the rear camera's colour target (bound with a scaled depth) */
static ID3D12Resource *volatile fhr_scene_depth;
static int fhd_rear_jitter(float *x, float *y);  /* fh3_mirror_dlaa.inc */
static float fhr_rear_vp[4];                    /* rear camera viewport in the scaled target (x, y, w, h), no jitter */
static volatile LONG fhr_rear_vp_set;
static volatile LONG fhr_n;
static volatile LONG fhr_factor = -1;
static volatile LONG fhr_big;

static int fhr_engine_ok(void) {
    int e = engine_state();
    if (e != ENGINE_FH && e != ENGINE_UNKNOWN) return 0;
    const GameProfile *p = game_profile_active();
    return !p || (p->id && !strcmp(p->id, "fh3"));
}

/* FH2 draws its rear-view camera at 1920x640 (normal size is fine): its colour, copy and depth textures are only
   tracked (state, format, jitter), not enlarged. */
static int fhr_fh2_ok(void) {
    int e = engine_state();
    if (e != ENGINE_FH && e != ENGINE_UNKNOWN) return 0;
    const GameProfile *p = game_profile_active();
    return !p || (p->id && !strcmp(p->id, "fh2"));
}

static void fhr_read_config(void) {
    if (fhr_factor >= 0) return;
    LONG f = 3, big = 0;
    wchar_t path[MAX_PATH + 32];
    lstrcpyW(path, module_dir);
    lstrcatW(path, L"fh3_mirror_scale.txt");
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        char text[64] = {0};
        DWORD got = 0;
        ReadFile(h, text, sizeof(text) - 1, &got, NULL);
        CloseHandle(h);
        for (DWORD i = 0; i < got; ++i) {
            if (text[i] >= '1' && text[i] <= '4') { f = text[i] - '0'; break; }
        }
        for (DWORD i = 0; i < got; ++i) if (text[i] >= 'A' && text[i] <= 'Z') text[i] += 32;
        big = strstr(text, "big") != NULL;
    }
    InterlockedExchange(&fhr_big, big);
    InterlockedExchange(&fhr_factor, f);
    fh_log("FH mirror: rear-view render scale %ldx%s (%s)", f, big ? " + 512x512 mirror texture" : "",
            h != INVALID_HANDLE_VALUE ? "fh3_mirror_scale.txt" : "default; fh3_mirror_scale.txt not found");
}

/* 0: not a rear-view texture. 1: FH2 rear-view texture, tracked at its normal size. >= 2: FH3, created that many times larger. */
static int fhr_match(const D3D12_RESOURCE_DESC *d) {
    if (!d || d->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d->MipLevels > 1 || d->DepthOrArraySize != 1 ||
        d->SampleDesc.Count != 1)
        return 0;
    if (d->Width == 1920 && d->Height == 640 && fhr_fh2_ok()) return 1;
    if (!(d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) return 0;
    if (!fhr_engine_ok()) return 0;
    fhr_read_config();
    if (fhr_factor <= 1) return 0;
    if (d->Width == 480 && d->Height == 160) return (int)fhr_factor;
    if (fhr_big && d->Width == 512 && d->Height == 512 && (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
        (d->Format == DXGI_FORMAT_R8G8B8A8_UNORM || d->Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
         d->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
        return (int)fhr_factor;
    return 0;
}

static int fhr_index(ID3D12Resource *r) {
    if (!r) return -1;
    LONG n = fhr_n;
    for (LONG i = 0; i < n && i < FHR_MAX; ++i) if (fhr_res[i] == r) return (int)i;
    return -1;
}
static int fhr_is_scaled(ID3D12Resource *r) { return fhr_index(r) >= 0; }
static D3D12_RESOURCE_STATES fhr_get_state(ID3D12Resource *r) {
    int i = fhr_index(r);
    return i >= 0 ? (D3D12_RESOURCE_STATES)fhr_state[i] : D3D12_RESOURCE_STATE_COMMON;
}
/* From the game's ResourceBarrier calls. */
static void fhr_barriers(UINT n, const D3D12_RESOURCE_BARRIER *b) {
    for (UINT i = 0; i < n; ++i) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        if (b[i].Transition.Subresource != 0 && b[i].Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) continue;
        int k = fhr_index(b[i].Transition.pResource);
        if (k >= 0) InterlockedExchange(&fhr_state[k], (LONG)b[i].Transition.StateAfter);
    }
}

/* A new resource at the address of a released scaled one is not scaled any more. */
static void fhr_forget(ID3D12Resource *r) {
    LONG n = fhr_n;
    for (LONG i = 0; i < n && i < FHR_MAX; ++i) if (fhr_res[i] == r) fhr_res[i] = NULL;
}

static void fhr_add(void **out, const D3D12_RESOURCE_DESC *orig, D3D12_RESOURCE_STATES initial, const char *how, int factor) {
    ID3D12Resource *r = NULL;
    if (!out || !*out || FAILED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12Resource, (void **)&r))) return;
    ID3D12Resource_Release(r);
    LONG n = fhr_n, slot = -1;
    for (LONG i = 0; i < n && i < FHR_MAX; ++i) if (!fhr_res[i] || fhr_res[i] == r) { slot = i; break; }
    if (slot < 0 && n < FHR_MAX) { slot = n; InterlockedIncrement(&fhr_n); }
    if (slot < 0) { log_msg("FH mirror: scaled-resource table full"); return; }
    fhr_state[slot] = (LONG)initial;
    fhr_fmt[slot] = orig->Format;
    fhr_scale[slot] = factor;
    fhr_res[slot] = r;
    fh_log("FH mirror: %ux%u fmt %d (%s%s) created at %ux%u (%s, game %s)", (UINT)orig->Width, orig->Height, (int)orig->Format,
            (orig->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ? "RT" : "",
            (orig->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? "DS" : "",
            (UINT)orig->Width * (UINT)factor, orig->Height * (UINT)factor, how,
            game_profile_active() ? game_profile_active()->name : "not identified yet");
}

static void fhr_scaled_desc(const D3D12_RESOURCE_DESC *in, D3D12_RESOURCE_DESC *out, int factor) {
    *out = *in;
    out->Width = in->Width * (UINT64)factor;
    out->Height = in->Height * (UINT)factor;
}

/* Viewports/scissors for a list whose bound target is scaled. Also remembers which scaled colour target is the
   rear camera's scene (bound together with a scaled depth buffer); its geometry gets the mirror DLAA jitter. */
static int fhr_is_fh2(void) {
    const GameProfile *p = game_profile_active();
    return p && p->id && !strcmp(p->id, "fh2");
}

static UINT fhr_list_scale(ListState *s) {
    s->rear_geom = FALSE;
    if (fhr_n <= 0) return 1;
    /* FH2: draws into the rear scene colour without the rear depth buffer (sky, effects) are jittered too, or they
       would not match the jitter the mirror DLAA is told about. */
    if (s->num_rtv && fhr_scene_color && fhr_is_fh2()) {
        const ViewEntry *c = view_find(s->rtv[0].ptr), *d = s->has_dsv ? view_find(s->dsv.ptr) : NULL;
        if (c && c->resource == fhr_scene_color && !(d && fhr_is_scaled(d->resource))) {
            s->rear_geom = TRUE;
            static volatile LONG logged;
            if (InterlockedIncrement(&logged) <= 3) fh_log("FH mirror: draws into the rear scene colour without the rear depth buffer are jittered too");
        }
    }
    if (s->num_rtv && s->has_dsv) {
        const ViewEntry *c = view_find(s->rtv[0].ptr), *d = view_find(s->dsv.ptr);
        if (c && d && fhr_is_scaled(c->resource) && fhr_is_scaled(d->resource)) {
            s->rear_geom = TRUE;
            if (fhr_scene_color != c->resource || fhr_scene_depth != d->resource) {
                fhr_scene_color = c->resource;
                fhr_scene_depth = d->resource;
                fh_log("FH mirror: rear camera scene = colour %p + depth %p", (void *)c->resource, (void *)d->resource);
            }
        }
    }
    ID3D12Resource *r = NULL;
    if (s->num_rtv) {
        const ViewEntry *e = view_find(s->rtv[0].ptr);
        r = e ? e->resource : NULL;
    } else if (s->has_dsv) {
        const ViewEntry *e = view_find(s->dsv.ptr);
        r = e ? e->resource : NULL;
    }
    int k = fhr_index(r);
    return k >= 0 && fhr_scale[k] > 1 ? (UINT)fhr_scale[k] : 1;
}

static void fhr_set_viewports(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_VIEWPORT *vp, UINT scale, BOOL rear_geom) {
    if (n > 4 || (scale <= 1 && !rear_geom)) { real_RSSetViewports(cl, n, vp); return; }
    if (scale < 1) scale = 1;
    float jx = 0.0f, jy = 0.0f;
    if (rear_geom) {
        fhd_rear_jitter(&jx, &jy); /* mirror DLAA jitter, in pixels of the scaled target */
        if (n >= 1 && vp[0].Width <= 2048.0f && vp[0].Height <= 2048.0f) { /* the game also sets a 16384x16384 viewport here */
            float r[4] = {vp[0].TopLeftX * (float)scale, vp[0].TopLeftY * (float)scale, vp[0].Width * (float)scale, vp[0].Height * (float)scale};
            if (!fhr_rear_vp_set || memcmp(r, fhr_rear_vp, sizeof(r)) != 0) memcpy(fhr_rear_vp, r, sizeof(r));
            InterlockedExchange(&fhr_rear_vp_set, 1);
        }
    }
    D3D12_VIEWPORT v[4];
    for (UINT i = 0; i < n; ++i) {
        v[i] = vp[i];
        v[i].TopLeftX = v[i].TopLeftX * (float)scale + jx;
        v[i].TopLeftY = v[i].TopLeftY * (float)scale + jy;
        v[i].Width *= (float)scale;
        v[i].Height *= (float)scale;
    }
    real_RSSetViewports(cl, n, v);
}

static void fhr_set_scissors(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_RECT *r, UINT scale) {
    if (scale <= 1 || n > 4) { real_RSSetScissorRects(cl, n, r); return; }
    D3D12_RECT v[4];
    for (UINT i = 0; i < n; ++i) {
        v[i].left = r[i].left * (LONG)scale;
        v[i].top = r[i].top * (LONG)scale;
        v[i].right = r[i].right * (LONG)scale;
        v[i].bottom = r[i].bottom * (LONG)scale;
    }
    real_RSSetScissorRects(cl, n, v);
}

/* Copies between a scaled and an unscaled resource would be invalid (sizes differ): skipped and logged. */
static void(STDMETHODCALLTYPE *real_CopyResource)(ID3D12GraphicsCommandList *, ID3D12Resource *, ID3D12Resource *);

static int fhr_same_size(ID3D12Resource *a, ID3D12Resource *b) {
    if (!a || !b) return 0;
    D3D12_RESOURCE_DESC da, db;
    a->lpVtbl->GetDesc(a, &da);
    b->lpVtbl->GetDesc(b, &db);
    return da.Width == db.Width && da.Height == db.Height && da.DepthOrArraySize == db.DepthOrArraySize && da.MipLevels == db.MipLevels;
}

static void STDMETHODCALLTYPE hook_CopyResource(ID3D12GraphicsCommandList *cl, ID3D12Resource *dst, ID3D12Resource *src) {
    /* Same real size (e.g. the mirror DLAA output, created at the scaled size) is fine. */
    if (fhr_n > 0 && fhr_is_scaled(dst) != fhr_is_scaled(src) && !fhr_same_size(dst, src)) {
        static volatile LONG warned;
        if (InterlockedIncrement(&warned) <= 8) fh_log("FH mirror: CopyResource between a scaled and an unscaled texture skipped");
        return;
    }
    real_CopyResource(cl, dst, src);
}

