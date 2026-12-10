/* Azimuth-DLAA: one D3D12/DLAA core with per-game render profiles.
   Loaded as dxgi.dll next to azimuth.exe. Hooks D3D12CreateDevice through the exe's
   import table, then device / command-list / factory / swap-chain vtables. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "game_profile.h"
#include "common.h"
#include "engine.h"

HMODULE proxy_system_dxgi(void);

/* ---------------------------------------------------------------- logging
   azimuth_dlaa.log  always written: basic info (build, device, detected game, passes found, warnings).
   fh2_dlaa.log / fh3_dlaa.log  optional per-game debug log, like fm5_dlaa.log / fm6_dlaa.log: create
                     fh2_dlaa_debug.txt or fh3_dlaa_debug.txt next to dxgi.dll. It is opened when the game is
                     detected and gets the basic lines too, plus fh_log() detail (dispatch, DLSS evaluations,
                     mirror DLAA). */

static CRITICAL_SECTION log_lock;
static HANDLE log_file = INVALID_HANDLE_VALUE;
static HANDLE game_log_file = INVALID_HANDLE_VALUE;
static wchar_t module_dir[MAX_PATH];

static int log_format(char *buf, int cap, const char *fmt, va_list ap) {
    int n = vsnprintf(buf, (size_t)cap - 2, fmt, ap);
    if (n < 0) {
        return -1;
    }
    if (n > cap - 3) {
        n = cap - 3;
    }
    buf[n++] = '\r';
    buf[n++] = '\n';
    return n;
}

static void log_write(HANDLE f, const char *buf, int n) {
    if (f != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(f, buf, (DWORD)n, &written, NULL);
    }
}

void log_msg(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = log_format(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    EnterCriticalSection(&log_lock);
    log_write(log_file, buf, n);
    log_write(game_log_file, buf, n);
    LeaveCriticalSection(&log_lock);
}

void fh_log(const char *fmt, ...) {
    if (game_log_file == INVALID_HANDLE_VALUE) {
        return;
    }
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = log_format(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    EnterCriticalSection(&log_lock);
    log_write(game_log_file, buf, n);
    LeaveCriticalSection(&log_lock);
}

/* Opens <id>_dlaa.log when <id>_dlaa_debug.txt exists next to dxgi.dll (id = fh2 / fh3). */
static void open_game_log(const char *id) {
    wchar_t path[MAX_PATH + 64];
    int n = lstrlenW(module_dir), i = 0;
    if (!id || n <= 0 || n >= MAX_PATH) {
        return;
    }
    lstrcpyW(path, module_dir);
    for (; id[i] && i < 8; ++i) {
        path[n + i] = (wchar_t)id[i];
    }
    path[n + i] = 0;
    lstrcatW(path, L"_dlaa_debug.txt");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        log_msg("%s debug log off (create %s_dlaa_debug.txt next to dxgi.dll to get %s_dlaa.log)", id, id, id);
        return;
    }
    path[n + i] = 0;
    lstrcatW(path, L"_dlaa.log");
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    EnterCriticalSection(&log_lock);
    game_log_file = f;
    LeaveCriticalSection(&log_lock);
    log_msg("%s debug log on: %s_dlaa.log", id, id);
}

/* ---------------------------------------------------------------- patching */

static void patch_slot(void **slot, void *hook, void **original) {
    if (*slot == hook) {
        return;
    }
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
    if (original && !*original) {
        *original = *slot;
    }
    *slot = hook;
    VirtualProtect(slot, sizeof(void *), old, &old);
}

#define VT_SLOT(obj, Vtbl, Method) ((void **)&((Vtbl *)(*(void **)(obj)))->Method)

/* ---------------------------------------------------------------- globals */

typedef HRESULT(WINAPI *PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                     ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **,
                                     ID3DBlob **);

static SRWLOCK pso_lock = SRWLOCK_INIT;
static ID3D12Device *g_device;

/* Game PSOs we recognise, with our full-resolution variant for the motion-vector pass. */
#define MAX_VARIANTS 32
static struct {
    ID3D12PipelineState *original, *variant;
    int role;
} variants[MAX_VARIANTS];


/* Scene resources, found at the resolve draw. States are tracked from the game's barriers. */
static ID3D12Resource *scene_color, *scene_depth;
static volatile LONG scene_color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static volatile LONG scene_depth_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

/* RTV/DSV descriptor -> resource, from the device's view-creation calls. */
typedef struct {
    SIZE_T handle;
    ID3D12Resource *resource;
    DXGI_FORMAT format;   /* view format, or resource format when the view had no desc */
    UINT width, height;
} ViewEntry;
#define MAX_VIEWS 16384
static ViewEntry views[MAX_VIEWS];

/* Motion-vector target. */
static ID3D12Resource *mv_tex;
static UINT mv_w, mv_h;
static ID3D12DescriptorHeap *rtv_heap;   /* 0: MV, 1..4: back buffers */
static UINT rtv_inc;
static volatile LONG64 present_count;
static ID3D12Resource *retired[16];
static LONG64 retired_at[16];
static SRWLOCK mv_lock = SRWLOCK_INIT;

/* ---------------------------------------------------------------- FH motion handling (settled by the motion tests)
   - Depth: the convention handed to NGX is detected (scene depth clear value, then the depth-test functions of
     the depth-writing PSOs). FH2 and FH3 are both reverse-Z.
   - Dispatch: FH2 and FH3 both record the motion-blur (MV) pass after the scene resolve, so the vectors available
     at the resolve are the previous frame's. DLAA therefore waits for this frame's MV pass and runs right after
     it. Frames without an MV pass (pause, menus, photo mode) fall back to resolve-time dispatch. */
static int fh_engine(void) { return engine_state() == ENGINE_FH || engine_state() == ENGINE_UNKNOWN; }
static volatile LONG fh_fallback_active; /* zero-MV pause/photo fallback */
static volatile LONG fh_defer_outstanding, fh_defer_misses, fh_defer_suspended;
static volatile LONG64 fh_defer_dispatched, fh_defer_missed_total;
static volatile LONG fh_func_greater, fh_func_less;               /* depth-writing PSO compare functions */
static volatile LONG fh_scene_clear_valid;
static volatile LONG fh_scene_clear_bits;                         /* float bits of the last scene-DSV depth clear */
typedef struct { ID3D12Resource *res; float depth; } FhDepthClear;
static FhDepthClear fh_depth_clears[32];
static SRWLOCK fh_clear_lock = SRWLOCK_INIT;
static volatile LONG64 fh_frame;                                  /* scene resolves seen (frame counter) */
static volatile LONG fh_scene_w, fh_scene_h;                      /* scene colour size, from the resolve */
/* World jitter gate. DLAA only takes the jitter out of what was drawn before it ran. Draws after it that still bind
   the scene depth buffer (UI, loading-screen art, the map, 3D markers) used to get the next frame's sub-pixel jitter
   and visibly shook. From this frame's DLAA dispatch until the next frame's scene starts, the scene depth gets no
   jitter. The scene starts when the scene depth is bound again with the scene colour or alone, or when the picture is
   presented (FH2; FH3 shows no PRESENT barrier). */
static volatile LONG fh_post_dlaa;     /* this frame's DLAA has run; cleared when the next scene starts */
static volatile LONG fh_gate_off;      /* the next scene was not seen after DLAA (3 frames): gate disabled */
static volatile LONG fh_gate_misses;
static volatile LONG fh_presented;     /* a back buffer went to PRESENT since this frame's resolve */
static volatile LONG fh_gate_cycle;    /* the gate closed after the previous frame's DLAA */
static volatile LONG fh_jit_applied;   /* jittered scene viewports since the gate closed */
static volatile LONG fh_in_dlaa; /* our own DLAA/mirror passes are being recorded: not game scene reads */


/* ---------------------------------------------------------------- originals */

static HRESULT(WINAPI *real_D3D12CreateDevice)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreateGraphicsPipelineState)(ID3D12Device *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreateCommandList)(ID3D12Device *, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator *, ID3D12PipelineState *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_Reset)(ID3D12GraphicsCommandList *, ID3D12CommandAllocator *, ID3D12PipelineState *);
static void(STDMETHODCALLTYPE *real_SetPipelineState)(ID3D12GraphicsCommandList *, ID3D12PipelineState *);
static void(STDMETHODCALLTYPE *real_OMSetRenderTargets)(ID3D12GraphicsCommandList *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE *);
static void(STDMETHODCALLTYPE *real_RSSetViewports)(ID3D12GraphicsCommandList *, UINT, const D3D12_VIEWPORT *);
static void(STDMETHODCALLTYPE *real_RSSetScissorRects)(ID3D12GraphicsCommandList *, UINT, const D3D12_RECT *);
static void(STDMETHODCALLTYPE *real_DrawInstanced)(ID3D12GraphicsCommandList *, UINT, UINT, UINT, UINT);
static void(STDMETHODCALLTYPE *real_DrawIndexedInstanced)(ID3D12GraphicsCommandList *, UINT, UINT, UINT, INT, UINT);
static void(STDMETHODCALLTYPE *real_ResourceBarrier)(ID3D12GraphicsCommandList *, UINT, const D3D12_RESOURCE_BARRIER *);
static void(STDMETHODCALLTYPE *real_SetDescriptorHeaps)(ID3D12GraphicsCommandList *, UINT, ID3D12DescriptorHeap *const *);
static void(STDMETHODCALLTYPE *real_SetComputeRootSignature)(ID3D12GraphicsCommandList *, ID3D12RootSignature *);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootSignature)(ID3D12GraphicsCommandList *, ID3D12RootSignature *);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootDescriptorTable)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_IASetPrimitiveTopology)(ID3D12GraphicsCommandList *, D3D12_PRIMITIVE_TOPOLOGY);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootConstantBufferView)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
static void(STDMETHODCALLTYPE *real_ClearDepthStencilView)(ID3D12GraphicsCommandList *, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT *);
static HRESULT(STDMETHODCALLTYPE *real_CreateCommittedResource)(ID3D12Device *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreatePlacedResource)(ID3D12Device *, ID3D12Heap *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_ResourceMap)(ID3D12Resource *, UINT, const D3D12_RANGE *, void **);
static void(STDMETHODCALLTYPE *real_ResourceUnmap)(ID3D12Resource *, UINT, const D3D12_RANGE *);
static void(STDMETHODCALLTYPE *real_CreateRenderTargetView)(ID3D12Device *, ID3D12Resource *, const D3D12_RENDER_TARGET_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CreateDepthStencilView)(ID3D12Device *, ID3D12Resource *, const D3D12_DEPTH_STENCIL_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static HRESULT(WINAPI *real_CreateDXGIFactory)(REFIID, void **);
static HRESULT(WINAPI *real_CreateDXGIFactory1)(REFIID, void **);
static HRESULT(WINAPI *real_CreateDXGIFactory2)(UINT, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreateSwapChainForHwnd)(IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);

/* ---------------------------------------------------------------- shaders */

static ID3DBlob *compile(const char *src, const char *entry, const char *target) {
    static PFN_Compile fn;
    if (!fn) {
        HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        fn = m ? (PFN_Compile)(void *)GetProcAddress(m, "D3DCompile") : NULL;
        if (!fn) {
            log_msg("d3dcompiler_47 unavailable");
            return NULL;
        }
    }
    ID3DBlob *code = NULL, *errors = NULL;
    HRESULT hr = fn(src, strlen(src), entry, NULL, NULL, entry, target,
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        log_msg("compile %s/%s failed 0x%08lx: %s", entry, target, hr,
             errors ? (const char *)ID3D10Blob_GetBufferPointer(errors) : "?");
    }
    if (errors) {
        ID3D10Blob_Release(errors);
    }
    return SUCCEEDED(hr) ? code : NULL;
}

static const GameProfile *profile_for_shader(const D3D12_SHADER_BYTECODE *ps, int *role) {
    const GameProfile *profile = game_profile_match(ps, role);
    static LONG profile_logged;
    if (profile && !InterlockedExchange(&profile_logged, 1)) {
        log_msg("game profile detected: %s (tested with Azimuth %s)", profile->name, profile->tested_azimuth);
        open_game_log(profile->id);
    }
    return profile;
}

/* ---------------------------------------------------------------- PSO hook */

static int pso_known(ID3D12PipelineState *pso);
static void fhm_pso_record(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, ID3D12PipelineState *pso);
static void fh_note_present_barrier(ID3D12Resource *r);
static ID3D12Resource *fhd_mask_begin(ID3D12GraphicsCommandList *cl);
static void fhd_mask_end(ID3D12GraphicsCommandList *cl, ID3D12Resource *used);

static void remember_pso(ID3D12PipelineState *pso, ID3D12PipelineState *variant, int role) {
    AcquireSRWLockExclusive(&pso_lock);
    int i = 0;
    for (; i < MAX_VARIANTS && variants[i].original; ++i) {
    }
    if (i < MAX_VARIANTS) {
        variants[i].original = pso;
        variants[i].variant = variant;
        variants[i].role = role;
        variant = NULL;
    }
    ReleaseSRWLockExclusive(&pso_lock);
    if (variant) {
        ID3D12PipelineState_Release(variant);
        log_msg("PSO table full");
    }
}

/* Records the selected game's exact passes and builds its full-resolution MV variant. */
static void consider_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, ID3D12PipelineState *pso) {
    if (!desc || !pso || !g_device) {
        return;
    }
    /* Depth-convention census: depth-writing 32-bit depth PSOs vote with their compare function. */
    if (desc->DepthStencilState.DepthEnable && desc->DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL &&
        (desc->DSVFormat == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || desc->DSVFormat == DXGI_FORMAT_D32_FLOAT)) {
        D3D12_COMPARISON_FUNC f = desc->DepthStencilState.DepthFunc;
        if (f == D3D12_COMPARISON_FUNC_GREATER || f == D3D12_COMPARISON_FUNC_GREATER_EQUAL) {
            InterlockedIncrement(&fh_func_greater);
        } else if (f == D3D12_COMPARISON_FUNC_LESS || f == D3D12_COMPARISON_FUNC_LESS_EQUAL) {
            InterlockedIncrement(&fh_func_less);
        }
    }

    fhm_pso_record(desc, pso); /* FH2/FH3: mirror PSOs get a world-mask variant */

    int role = ROLE_NONE;
    const GameProfile *profile = profile_for_shader(&desc->PS, &role);
    if (!profile || role == ROLE_NONE || pso_known(pso)) {
        return;
    }

    if (role == ROLE_RESOLVE) {
        remember_pso(pso, NULL, role);
        static LONG logged_resolve;
        if (!InterlockedExchange(&logged_resolve, 1)) {
            log_msg("%s scene resolve pass found", profile->name);
        }
        return;
    }

    ID3DBlob *ps = compile(profile->mv_ps_hlsl, "main", "ps_5_0");
    if (!ps) {
        log_msg("%s motion-vector replacement shader compilation failed", profile->name);
        return;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = *desc;
    d.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
    d.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
    d.NumRenderTargets = 1;
    for (int i = 0; i < 8; ++i) {
        d.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    d.RTVFormats[0] = DXGI_FORMAT_R32G32_FLOAT; /* fp16 loses ~0.05-0.2 px at the large offsets of fast turns */
    d.DSVFormat = DXGI_FORMAT_UNKNOWN;
    d.DepthStencilState.DepthEnable = FALSE;
    d.DepthStencilState.StencilEnable = FALSE;
    memset(&d.BlendState, 0, sizeof(d.BlendState));
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.SampleMask = UINT_MAX;
    d.CachedPSO.pCachedBlob = NULL;
    d.CachedPSO.CachedBlobSizeInBytes = 0;

    ID3D12PipelineState *variant = NULL;
    HRESULT vhr = real_CreateGraphicsPipelineState(g_device, &d, &IID_ID3D12PipelineState, (void **)&variant);
    ID3D10Blob_Release(ps);
    if (FAILED(vhr) || !variant) {
        log_msg("%s motion-vector variant PSO failed 0x%08lx", profile->name, vhr);
        return;
    }

    remember_pso(pso, variant, ROLE_MV);
    static LONG logged_mv;
    if (!InterlockedExchange(&logged_mv, 1)) {
        log_msg("%s motion-vector pass found; full-resolution replay variant ready", profile->name);
    }
}

static HRESULT STDMETHODCALLTYPE hook_CreateGraphicsPipelineState(
    ID3D12Device *dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out) {
    HRESULT hr = real_CreateGraphicsPipelineState(dev, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        consider_pso(desc, (ID3D12PipelineState *)*out);
    }
    return hr;
}

static HRESULT(STDMETHODCALLTYPE *real_LoadGraphicsPipeline)(ID3D12PipelineLibrary *, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreatePipelineLibrary)(ID3D12Device1 *, const void *, SIZE_T, REFIID, void **);

static HRESULT STDMETHODCALLTYPE hook_LoadGraphicsPipeline(ID3D12PipelineLibrary *lib, LPCWSTR name,
                                                           const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                           REFIID riid, void **out) {
    HRESULT hr = real_LoadGraphicsPipeline(lib, name, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        consider_pso(desc, (ID3D12PipelineState *)*out);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_CreatePipelineLibrary(ID3D12Device1 *dev, const void *blob, SIZE_T size,
                                                            REFIID riid, void **out) {
    HRESULT hr = real_CreatePipelineLibrary(dev, blob, size, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        patch_slot(VT_SLOT(*out, ID3D12PipelineLibraryVtbl, LoadGraphicsPipeline), (void *)hook_LoadGraphicsPipeline,
                   (void **)&real_LoadGraphicsPipeline);
        static LONG logged;
        if (!InterlockedExchange(&logged, 1)) {
            fh_log("pipeline library hooked");
        }
    }
    return hr;
}

static int pso_lookup(ID3D12PipelineState *pso, ID3D12PipelineState **variant) {
    int role = ROLE_NONE;
    if (!pso) {
        return role;
    }
    AcquireSRWLockShared(&pso_lock);
    for (int i = 0; i < MAX_VARIANTS && variants[i].original; ++i) {
        if (variants[i].original == pso) {
            role = variants[i].role;
            if (variant) {
                *variant = variants[i].variant;
            }
            break;
        }
    }
    ReleaseSRWLockShared(&pso_lock);
    return role;
}

static int pso_known(ID3D12PipelineState *pso) {
    return pso_lookup(pso, NULL) != ROLE_NONE;
}

/* ---------------------------------------------------------------- command-list state */

typedef struct {
    ID3D12GraphicsCommandList *list;
    ID3D12PipelineState *pso;
    UINT num_rtv;
    BOOL rtv_single;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[8];
    BOOL has_dsv;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv;
    BOOL dsv_scene;      /* the scene depth buffer is bound: viewports get the DLSS jitter */
    BOOL vp_jittered;
    UINT num_vp, num_sc;
    D3D12_VIEWPORT vp[4]; /* as the game set them (unjittered) */
    D3D12_RECT sc[4];
    UINT num_heaps;
    ID3D12DescriptorHeap *heaps[2];
    ID3D12RootSignature *compute_rs;
    UINT tables_mask;
    D3D12_GPU_DESCRIPTOR_HANDLE tables[32];
    UINT64 cbv_mask;
    D3D12_GPU_VIRTUAL_ADDRESS cbv[64];
    LONG64 mv_event, resolve_event; /* order of the MV pass and the resolve inside this list */
    ID3D12RootSignature *graphics_rs;
    D3D12_PRIMITIVE_TOPOLOGY topology;
    UINT rear_scale;     /* FH3: the bound target is a scaled rear-view mirror target (viewport factor, 0/1 = none) */
    BOOL rear_geom;      /* FH3: ... and it is the rear camera's scene (scaled colour + scaled depth): jittered */
} ListState;

/* Azimuth creates command lists continually and never tells us when one dies, so this
   is an open-addressed table that evicts on overflow; Reset reinitialises an entry
   when a freed address is reused for a new list. */
#define MAX_LISTS 4096
#define PROBE 16
static ListState lists[MAX_LISTS];
static SRWLOCK list_lock = SRWLOCK_INIT;

static UINT list_hash(ID3D12GraphicsCommandList *cl) {
    UINT64 v = (UINT64)(uintptr_t)cl >> 4;
    return (UINT)((v * 0x9E3779B97F4A7C15ull) >> 52) & (MAX_LISTS - 1);
}

static ListState *state_for(ID3D12GraphicsCommandList *cl) {
    UINT h = list_hash(cl);
    for (UINT i = 0; i < PROBE; ++i) {
        ListState *s = &lists[(h + i) & (MAX_LISTS - 1)];
        if (s->list == cl) {
            return s;
        }
    }
    AcquireSRWLockExclusive(&list_lock);
    ListState *s = NULL;
    for (UINT i = 0; i < PROBE; ++i) {
        ListState *c = &lists[(h + i) & (MAX_LISTS - 1)];
        if (c->list == cl) {
            s = c;
            break;
        }
        if (!s && !c->list) {
            s = c;
        }
    }
    if (!s) {
        static UINT victim;
        s = &lists[(h + (victim++ % PROBE)) & (MAX_LISTS - 1)];
    }
    if (s->list != cl) {
        memset(s, 0, sizeof(*s));
        s->list = cl;
    }
    ReleaseSRWLockExclusive(&list_lock);
    return s;
}

/* ---------------------------------------------------------------- view map */

static UINT view_hash(SIZE_T handle) {
    return (UINT)(((UINT64)handle * 0x9E3779B97F4A7C15ull) >> 50) & (MAX_VIEWS - 1);
}

static void view_record(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource *res, DXGI_FORMAT view_format) {
    UINT i = view_hash(h.ptr);
    ViewEntry *e = NULL;
    for (UINT k = 0; k < 32; ++k) {
        ViewEntry *c = &views[(i + k) & (MAX_VIEWS - 1)];
        if (c->handle == h.ptr || !c->handle) {
            e = c;
            break;
        }
    }
    if (!e) {
        e = &views[i]; /* evict */
    }
    UINT w = 0, ht = 0;
    DXGI_FORMAT f = view_format;
    if (res) {
        D3D12_RESOURCE_DESC d;
        res->lpVtbl->GetDesc(res, &d);
        w = (UINT)d.Width;
        ht = d.Height;
        if (f == DXGI_FORMAT_UNKNOWN) {
            f = d.Format;
        }
    }
    e->format = f;
    e->width = w;
    e->height = ht;
    e->resource = res;
    e->handle = h.ptr;
}

static const ViewEntry *view_find(SIZE_T handle) {
    UINT i = view_hash(handle);
    for (UINT k = 0; k < 32; ++k) {
        const ViewEntry *c = &views[(i + k) & (MAX_VIEWS - 1)];
        if (c->handle == handle) {
            return c;
        }
        if (!c->handle) {
            break;
        }
    }
    return NULL;
}

static void STDMETHODCALLTYPE hook_CreateRenderTargetView(ID3D12Device *dev, ID3D12Resource *res,
                                                          const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                                                          D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_CreateRenderTargetView(dev, res, desc, h);
    view_record(h, res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN);
}

static void STDMETHODCALLTYPE hook_CreateDepthStencilView(ID3D12Device *dev, ID3D12Resource *res,
                                                          const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                                                          D3D12_CPU_DESCRIPTOR_HANDLE h) {
    real_CreateDepthStencilView(dev, res, desc, h);
    view_record(h, res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN);
}

/* The scene depth buffer: depth+stencil at the scene colour's size (found at the resolve). */
static BOOL is_scene_dsv(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const GameProfile *profile = game_profile_active();
    const ViewEntry *e = view_find(h.ptr);
    if (!profile || !e || !scene_color) {
        return FALSE;
    }
    if (!game_profile_is_jitter_depth(profile, e->format)) {
        return FALSE;
    }
    D3D12_RESOURCE_DESC d;
    scene_color->lpVtbl->GetDesc(scene_color, &d);
    return e->width == d.Width && e->height == d.Height;
}

#include "games/fh3/fh3_rear_scale.inc"

/* ---------------------------------------------------------------- list hooks */

static int world_jitter(float *x, float *y) {
    if (fh_post_dlaa && !fh_gate_off) return 0;
    return dlss_jitter(x, y);
}

static void apply_viewports(ID3D12GraphicsCommandList *cl, ListState *s) {
    float jx, jy;
    if (s->dsv_scene && s->num_vp && world_jitter(&jx, &jy)) {
        D3D12_VIEWPORT vp[4];
        memcpy(vp, s->vp, s->num_vp * sizeof(*vp));
        for (UINT i = 0; i < s->num_vp; ++i) {
            vp[i].TopLeftX += jx;
            vp[i].TopLeftY += jy;
        }
        real_RSSetViewports(cl, s->num_vp, vp);
        s->vp_jittered = TRUE;
        InterlockedIncrement(&fh_jit_applied);
    } else {
        if (s->num_vp) {
            fhr_set_viewports(cl, s->num_vp, s->vp, s->rear_scale, s->rear_geom);
        }
        s->vp_jittered = FALSE;
    }
}

/* The next frame's scene starts (or this frame is presented): the world gets its jitter again. */
static void fh_gate_open(void) {
    InterlockedExchange(&fh_post_dlaa, 0);
}

static HRESULT STDMETHODCALLTYPE hook_Reset(ID3D12GraphicsCommandList *cl, ID3D12CommandAllocator *a,
                                            ID3D12PipelineState *pso) {
    ListState *s = state_for(cl);
    if (s) {
        memset((char *)s + sizeof(s->list), 0, sizeof(*s) - sizeof(s->list));
        s->pso = pso;
    }
    return real_Reset(cl, a, pso);
}

static void STDMETHODCALLTYPE hook_SetPipelineState(ID3D12GraphicsCommandList *cl, ID3D12PipelineState *pso) {
    ListState *s = state_for(cl);
    if (s) {
        s->pso = pso;
    }
    real_SetPipelineState(cl, pso);
}

static void STDMETHODCALLTYPE hook_OMSetRenderTargets(ID3D12GraphicsCommandList *cl, UINT n,
                                                      const D3D12_CPU_DESCRIPTOR_HANDLE *rt, BOOL single,
                                                      const D3D12_CPU_DESCRIPTOR_HANDLE *ds) {
    real_OMSetRenderTargets(cl, n, rt, single, ds);
    ListState *s = state_for(cl);
    if (s) {
        s->num_rtv = n > 8 ? 8 : n;
        s->rtv_single = single;
        if (rt && n) {
            memcpy(s->rtv, rt, (single ? 1 : s->num_rtv) * sizeof(*rt));
        }
        s->has_dsv = ds != NULL;
        if (ds) {
            s->dsv = *ds;
        }
        BOOL scene = ds && is_scene_dsv(*ds);
        if (scene && fh_post_dlaa && !fh_in_dlaa) {
            /* After DLAA, binding the scene depth with the scene colour (or depth only) starts the next frame's scene.
               UI targets (bound with the scene depth too) keep the gate shut. */
            const ViewEntry *c = (n && rt) ? view_find(rt[0].ptr) : NULL;
            if (!n || (c && c->resource && c->resource == scene_color)) {
                fh_gate_open();
                if (s->num_vp && s->dsv_scene) apply_viewports(cl, s);
            }
        }
        BOOL old_geom = s->rear_geom;
        UINT rs = fhr_list_scale(s), old_rs = s->rear_scale > 1 ? s->rear_scale : 1;
        s->rear_scale = rs;
        if (scene != s->dsv_scene) {
            s->dsv_scene = scene;
            if (s->num_vp && (scene || s->vp_jittered)) {
                apply_viewports(cl, s);
            }
        }
        if (rs != old_rs || s->rear_geom != old_geom) { /* entering/leaving a scaled rear-view target: re-issue the game's viewports and scissors */
            if (s->num_vp && !s->dsv_scene) apply_viewports(cl, s);
            if (s->num_sc) fhr_set_scissors(cl, s->num_sc, s->sc, rs);
        }
    }
}

static void STDMETHODCALLTYPE hook_RSSetViewports(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_VIEWPORT *vp) {
    ListState *s = state_for(cl);
    if (!s || !n || !vp) {
        real_RSSetViewports(cl, n, vp);
        return;
    }
    s->num_vp = n > 4 ? 4 : n;
    memcpy(s->vp, vp, s->num_vp * sizeof(*vp));
    if (s->dsv_scene) {
        apply_viewports(cl, s);
    } else {
        fhr_set_viewports(cl, n, vp, s->rear_scale, s->rear_geom);
        s->vp_jittered = FALSE;
    }
}

static void STDMETHODCALLTYPE hook_RSSetScissorRects(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_RECT *r) {
    ListState *s = state_for(cl);
    if (s) {
        s->num_sc = n > 4 ? 4 : n;
        memcpy(s->sc, r, s->num_sc * sizeof(*r));
    }
    fhr_set_scissors(cl, n, r, s ? s->rear_scale : 1);
}

static void STDMETHODCALLTYPE hook_SetDescriptorHeaps(ID3D12GraphicsCommandList *cl, UINT n, ID3D12DescriptorHeap *const *h) {
    ListState *s = state_for(cl);
    if (s) {
        s->num_heaps = n > 2 ? 2 : n;
        memcpy(s->heaps, h, s->num_heaps * sizeof(*h));
    }
    real_SetDescriptorHeaps(cl, n, h);
}

static void STDMETHODCALLTYPE hook_SetComputeRootSignature(ID3D12GraphicsCommandList *cl, ID3D12RootSignature *rs) {
    ListState *s = state_for(cl);
    if (s) {
        s->compute_rs = rs;
    }
    real_SetComputeRootSignature(cl, rs);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootSignature(ID3D12GraphicsCommandList *cl, ID3D12RootSignature *rs) {
    ListState *s = state_for(cl);
    if (s) {
        s->tables_mask = 0;
        s->cbv_mask = 0;
        s->graphics_rs = rs;
    }
    real_SetGraphicsRootSignature(cl, rs);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList *cl, UINT index,
                                                                  D3D12_GPU_DESCRIPTOR_HANDLE base) {
    ListState *s = state_for(cl);
    if (s && index < 32) {
        s->tables[index] = base;
        s->tables_mask |= 1u << index;
    }
    real_SetGraphicsRootDescriptorTable(cl, index, base);
}

static void STDMETHODCALLTYPE hook_IASetPrimitiveTopology(ID3D12GraphicsCommandList *cl, D3D12_PRIMITIVE_TOPOLOGY t) {
    ListState *s = state_for(cl);
    if (s) s->topology = t;
    real_IASetPrimitiveTopology(cl, t);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList *cl, UINT index,
                                                                     D3D12_GPU_VIRTUAL_ADDRESS va) {
    ListState *s = state_for(cl);
    if (s && index < 64) {
        s->cbv[index] = va;
        if (va) s->cbv_mask |= 1ull << index;
        else s->cbv_mask &= ~(1ull << index);
    }
    real_SetGraphicsRootConstantBufferView(cl, index, va);
}

static void fh_record_clear(ID3D12Resource *res, float depth) {
    AcquireSRWLockExclusive(&fh_clear_lock);
    int slot = -1;
    for (int i = 0; i < 32; ++i) {
        if (fh_depth_clears[i].res == res) { slot = i; break; }
        if (slot < 0 && !fh_depth_clears[i].res) slot = i;
    }
    if (slot < 0) slot = (int)(((UINT_PTR)res >> 6) & 31);
    fh_depth_clears[slot].res = res;
    fh_depth_clears[slot].depth = depth;
    ReleaseSRWLockExclusive(&fh_clear_lock);
}

static int fh_clear_for(ID3D12Resource *res, float *depth) {
    int ok = 0;
    AcquireSRWLockShared(&fh_clear_lock);
    for (int i = 0; i < 32; ++i) {
        if (res && fh_depth_clears[i].res == res) { *depth = fh_depth_clears[i].depth; ok = 1; break; }
    }
    ReleaseSRWLockShared(&fh_clear_lock);
    return ok;
}

static void STDMETHODCALLTYPE hook_ClearDepthStencilView(ID3D12GraphicsCommandList *cl, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                                                         D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
                                                         UINT num_rects, const D3D12_RECT *rects) {
    if ((flags & D3D12_CLEAR_FLAG_DEPTH) && fh_engine()) {
        const ViewEntry *e = view_find(dsv.ptr);
        if (e && e->resource) {
            fh_record_clear(e->resource, depth);
            const GameProfile *profile = game_profile_active();
            if (profile && game_profile_is_jitter_depth(profile, e->format) && !num_rects) {
                union { float f; LONG l; } u;
                u.f = depth;
                InterlockedExchange(&fh_scene_clear_bits, u.l);
                InterlockedExchange(&fh_scene_clear_valid, 1);
            }
        }
    }
    real_ClearDepthStencilView(cl, dsv, flags, depth, stencil, num_rects, rects);
}

static void STDMETHODCALLTYPE hook_ResourceBarrier(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_RESOURCE_BARRIER *b) {
    if (engine_state() == ENGINE_FH) { /* back buffers, for the order watch (fh_order_note_draw) */
        for (UINT i = 0; i < n; ++i)
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_PRESENT)
                fh_note_present_barrier(b[i].Transition.pResource);
    }
    if (fhr_n > 0) fhr_barriers(n, b);
    ID3D12Resource *color = scene_color, *depth = scene_depth;
    if (color || depth) {
        for (UINT i = 0; i < n; ++i) {
            if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                continue;
            }
            if (b[i].Transition.pResource == color) {
                InterlockedExchange(&scene_color_state, (LONG)b[i].Transition.StateAfter);
            } else if (b[i].Transition.pResource == depth) {
                InterlockedExchange(&scene_depth_state, (LONG)b[i].Transition.StateAfter);
            }
        }
    }
    real_ResourceBarrier(cl, n, b);
}

void hooks_transition(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES from,
                      D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b;
    memset(&b, 0, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    real_ResourceBarrier(cl, 1, &b);
}

/* After DLSS has recorded its compute work into the game's list, put back what it changed. */
static void restore_after_dlss(ID3D12GraphicsCommandList *cl, ListState *s) {
    if (s->num_heaps) {
        real_SetDescriptorHeaps(cl, s->num_heaps, s->heaps);
    }
    if (s->compute_rs) {
        real_SetComputeRootSignature(cl, s->compute_rs);
    }
    for (UINT i = 0; i < 32; ++i) {
        if (s->tables_mask & (1u << i)) {
            real_SetGraphicsRootDescriptorTable(cl, i, s->tables[i]);
        }
    }
    real_SetPipelineState(cl, s->pso);
}

/* ---------------------------------------------------------------- MV target */

#define transition hooks_transition

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(ID3D12DescriptorHeap *heap, UINT index, UINT inc) {
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &h);
    h.ptr += (SIZE_T)index * inc;
    return h;
}

static int ensure_heaps(void) {
    if (rtv_heap) {
        return 1;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    memset(&hd, 0, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(g_device, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap))) {
        return 0;
    }
    rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return 1;
}

/* Called under mv_lock (exclusive). */
static int ensure_mv(UINT w, UINT h) {
    if (mv_tex && mv_w == w && mv_h == h) {
        return 1;
    }
    if (!g_device || !ensure_heaps()) {
        return 0;
    }
    if (mv_tex) {
        for (int i = 0; i < 16; ++i) {
            if (!retired[i]) {
                retired[i] = mv_tex;
                retired_at[i] = present_count;
                mv_tex = NULL;
                break;
            }
        }
        if (mv_tex) {
            return 0; /* nowhere to park the old one; try again later */
        }
    }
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
    rd.Format = DXGI_FORMAT_R32G32_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_CLEAR_VALUE cv;
    memset(&cv, 0, sizeof(cv));
    cv.Format = rd.Format;
    if (FAILED(ID3D12Device_CreateCommittedResource(g_device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv,
                                                    &IID_ID3D12Resource, (void **)&mv_tex))) {
        log_msg("motion-vector texture %ux%u creation failed", w, h);
        mv_tex = NULL;
        return 0;
    }
    ID3D12Resource_SetName(mv_tex, L"AzimuthDLAA MotionVectors");
    ID3D12Device_CreateRenderTargetView(g_device, mv_tex, NULL, cpu_handle(rtv_heap, 0, rtv_inc));
    mv_w = w;
    mv_h = h;
    fh_log("motion-vector texture %ux%u R32G32_FLOAT", w, h);
    return 1;
}

static volatile LONG fh_swap_w, fh_swap_h; /* swap chain size: the back buffers are learned from it */
static volatile LONG64 mv_seq;          /* motion-vector passes recorded */
static LONG64 dlss_mv_seq;                /* the motion-vector pass the last DLSS dispatch used */

static void record_mv_pass(ID3D12GraphicsCommandList *cl, ListState *s, ID3D12PipelineState *variant,
                           UINT vc, UINT ic, UINT sv, UINT si) {
    const GameProfile *profile = game_profile_active();
    if (!profile) {
        return;
    }
    UINT w = (UINT)(s->vp[0].Width * profile->mv_resolution_scale + 0.5f);
    UINT h = (UINT)(s->vp[0].Height * profile->mv_resolution_scale + 0.5f);
    AcquireSRWLockExclusive(&mv_lock);
    if (ensure_mv(w, h)) {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_handle(rtv_heap, 0, rtv_inc);
        D3D12_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
        D3D12_RECT sc = {0, 0, (LONG)w, (LONG)h};
        transition(cl, mv_tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        real_SetPipelineState(cl, variant);
        real_OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
        real_RSSetViewports(cl, 1, &vp);
        real_RSSetScissorRects(cl, 1, &sc);
        real_DrawInstanced(cl, vc, ic, sv, si);
        transition(cl, mv_tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        /* Restore the game's state exactly as it set it. */
        real_SetPipelineState(cl, s->pso);
        real_OMSetRenderTargets(cl, s->num_rtv, s->num_rtv ? s->rtv : NULL, s->rtv_single,
                                s->has_dsv ? &s->dsv : NULL);
        apply_viewports(cl, s);
        if (s->num_sc) {
            fhr_set_scissors(cl, s->num_sc, s->sc, s->rear_scale);
        }
        InterlockedIncrement64(&mv_seq);
        static int once;
        if (!once) {
            once = 1;
            fh_log("first full-resolution motion-vector pass recorded (%ux%u)", w, h);
        }
    }
    ReleaseSRWLockExclusive(&mv_lock);
}

static void record_mv_pass_indexed(ID3D12GraphicsCommandList *cl, ListState *s, ID3D12PipelineState *variant,
                                   UINT index_count, UINT instance_count, UINT start_index,
                                   INT base_vertex, UINT start_instance) {
    const GameProfile *profile = game_profile_active();
    if (!profile) {
        return;
    }
    UINT w = (UINT)(s->vp[0].Width * profile->mv_resolution_scale + 0.5f);
    UINT h = (UINT)(s->vp[0].Height * profile->mv_resolution_scale + 0.5f);
    AcquireSRWLockExclusive(&mv_lock);
    if (ensure_mv(w, h)) {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_handle(rtv_heap, 0, rtv_inc);
        D3D12_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
        D3D12_RECT sc = {0, 0, (LONG)w, (LONG)h};
        transition(cl, mv_tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        real_SetPipelineState(cl, variant);
        real_OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
        real_RSSetViewports(cl, 1, &vp);
        real_RSSetScissorRects(cl, 1, &sc);
        real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
        transition(cl, mv_tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        real_SetPipelineState(cl, s->pso);
        real_OMSetRenderTargets(cl, s->num_rtv, s->num_rtv ? s->rtv : NULL, s->rtv_single,
                                s->has_dsv ? &s->dsv : NULL);
        apply_viewports(cl, s);
        if (s->num_sc) {
            fhr_set_scissors(cl, s->num_sc, s->sc, s->rear_scale);
        }
        InterlockedIncrement64(&mv_seq);
        static int once;
        if (!once) {
            once = 1;
            fh_log("motion-vector replay using indexed draw");
        }
    }
    ReleaseSRWLockExclusive(&mv_lock);
}

/* ---------------------------------------------------------------- FH upload-buffer map
   Lets the FH3 mirror search read the constants the game wrote for a draw (root CBV -> mapped
   upload memory), the same technique the FM5/FM6 engines use. Pass-through in FM games. */
typedef struct {
    ID3D12Resource *resource;
    D3D12_GPU_VIRTUAL_ADDRESS gpu;
    UINT64 size;
    void *mapped;
} FhBuffer;
#define FH_MAX_BUFFERS 16384
static FhBuffer fh_buffers[FH_MAX_BUFFERS];
static volatile LONG fh_buffer_count;
static SRWLOCK fh_buffer_lock = SRWLOCK_INIT;

static void fh_buffer_set_mapped(ID3D12Resource *res, void *mapped) {
    AcquireSRWLockExclusive(&fh_buffer_lock);
    for (LONG i = fh_buffer_count - 1; i >= 0; --i) {
        if (fh_buffers[i].resource == res) {
            fh_buffers[i].mapped = mapped;
            break;
        }
    }
    ReleaseSRWLockExclusive(&fh_buffer_lock);
}

static HRESULT STDMETHODCALLTYPE hook_ResourceMap(ID3D12Resource *res, UINT sub, const D3D12_RANGE *range, void **data) {
    HRESULT hr = real_ResourceMap(res, sub, range, data);
    if (SUCCEEDED(hr) && sub == 0 && data && *data && fh_engine()) fh_buffer_set_mapped(res, *data);
    return hr;
}

static void STDMETHODCALLTYPE hook_ResourceUnmap(ID3D12Resource *res, UINT sub, const D3D12_RANGE *written) {
    if (sub == 0 && fh_engine()) fh_buffer_set_mapped(res, NULL); /* never read an unmapped pointer */
    real_ResourceUnmap(res, sub, written);
}

static void fh_buffer_record(ID3D12Resource *res, const D3D12_RESOURCE_DESC *desc, D3D12_HEAP_TYPE type) {
    if (!res || !desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || type != D3D12_HEAP_TYPE_UPLOAD) return;
    patch_slot(VT_SLOT(res, ID3D12ResourceVtbl, Map), (void *)hook_ResourceMap, (void **)&real_ResourceMap);
    patch_slot(VT_SLOT(res, ID3D12ResourceVtbl, Unmap), (void *)hook_ResourceUnmap, (void **)&real_ResourceUnmap);
    D3D12_GPU_VIRTUAL_ADDRESS gpu = res->lpVtbl->GetGPUVirtualAddress(res);
    AcquireSRWLockExclusive(&fh_buffer_lock);
    LONG n = fh_buffer_count, slot = -1;
    for (LONG i = 0; i < n; ++i) {
        if (fh_buffers[i].resource == res) { slot = i; break; }
    }
    if (slot < 0 && n < FH_MAX_BUFFERS) {
        slot = n;
        fh_buffer_count = n + 1;
    }
    if (slot >= 0) {
        fh_buffers[slot].resource = res;
        fh_buffers[slot].gpu = gpu;
        fh_buffers[slot].size = desc->Width;
        fh_buffers[slot].mapped = NULL;
    }
    ReleaseSRWLockExclusive(&fh_buffer_lock);
}

static int fh_read_gpu(D3D12_GPU_VIRTUAL_ADDRESS va, void *dst, UINT64 size) {
    int ok = 0;
    AcquireSRWLockShared(&fh_buffer_lock);
    for (LONG i = fh_buffer_count - 1; i >= 0; --i) {
        const FhBuffer *b = &fh_buffers[i];
        if (b->gpu && va >= b->gpu && va < b->gpu + b->size) {
            UINT64 off = va - b->gpu;
            if (b->mapped && size <= b->size - off) {
                memcpy(dst, (const BYTE *)b->mapped + off, (SIZE_T)size);
                ok = 1;
            }
            break;
        }
    }
    ReleaseSRWLockShared(&fh_buffer_lock);
    return ok;
}

static HRESULT STDMETHODCALLTYPE hook_CreateCommittedResource(ID3D12Device *dev, const D3D12_HEAP_PROPERTIES *hp,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES initial,
        const D3D12_CLEAR_VALUE *clear, REFIID riid, void **out) {
    int rear = fhr_match(desc);
    if (rear >= 2) { /* FH3 rear-view mirror target: created larger (see fh3_rear_scale.inc) */
        D3D12_RESOURCE_DESC big;
        fhr_scaled_desc(desc, &big, rear);
        HRESULT bhr = real_CreateCommittedResource(dev, hp, flags, &big, initial, clear, riid, out);
        if (SUCCEEDED(bhr)) { fhr_add(out, desc, initial, "committed", rear); return bhr; }
        log_msg("FH3 mirror: scaled committed resource failed 0x%08lx; normal size used", bhr);
    }
    HRESULT hr = real_CreateCommittedResource(dev, hp, flags, desc, initial, clear, riid, out);
    if (SUCCEEDED(hr) && out && *out && fhr_n > 0) fhr_forget((ID3D12Resource *)*out);
    if (rear == 1 && SUCCEEDED(hr) && out && *out) fhr_add(out, desc, initial, "tracked, committed", 1); /* FH2 rear view */
    if (SUCCEEDED(hr) && out && *out && desc && hp && fh_engine()) {
        ID3D12Resource *res = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12Resource, (void **)&res))) {
            fh_buffer_record(res, desc, hp->Type);
            ID3D12Resource_Release(res);
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_CreatePlacedResource(ID3D12Device *dev, ID3D12Heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE *clear,
        REFIID riid, void **out) {
    int rear = fhr_match(desc);
    if (rear >= 2) { /* FH3 rear-view mirror target: a larger committed resource replaces the placed one */
        D3D12_RESOURCE_DESC big;
        fhr_scaled_desc(desc, &big, rear);
        D3D12_HEAP_PROPERTIES hp;
        memset(&hp, 0, sizeof(hp));
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        HRESULT bhr = real_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &big, initial, clear, riid, out);
        if (SUCCEEDED(bhr)) { fhr_add(out, desc, initial, "placed -> committed", rear); return bhr; }
        log_msg("FH3 mirror: scaled replacement for a placed resource failed 0x%08lx; normal size used", bhr);
    }
    HRESULT hr = real_CreatePlacedResource(dev, heap, offset, desc, initial, clear, riid, out);
    if (SUCCEEDED(hr) && out && *out && fhr_n > 0) fhr_forget((ID3D12Resource *)*out);
    if (rear == 1 && SUCCEEDED(hr) && out && *out) fhr_add(out, desc, initial, "tracked, placed", 1); /* FH2 rear view */
    if (SUCCEEDED(hr) && out && *out && desc && heap && fh_engine()) {
        D3D12_HEAP_DESC hd;
        heap->lpVtbl->GetDesc(heap, &hd);
        ID3D12Resource *res = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12Resource, (void **)&res))) {
            fh_buffer_record(res, desc, hd.Properties.Type);
            ID3D12Resource_Release(res);
        }
    }
    return hr;
}

/* ---------------------------------------------------------------- FH camera helpers */
static int fh_finite16(const float *m) {
    for (int i = 0; i < 16; ++i) {
        if (!(m[i] == m[i]) || m[i] > 1.0e20f || m[i] < -1.0e20f) return 0;
    }
    return 1;
}

/* 1 = rotation in the upper-left 3x3 and translation in the 4th row, 2 = translation in the 4th column. */
static int fh_view_layout(const float *m) {
    if (!fh_finite16(m)) return 0;
    for (int i = 0; i < 3; ++i) {
        float len = m[i * 4] * m[i * 4] + m[i * 4 + 1] * m[i * 4 + 1] + m[i * 4 + 2] * m[i * 4 + 2];
        if (fabsf(len - 1.0f) > 0.02f) return 0;
        for (int j = i + 1; j < 3; ++j) {
            float d = m[i * 4] * m[j * 4] + m[i * 4 + 1] * m[j * 4 + 1] + m[i * 4 + 2] * m[j * 4 + 2];
            if (fabsf(d) > 0.02f) return 0;
        }
    }
    if (fabsf(m[15] - 1.0f) > 1.0e-3f) return 0;
    if (fabsf(m[3]) < 1.0e-5f && fabsf(m[7]) < 1.0e-5f && fabsf(m[11]) < 1.0e-5f) return 1;
    if (fabsf(m[12]) < 1.0e-5f && fabsf(m[13]) < 1.0e-5f && fabsf(m[14]) < 1.0e-5f) return 2;
    return 0;
}

/* ---------------------------------------------------------------- FH dispatch point / depth convention */

/* FH2 and FH3 both draw the MV pass after the resolve (measured in the motion tests: same-list order in FH3,
   camera match in FH2), so DLAA always waits for the MV pass unless deferral is suspended (no MV passes). */
static volatile LONG fh_defer_late; /* the MV pass comes after the first draw into the back buffer: waiting for it is too late */
static int fh_defer_to_mv(void) {
    return !fh_defer_late;
}

/* Order watch. Car meets (and similar scenes) present the picture before this frame's MV pass has run, so a DLAA
   dispatched after the MV pass would write into an image that has already been shown: no antialiasing at all. The
   back buffers are learned from the transitions to PRESENT; a draw into one between the resolve and the next MV
   pass marks the frame "late". Three late frames in a row switch to resolve-time dispatch, three on-time frames
   switch back.
   FH2 car meets also run a full-screen post pass that reads the scene colour between the resolve and the MV pass:
   DLAA after the MV pass then lands after the picture has been built from the scene colour. Such a scene read
   counts as "late" too (FH2 only, see games/fh2/fh2_order.inc). */
static ID3D12Resource *fh_bb_res[4];
static volatile LONG fh_order_watch, fh_order_bb, fh_order_sr;
static LONG fh_late_run, fh_ontime_run;

static void fh_order_note_scene_read(void) {
    if (fh_order_watch && !fh_in_dlaa) { InterlockedExchange(&fh_order_sr, 1); InterlockedExchange(&fh_order_bb, 1); }
}

static void fh_order_note_draw(const ListState *s) {
    if (!s->num_rtv) return;
    const ViewEntry *rt = view_find(s->rtv[0].ptr);
    if (!rt || !rt->resource) return;
    for (int i = 0; i < 4; ++i)
        if (fh_bb_res[i] == rt->resource) { if (fh_order_watch) InterlockedExchange(&fh_order_bb, 1); return; }
}

static int fh_depth_inverted(void) {
    static int last = -1;
    static const char *last_why;
    const char *why;
    int inv;
    float c;
    if (scene_depth && fh_clear_for(scene_depth, &c)) { inv = c < 0.5f; why = inv ? "AUTO: DLAA depth cleared to 0 (reverse-Z)" : "AUTO: DLAA depth cleared to 1"; }
    else if (fh_scene_clear_valid) {
        union { float f; LONG l; } u;
        u.l = fh_scene_clear_bits;
        inv = u.f < 0.5f;
        why = inv ? "AUTO: scene depth cleared to 0 (reverse-Z)" : "AUTO: scene depth cleared to 1";
    } else if (fh_func_greater + fh_func_less >= 16) {
        inv = fh_func_greater > fh_func_less;
        why = inv ? "AUTO: depth-writing PSOs mostly GREATER (reverse-Z)" : "AUTO: depth-writing PSOs mostly LESS";
    } else { inv = 0; why = "AUTO: no evidence yet, normal"; }
    if (inv != last || why != last_why) {
        last = inv;
        last_why = why;
        log_msg("FH depth convention -> %s (%s; pso votes greater=%ld less=%ld)", inv ? "INVERTED" : "normal", why,
                fh_func_greater, fh_func_less);
    }
    return inv;
}

static BOOL note_scene_resources(ListState *s) {
    const GameProfile *profile = game_profile_active();
    if (!profile || !s->num_rtv || !s->has_dsv) {
        return FALSE;
    }
    const ViewEntry *c = view_find(s->rtv[0].ptr), *d = view_find(s->dsv.ptr);
    if (!c || !d || !c->resource || !d->resource) {
        static int warned;
        if (!warned++) {
            log_msg("scene resolve: render-target/depth views not in the view map");
        }
        return FALSE;
    }
    if ((profile->resolve_rtv_format != DXGI_FORMAT_UNKNOWN && c->format != profile->resolve_rtv_format) ||
        (profile->resolve_dsv_format != DXGI_FORMAT_UNKNOWN && d->format != profile->resolve_dsv_format)) {
        static LONG format_warned;
        if (!InterlockedExchange(&format_warned, 1)) {
            log_msg("%s resolve format mismatch: color=%d expected=%d depth=%d expected=%d; DLAA capture skipped",
                    profile->name, (int)c->format, (int)profile->resolve_rtv_format,
                    (int)d->format, (int)profile->resolve_dsv_format);
        }
        return FALSE;
    }
    if (c->resource != scene_color || d->resource != scene_depth) {
        scene_color = c->resource;
        scene_depth = d->resource;
        if (profile->capture_sets_write_states) {
            InterlockedExchange(&scene_color_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            InterlockedExchange(&scene_depth_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        }
        InterlockedExchange(&fh_scene_w, (LONG)c->width);
        InterlockedExchange(&fh_scene_h, (LONG)c->height);
        static UINT logged_w, logged_h;
        if (logged_w != c->width || logged_h != c->height) {
            logged_w = c->width;
            logged_h = c->height;
            log_msg("%s scene resources captured at %ux%u", profile->name, c->width, c->height);
        }
    }
    return TRUE;
}

/* Once per scene frame, from run_dlss: old motion-vector textures are released 8 frames after they
   were replaced, when the GPU is done with them. This used to be counted in a Present hook, but
   the Steam overlay hooks Present too, and with both of them on the swap chain's vtable the game
   crashed as it started, launched from Steam (the overlay's Present calling itself until the stack
   overflowed). Nothing else here needs Present. */
static void count_frame(void) {
    /* Do not drive DLSS temporal state from Present. Azimuth may own multiple
       swap chains and their Presents are not a reliable scene-frame boundary.
       run_dlss() now updates jitter_live directly from the DLAA evaluation result. */

    InterlockedIncrement64(&present_count);
    AcquireSRWLockExclusive(&mv_lock);
    for (int i = 0; i < 16; ++i) {
        if (retired[i] && present_count - retired_at[i] > 8) {
            ID3D12Resource_Release(retired[i]);
            retired[i] = NULL;
        }
    }
    ReleaseSRWLockExclusive(&mv_lock);
}

static void run_dlss(ID3D12GraphicsCommandList *cl, ListState *s) {
    LONG64 seq = mv_seq;
    static LONG stale_resolves;
#define fallback_active fh_fallback_active
    int fallback = 0;

    count_frame();
    if (!dlss_enabled() || !scene_color || !scene_depth || !mv_tex) {
        return;
    }

    if (seq == dlss_mv_seq) {
        LONG n = InterlockedIncrement(&stale_resolves);
        /* Some game states keep running the scene resolve while the velocity pass stops.
           Never feed stale vectors back into DLSS. After two consecutive resolves with
           no fresh MV pass, switch to a history-reset fallback: zero vectors, no
           temporal jitter, and a reset on every frame. */
        if (n < 2) {
            return;
        }
        fallback = 1;
        if (!InterlockedExchange(&fallback_active, 1)) {
            fh_log("DLSS pause/photo fallback active: no fresh MV pass; using zero motion vectors, jitter and history kept");
        }
    } else {
        InterlockedExchange(&stale_resolves, 0);
        if (InterlockedExchange(&fallback_active, 0)) {
            fh_log("DLSS fresh motion vectors resumed; leaving pause/photo fallback");
        }
        dlss_mv_seq = seq;
    }


    /* DLSS records through the same (hooked) list methods, so keep the game's view of the list
       and of the scene resources' states, and put both back afterwards. */
    ListState saved = *s;
    LONG color_state = scene_color_state, depth_state = scene_depth_state;
    AcquireSRWLockShared(&mv_lock);
    InterlockedIncrement(&fh_in_dlaa);

    if (fallback) {
        /* R32G32_FLOAT zero motion is valid for a disconnected/static frame.  Clear the
           texture instead of reusing the last gameplay vectors. */
        const FLOAT zero[4] = {0, 0, 0, 0};
        D3D12_CPU_DESCRIPTOR_HANDLE mv_rtv = cpu_handle(rtv_heap, 0, rtv_inc);
        transition(cl, mv_tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl, mv_rtv, zero, 0, NULL);
        transition(cl, mv_tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        /* dlss_end_frame(0) below forces reset and keeps jitter disabled. */
    }

    /* FH3: mirror pixels keep their own (mirror DLAA) image */
    ID3D12Resource *mirror_mask = fhd_mask_begin(cl);
    int ok = dlss_run(cl, scene_color, (D3D12_RESOURCE_STATES)color_state, scene_depth,
                     (D3D12_RESOURCE_STATES)depth_state, mv_tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                     fh_depth_inverted(), mirror_mask);
    fhd_mask_end(cl, mirror_mask);
    InterlockedDecrement(&fh_in_dlaa);
    ReleaseSRWLockShared(&mv_lock);
    InterlockedExchange(&scene_color_state, color_state);
    InterlockedExchange(&scene_depth_state, depth_state);
    *s = saved;
    restore_after_dlss(cl, s);

    /* In normal gameplay, a successful DLAA evaluation enables next-frame jitter.
       Fallback frames deliberately remain disconnected from history: dlss_end_frame(0)
       keeps reset asserted and suppresses camera jitter until fresh MVs return. */
    /* Fallback (no MV pass: static or special cameras such as the car meets): keep the jitter and the history with zero
       vectors, so the image still gets antialiased. Only the first fallback frame resets the history. */
    static LONG fallback_frames;
    if (!fallback) fallback_frames = 0;
    int keep = !fallback || ++fallback_frames > 1;
    dlss_end_frame((keep && ok) ? 1 : 0);
    /* Everything still to come this frame lands on top of the DLAA picture: no world jitter until the next frame. */
    if (ok && !fh_presented) {
        InterlockedExchange(&fh_post_dlaa, 1);
        InterlockedExchange(&fh_gate_cycle, keep ? 1 : 0);
        InterlockedExchange(&fh_jit_applied, 0);
        if (s->vp_jittered && s->num_vp) apply_viewports(cl, s);
    }
}

typedef HRESULT(WINAPI *PFN_SerializeRS)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);

#include "games/fh3/fh3_mirror.inc"
#include "games/fh3/fh3_mirror_dlaa.inc"
#include "games/fh2/fh2_order.inc"

static void fh_note_present_barrier(ID3D12Resource *r) {
    if (!r || !fh_swap_w) return;
    for (int i = 0; i < 4; ++i) if (fh_bb_res[i] == r) { InterlockedExchange(&fh_presented, 1); fh_gate_open(); return; }
    D3D12_RESOURCE_DESC d;
    r->lpVtbl->GetDesc(r, &d);
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != (UINT64)fh_swap_w || d.Height != (UINT)fh_swap_h) return;
    for (int i = 0; i < 4; ++i) if (!fh_bb_res[i]) { fh_bb_res[i] = r; InterlockedExchange(&fh_presented, 1); fh_gate_open(); return; }
}

/* Resolve: DLAA waits for this frame's MV pass (FH2/FH3 draw it after the resolve, see fh_defer_to_mv).
   FH2 records the MV pass in a different command list from the resolve, so the wait is global:
   the next MV pass in any list dispatches DLAA on that list. If a frame has no MV pass (pause,
   menus, photo mode) the deferral is missed; after two misses it is suspended until MV passes
   return, and those frames go through the resolve path (with its zero-MV fallback). */

static void fh_resolve_point(ID3D12GraphicsCommandList *cl, ListState *s, BOOL scene_ok) {
    InterlockedIncrement64(&fh_frame);
    if (!scene_ok) return;
    InterlockedExchange(&fh_presented, 0);
    if (!fh_gate_off) {
        /* This frame's scene was drawn while the gate was still closed (its start was not seen, or no scene draw got
           the jitter). Three such frames in a row turn the gate off, so the world always keeps its jitter. */
        LONG closed = InterlockedExchange(&fh_post_dlaa, 0);
        LONG cycle = InterlockedExchange(&fh_gate_cycle, 0);
        LONG jittered = InterlockedExchange(&fh_jit_applied, 0);
        if (closed || (cycle && !jittered && !fh_fallback_active && dlss_enabled())) {
            if (InterlockedIncrement(&fh_gate_misses) >= 3 && !InterlockedExchange(&fh_gate_off, 1))
                log_msg("FH jitter gate: next frame's scene start not seen after DLAA; gate off (UI may shake)");
        } else {
            InterlockedExchange(&fh_gate_misses, 0);
        }
    }
    InterlockedExchange(&fh_order_bb, 0);
    InterlockedExchange(&fh_order_sr, 0);
    InterlockedExchange(&fh_order_watch, 1);
    if (InterlockedExchange(&fh_defer_outstanding, 0)) {
        /* The previous frame's deferred dispatch never found its MV pass. */
        InterlockedIncrement64(&fh_defer_missed_total);
        if (InterlockedIncrement(&fh_defer_misses) >= 2 && !InterlockedExchange(&fh_defer_suspended, 1)) {
            fh_log("FH order: no MV pass after the resolve (pause/menu?); resolve-time dispatch until MV passes return");
        }
        run_dlss(cl, s);
        return;
    }
    if (fh_defer_to_mv() && !fh_defer_suspended) {
        InterlockedExchange(&fh_defer_outstanding, 1);
        return;
    }
    run_dlss(cl, s);
}

static void fh_after_mv_replay(ID3D12GraphicsCommandList *cl, ListState *s) {
    if (InterlockedExchange(&fh_order_watch, 0)) {
        if (fh_order_bb) {
            fh_ontime_run = 0;
            if (++fh_late_run == 3 && !InterlockedExchange(&fh_defer_late, 1))
                fh_log(fh_order_sr ? "FH order: a post pass reads the scene colour before the MV pass (car meet?); DLAA at the resolve until the order is normal again"
                                   : "FH order: the picture is presented before the MV pass (car meet?); DLAA at the resolve until the order is normal again");
        } else {
            fh_late_run = 0;
            if (++fh_ontime_run == 3 && InterlockedExchange(&fh_defer_late, 0))
                fh_log("FH order: MV pass is ahead of the picture again; DLAA after the MV pass");
        }
    }
    InterlockedExchange(&fh_defer_misses, 0);
    if (InterlockedExchange(&fh_defer_suspended, 0)) fh_log("FH order: MV passes are back; DLAA after the MV pass again");
    if (InterlockedExchange(&fh_defer_outstanding, 0)) {
        LONG64 n = InterlockedIncrement64(&fh_defer_dispatched);
        if (n == 1 || (n % 3600) == 0)
            fh_log("FH: DLAA dispatched after the MV pass (same-frame motion vectors) n=%lld missed=%lld", n, fh_defer_missed_total);
        run_dlss(cl, s);
    }
}

static void STDMETHODCALLTYPE hook_DrawInstanced(ID3D12GraphicsCommandList *cl, UINT vc, UINT ic, UINT sv, UINT si) {
    ListState *s = state_for(cl);
    ID3D12PipelineState *variant = NULL;
    int role = s ? pso_lookup(s->pso, &variant) : ROLE_NONE;
    if (role == ROLE_RESOLVE && s) {
        BOOL scene_ok = note_scene_resources(s);
        real_DrawInstanced(cl, vc, ic, sv, si);
        fh_resolve_point(cl, s, scene_ok);
        return;
    } else if (role == ROLE_MV && variant && s && s->num_vp) {
        record_mv_pass(cl, s, variant, vc, ic, sv, si);
        fh_after_mv_replay(cl, s);
    } else if (s) {
        fh_order_note_draw(s);
        fh2_order_note_draw(s, 0, vc);
        int mf = fh_mirror_draw(cl, s, 0, vc, ic);
        real_DrawInstanced(cl, vc, ic, sv, si);
        if (mf & FHM_MASK) fhd_mask_replay(cl, s, 0, vc, ic, sv, 0, si);
        return;
    }
    real_DrawInstanced(cl, vc, ic, sv, si);
}

static void STDMETHODCALLTYPE hook_DrawIndexedInstanced(ID3D12GraphicsCommandList *cl, UINT index_count,
                                                        UINT instance_count, UINT start_index,
                                                        INT base_vertex, UINT start_instance) {
    ListState *s = state_for(cl);
    ID3D12PipelineState *variant = NULL;
    int role = s ? pso_lookup(s->pso, &variant) : ROLE_NONE;
    if (role == ROLE_RESOLVE && s) {
        const GameProfile *profile = game_profile_active();
        BOOL scene_ok = note_scene_resources(s);
        if (profile && profile->dispatch_indexed_resolve) {
            real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
            fh_resolve_point(cl, s, scene_ok);
            return;
        }
    } else if (role == ROLE_MV && variant && s && s->num_vp) {
        record_mv_pass_indexed(cl, s, variant, index_count, instance_count, start_index, base_vertex, start_instance);
        fh_after_mv_replay(cl, s);
    } else if (s) {
        fh_order_note_draw(s);
        int mf = fh_mirror_draw(cl, s, 1, index_count, instance_count);
        real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
        if (mf & FHM_MASK) fhd_mask_replay(cl, s, 1, index_count, instance_count, start_index, base_vertex, start_instance);
        return;
    }
    real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
}

/* ---------------------------------------------------------------- device hooks */

static void hook_command_list(ID3D12GraphicsCommandList *cl) {
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, Reset), (void *)hook_Reset, (void **)&real_Reset);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetPipelineState), (void *)hook_SetPipelineState, (void **)&real_SetPipelineState);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, OMSetRenderTargets), (void *)hook_OMSetRenderTargets, (void **)&real_OMSetRenderTargets);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, RSSetViewports), (void *)hook_RSSetViewports, (void **)&real_RSSetViewports);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, RSSetScissorRects), (void *)hook_RSSetScissorRects, (void **)&real_RSSetScissorRects);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, DrawInstanced), (void *)hook_DrawInstanced, (void **)&real_DrawInstanced);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, DrawIndexedInstanced), (void *)hook_DrawIndexedInstanced, (void **)&real_DrawIndexedInstanced);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, ResourceBarrier), (void *)hook_ResourceBarrier, (void **)&real_ResourceBarrier);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetDescriptorHeaps), (void *)hook_SetDescriptorHeaps, (void **)&real_SetDescriptorHeaps);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRootSignature), (void *)hook_SetComputeRootSignature, (void **)&real_SetComputeRootSignature);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootSignature), (void *)hook_SetGraphicsRootSignature, (void **)&real_SetGraphicsRootSignature);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootDescriptorTable), (void *)hook_SetGraphicsRootDescriptorTable, (void **)&real_SetGraphicsRootDescriptorTable);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootConstantBufferView), (void *)hook_SetGraphicsRootConstantBufferView, (void **)&real_SetGraphicsRootConstantBufferView);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, IASetPrimitiveTopology), (void *)hook_IASetPrimitiveTopology, (void **)&real_IASetPrimitiveTopology);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, ClearDepthStencilView), (void *)hook_ClearDepthStencilView, (void **)&real_ClearDepthStencilView);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, CopyResource), (void *)hook_CopyResource, (void **)&real_CopyResource);
}

static HRESULT STDMETHODCALLTYPE hook_CreateCommandList(ID3D12Device *dev, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                                        ID3D12CommandAllocator *alloc, ID3D12PipelineState *pso,
                                                        REFIID riid, void **out) {
    HRESULT hr = real_CreateCommandList(dev, mask, type, alloc, pso, riid, out);
    if (SUCCEEDED(hr) && out && *out && type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ID3D12GraphicsCommandList *cl = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12GraphicsCommandList, (void **)&cl))) {
            hook_command_list(cl);
            ListState *s = state_for(cl);
            if (s) {
                s->pso = pso;
            }
            ID3D12GraphicsCommandList_Release(cl);
        }
    }
    return hr;
}

static HRESULT WINAPI hook_D3D12CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void **out) {
    HRESULT hr = real_D3D12CreateDevice(adapter, fl, riid, out);
    if (SUCCEEDED(hr) && out && *out) fm6_device_created(*out); /* FM6 engine: dormant once another game claims the process */
    if (SUCCEEDED(hr) && out && *out) fm5_device_created(*out); /* FM5 engine: dormant once another game claims the process */
    if (SUCCEEDED(hr) && out && *out && !g_device) {
        ID3D12Device *dev = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12Device, (void **)&dev))) {
            g_device = dev; /* keep the reference for the process lifetime */
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateGraphicsPipelineState), (void *)hook_CreateGraphicsPipelineState, (void **)&real_CreateGraphicsPipelineState);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateCommandList), (void *)hook_CreateCommandList, (void **)&real_CreateCommandList);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateRenderTargetView), (void *)hook_CreateRenderTargetView, (void **)&real_CreateRenderTargetView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateDepthStencilView), (void *)hook_CreateDepthStencilView, (void **)&real_CreateDepthStencilView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateCommittedResource), (void *)hook_CreateCommittedResource, (void **)&real_CreateCommittedResource);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreatePlacedResource), (void *)hook_CreatePlacedResource, (void **)&real_CreatePlacedResource);
            patch_slot(VT_SLOT(dev, ID3D12Device1Vtbl, CreatePipelineLibrary), (void *)hook_CreatePipelineLibrary, (void **)&real_CreatePipelineLibrary);
            /* FH3 mirror search: descriptor and root-signature tracking (pass-through outside FH3). */
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateShaderResourceView), (void *)hook_CreateShaderResourceView, (void **)&real_CreateShaderResourceView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateConstantBufferView), (void *)hook_CreateConstantBufferView, (void **)&real_CreateConstantBufferView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateUnorderedAccessView), (void *)hook_CreateUnorderedAccessView, (void **)&real_CreateUnorderedAccessView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CopyDescriptors), (void *)hook_CopyDescriptors, (void **)&real_CopyDescriptors);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CopyDescriptorsSimple), (void *)hook_CopyDescriptorsSimple, (void **)&real_CopyDescriptorsSimple);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateRootSignature), (void *)hook_CreateRootSignature, (void **)&real_CreateRootSignature);
            dlss_init(dev);
            log_msg("D3D12 device hooked");
        }
    }
    return hr;
}

/* ---------------------------------------------------------------- hotkey */

static void poll_f11(void) {
    static SHORT last;
    SHORT now = GetAsyncKeyState(VK_F11) & 0x8000;
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) {
        GetWindowThreadProcessId(fg, &pid);
    }
    if (pid != GetCurrentProcessId()) {
        last = now;
        return;
    }
    if (now && !last) {
        dlss_toggle();
    }
    last = now;
}

static void poll_preset_key(void) {
    static SHORT last;
    SHORT now = GetAsyncKeyState(VK_F7) & 0x8000;
    int chord = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) {
        GetWindowThreadProcessId(fg, &pid);
    }
    if (pid != GetCurrentProcessId()) {
        last = now;
        return;
    }
    if (now && !last && chord) {
        dlss_cycle_preset();
    }
    last = now;
}

static volatile LONG hotkey_thread_started;

static DWORD WINAPI hotkey_thread_main(LPVOID unused) {
    (void)unused;
    for (;;) {
        poll_f11();
        poll_preset_key();
        Sleep(10);
    }
}

static void ensure_hotkey_thread(void) {
    if (InterlockedCompareExchange(&hotkey_thread_started, 1, 0) != 0) {
        return;
    }
    HANDLE thread = CreateThread(NULL, 0, hotkey_thread_main, NULL, 0, NULL);
    if (!thread) {
        InterlockedExchange(&hotkey_thread_started, 0);
        log_msg("F11 hotkey thread failed to start (error %lu)", GetLastError());
        return;
    }
    CloseHandle(thread);
}

/* ---------------------------------------------------------------- swap chain */

static HRESULT STDMETHODCALLTYPE hook_CreateSwapChainForHwnd(IDXGIFactory2 *f, IUnknown *device, HWND hwnd,
                                                             const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs,
                                                             IDXGIOutput *out, IDXGISwapChain1 **sc) {
    HRESULT hr = real_CreateSwapChainForHwnd(f, device, hwnd, desc, fs, out, sc);
    if (SUCCEEDED(hr) && sc && *sc) fm6_swapchain_created(device, hwnd, desc, *sc);
    if (SUCCEEDED(hr) && sc && *sc) fm5_swapchain_created(device, hwnd, desc, *sc);
    if (SUCCEEDED(hr) && sc && *sc) {
        if (desc->Width && desc->Height) {
            InterlockedExchange(&fh_swap_w, (LONG)desc->Width);
            InterlockedExchange(&fh_swap_h, (LONG)desc->Height);
        }
        ensure_hotkey_thread();
        log_msg("swap chain %ux%u format %d hooked", desc->Width, desc->Height, (int)desc->Format);
    }
    return hr;
}

static void hook_factory(void *factory) {
    IDXGIFactory2 *f2 = NULL;
    if (factory && SUCCEEDED(IUnknown_QueryInterface((IUnknown *)factory, &IID_IDXGIFactory2, (void **)&f2))) {
        patch_slot(VT_SLOT(f2, IDXGIFactory2Vtbl, CreateSwapChainForHwnd), (void *)hook_CreateSwapChainForHwnd, (void **)&real_CreateSwapChainForHwnd);
        IDXGIFactory2_Release(f2);
    }
}

#define RESOLVE(var, name)                                                                   \
    if (!var) {                                                                              \
        HMODULE m = proxy_system_dxgi();                                                     \
        *(FARPROC *)&var = m ? GetProcAddress(m, name) : NULL;                               \
    }

HRESULT WINAPI CreateDXGIFactory(REFIID riid, void **out) {
    RESOLVE(real_CreateDXGIFactory, "CreateDXGIFactory");
    HRESULT hr = real_CreateDXGIFactory ? real_CreateDXGIFactory(riid, out) : E_FAIL;
    if (SUCCEEDED(hr)) {
        hook_factory(*out);
    }
    return hr;
}

HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void **out) {
    RESOLVE(real_CreateDXGIFactory1, "CreateDXGIFactory1");
    HRESULT hr = real_CreateDXGIFactory1 ? real_CreateDXGIFactory1(riid, out) : E_FAIL;
    if (SUCCEEDED(hr)) {
        hook_factory(*out);
    }
    return hr;
}

HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void **out) {
    RESOLVE(real_CreateDXGIFactory2, "CreateDXGIFactory2");
    HRESULT hr = real_CreateDXGIFactory2 ? real_CreateDXGIFactory2(flags, riid, out) : E_FAIL;
    if (SUCCEEDED(hr)) {
        hook_factory(*out);
    }
    return hr;
}

/* ---------------------------------------------------------------- import patch */

static int patch_exe_import(void) {
    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) {
        return 0;
    }
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; ++d) {
        if (lstrcmpiA((const char *)(base + d->Name), "d3d12.dll")) {
            continue;
        }
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA *iat = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat) {
            int match;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                match = IMAGE_ORDINAL(names->u1.Ordinal) == 101;
            } else {
                IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
                match = !strcmp((const char *)ibn->Name, "D3D12CreateDevice");
            }
            if (match) {
                patch_slot((void **)&iat->u1.Function, (void *)hook_D3D12CreateDevice, (void **)&real_D3D12CreateDevice);
                return 1;
            }
        }
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&log_lock);
        engine_init(inst);
        fm6_engine_init(inst);
        fm5_engine_init(inst);
        wchar_t path[MAX_PATH];
        DWORD n = GetModuleFileNameW(inst, path, MAX_PATH);
        while (n && path[n - 1] != L'\\') {
            --n;
        }
        memcpy(module_dir, path, n * sizeof(wchar_t));
        module_dir[n] = 0;
        lstrcpyW(path + n, L"azimuth_dlaa.log");
        log_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        log_msg("Azimuth-DLAA unified build. Engines: FH2, FH3, FM6, FM5, chosen by shader hash. F11: DLAA on/off, Ctrl+Shift+F7: preset.");
        log_msg(patch_exe_import() ? "D3D12CreateDevice import patched" : "D3D12CreateDevice import NOT found");
    }
    return TRUE;
}
