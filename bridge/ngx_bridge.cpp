// azimuth_ngx.dll - the NVIDIA NGX/DLSS bridge used by Azimuth-DLAA.
// Game-specific rendering logic stays in dxgi.dll; this DLL only owns NGX calls.
//
// NVIDIA's nvsdk_ngx_*.lib is an MSVC static library, so it can't be linked into the
// Zig/MinGW-built dxgi.dll. This tiny DLL is built with MSVC instead and exposes a plain C
// interface that dxgi.dll loads at runtime.
//
// Build: see build_bridge.bat
#include <windows.h>
#include <d3d12.h>
#include <cstdio>
#include <cstring>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"

#define EXPORT extern "C" __declspec(dllexport)

static ID3D12Device *g_device;
static NVSDK_NGX_Parameter *g_params;     // owned by NGX, not released by us
static NVSDK_NGX_Handle *g_feature;
static NVSDK_NGX_Handle *g_house_feature;
static NVSDK_NGX_Handle *g_rear_feature;
static NVSDK_NGX_Handle *g_inline_feature;
static unsigned g_inline_w,g_inline_h;
static int g_inline_preset;
static bool g_inline_inverted;
static unsigned g_rear_w, g_rear_h;
static int g_rear_preset;
static bool g_rear_inverted;
static unsigned g_house_w, g_house_h;
static int g_house_preset;
static bool g_house_inverted;
static unsigned g_w, g_h;
static bool g_ready;
static bool g_depth_inverted;
static bool g_feature_mv_jittered;
static int g_feature_preset;
static bool g_requested_mv_jittered;
static int g_requested_preset;
static unsigned long long g_calls;

// Features replaced by resize or F6/F7 create-option changes are released a few frames later,
// never mid-flight. The larger ring tolerates quick diagnostic cycling without immediate leaks.
struct Retired {
    NVSDK_NGX_Handle *h;
    unsigned long long at;
};
static Retired g_retired[16];

static void release_retired(bool force) {
    for (auto &r : g_retired) {
        if (r.h && (force || g_calls - r.at > 16)) {
            NVSDK_NGX_D3D12_ReleaseFeature(r.h);
            r.h = nullptr;
        }
    }
}

EXPORT const char *azngx_result_string(int result) {
    static char buf[160];
    const wchar_t *w = GetNGXResultAsString((NVSDK_NGX_Result)result);
    if (!w || !WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), nullptr, nullptr)) {
        return "unknown";
    }
    return buf;
}

// Returns 1 when DLSS Super Resolution is usable. `dir` is the folder holding nvngx_dlss.dll
// (the Azimuth folder); NGX also uses it as its data/log path.
EXPORT int azngx_init(ID3D12Device *device, const wchar_t *dir, int *ngx_result) {
    if (g_ready) {
        return 1;
    }
    static const wchar_t *paths[1];
    paths[0] = dir;
    NVSDK_NGX_FeatureCommonInfo info = {};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;

    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID("b4c6e1f2-3a7d-4e59-8c21-6f0a9d2e7b13",
                                                             NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", dir, device, &info);
    *ngx_result = (int)r;
    if (NVSDK_NGX_FAILED(r)) {
        return 0;
    }
    r = NVSDK_NGX_D3D12_GetCapabilityParameters(&g_params);
    *ngx_result = (int)r;
    if (NVSDK_NGX_FAILED(r) || !g_params) {
        NVSDK_NGX_D3D12_Shutdown1(device);
        return 0;
    }
    int needs_driver = 0, available = 0;
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_driver);
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    if (needs_driver || !available) {
        *ngx_result = (int)NVSDK_NGX_Result_FAIL_OutOfDate;
        NVSDK_NGX_D3D12_Shutdown1(device);
        return 0;
    }
    g_device = device;
    g_ready = true;
    return 1;
}


// Feature-creation diagnostics controlled by dxgi.dll. Preset values travel as integers so the
// dxgi side can explicitly request the models under test without exposing NGX C++ types.
EXPORT void azngx_set_create_options(int mv_jittered, int preset) {
    g_requested_mv_jittered = mv_jittered != 0;
    g_requested_preset = preset;
}

// Runs DLAA: colour -> out, all at the same size. Feature creation is recorded into the same
// command list on first use and whenever the size changes.
EXPORT int azngx_evaluate_v2(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, ID3D12Resource *depth,
                              ID3D12Resource *mv, ID3D12Resource *responsivity, ID3D12Resource *animated_texture_mask,
                              ID3D12Resource *reflection_motion, ID3D12Resource *out, unsigned w, unsigned h, float jx, float jy,
                              float mv_scale_x, float mv_scale_y, int reset, int depth_inverted, int *ngx_result) {
    if (!g_ready) {
        *ngx_result = (int)NVSDK_NGX_Result_FAIL_NotInitialized;
        return 0;
    }
    ++g_calls;
    release_retired(false);

    if (!g_feature || w != g_w || h != g_h || g_depth_inverted != (depth_inverted != 0) ||
        g_feature_mv_jittered != g_requested_mv_jittered || g_feature_preset != g_requested_preset) {
        if (g_feature) {
            for (auto &r : g_retired) {
                if (!r.h) {
                    r.h = g_feature;
                    r.at = g_calls;
                    break;
                }
            }
            g_feature = nullptr;  // if the diagnostic ring is somehow full, the old handle is leaked rather than freed in flight
        }
        NVSDK_NGX_DLSS_Create_Params cp = {};
        cp.Feature.InWidth = w;
        cp.Feature.InHeight = h;
        cp.Feature.InTargetWidth = w;
        cp.Feature.InTargetHeight = h;
        cp.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
        cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        if (depth_inverted) cp.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        if (g_requested_mv_jittered) cp.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;

        // Applies to DLAA specifically. This reconstruction build cycles 11=K, 5=E, 6=F, 10=J.
        // The log records the application request; a driver profile can still override it externally.
        g_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, (unsigned int)g_requested_preset);

        NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(cl, 1, 1, &g_feature, g_params, &cp);
        if (NVSDK_NGX_FAILED(r)) {
            *ngx_result = (int)r;
            g_feature = nullptr;
            return 0;
        }
        g_w = w;
        g_h = h;
        g_depth_inverted = depth_inverted != 0;
        g_feature_mv_jittered = g_requested_mv_jittered;
        g_feature_preset = g_requested_preset;
        reset = 1;
    }

    NVSDK_NGX_D3D12_DLSS_Eval_Params ep = {};
    ep.Feature.pInColor = color;
    ep.Feature.pInOutput = out;
    ep.Feature.InSharpness = 0.0f;
    ep.pInDepth = depth;
    ep.pInMotionVectors = mv;
    ep.InJitterOffsetX = jx;
    ep.InJitterOffsetY = jy;
    ep.InReset = reset;
    ep.InMVScaleX = mv_scale_x;
    ep.InMVScaleY = mv_scale_y;
    ep.InRenderSubrectDimensions.Width = w;
    ep.InRenderSubrectDimensions.Height = h;
    ep.InPreExposure = 1.0f;
    ep.InExposureScale = 1.0f;
    /* IMPORTANT: NGX_D3D12_EVALUATE_DLSS_EXT writes pInBiasCurrentColorMask into
       DLSS.Input.Bias.Current.Color.Mask while preparing the evaluate.  Setting the
       parameter directly before calling the helper is therefore overwritten. */
    ep.pInBiasCurrentColorMask = responsivity;
#if defined(NVSDK_NGX_Parameter_AnimatedTextureMask)
    /* NVIDIA's DLSS guide exposes this exact input for pixels occupied by animated
       textures. Rear-view reflection T34 is dynamic content on a rigid car surface. */
    ep.pInAnimatedTextureMask = animated_texture_mask;
#endif
#if defined(NVSDK_NGX_Parameter_MotionVectorsReflection)
    /* Kept null by V26-Y until FM6's reflection camera is positively identified. */
    ep.pInMotionVectorsReflections = reflection_motion;
#endif
    NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT(cl, g_feature, g_params, &ep);
    *ngx_result = (int)r;
    return NVSDK_NGX_SUCCEED(r) ? 1 : 0;
}

// V27-G diagnostic: independent, reduced-area DLAA history for rigid mirror housing.
// Completely separate from g_feature (the world). This never modifies the world
// feature, its history, or its output. Caller provides a fixed screen-space tile.
EXPORT int azngx_evaluate_housing(ID3D12GraphicsCommandList *cl,
                                 ID3D12Resource *color, ID3D12Resource *depth,
                                 ID3D12Resource *mv, ID3D12Resource *out,
                                 unsigned w, unsigned h, float jx, float jy,
                                 float mv_scale_x, float mv_scale_y,
                                 int reset, int depth_inverted, int preset, int *ngx_result) {
    if (!g_ready || !g_params || !cl || !color || !depth || !mv || !out || !ngx_result) {
        if (ngx_result) *ngx_result = (int)NVSDK_NGX_Result_FAIL_NotInitialized;
        return 0;
    }
    ++g_calls;
    release_retired(false);
    if (!g_house_feature || g_house_w != w || g_house_h != h ||
        g_house_preset != preset || g_house_inverted != (depth_inverted != 0)) {
        if (g_house_feature) {
            bool retired = false;
            for (auto &r : g_retired) if (!r.h) {
                r.h = g_house_feature; r.at = g_calls; retired = true; break;
            }
            // As with the world feature, never release a potentially in-flight handle.
            (void)retired;
            g_house_feature = nullptr;
        }
        NVSDK_NGX_DLSS_Create_Params cp = {};
        cp.Feature.InWidth=w; cp.Feature.InHeight=h;
        cp.Feature.InTargetWidth=w; cp.Feature.InTargetHeight=h;
        cp.Feature.InPerfQualityValue=NVSDK_NGX_PerfQuality_Value_DLAA;
        cp.InFeatureCreateFlags=NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                                NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        if (depth_inverted) cp.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        g_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,(unsigned int)preset);
        NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(cl,1,1,&g_house_feature,g_params,&cp);
        if (NVSDK_NGX_FAILED(r)) {
            *ngx_result=(int)r; g_house_feature=nullptr; return 0;
        }
        g_house_w=w; g_house_h=h; g_house_inverted=depth_inverted!=0;
        g_house_preset=preset;
        reset=1;
    }
    NVSDK_NGX_D3D12_DLSS_Eval_Params ep = {};
    ep.Feature.pInColor=color; ep.Feature.pInOutput=out;
    ep.pInDepth=depth; ep.pInMotionVectors=mv;
    ep.InJitterOffsetX=jx; ep.InJitterOffsetY=jy;
    ep.InMVScaleX=mv_scale_x; ep.InMVScaleY=mv_scale_y;
    ep.InReset=reset; ep.Feature.InSharpness=0.0f;
    ep.InRenderSubrectDimensions.Width=w;
    ep.InRenderSubrectDimensions.Height=h;
    ep.InPreExposure=1.0f; ep.InExposureScale=1.0f;
    NVSDK_NGX_Result r=NGX_D3D12_EVALUATE_DLSS_EXT(cl,g_house_feature,g_params,&ep);
    *ngx_result=(int)r;
    return NVSDK_NGX_SUCCEED(r)?1:0;
}

/* V27-X: independent NGX feature for native 3072x1024 road texture. */
EXPORT int azngx_evaluate_rear(ID3D12GraphicsCommandList *cl,
                                 ID3D12Resource *color, ID3D12Resource *depth,
                                 ID3D12Resource *mv, ID3D12Resource *out,
                                 unsigned w, unsigned h, float jx, float jy,
                                 float mv_scale_x, float mv_scale_y,
                                 int reset, int depth_inverted, int preset, int *ngx_result) {
    if (!g_ready || !g_params || !cl || !color || !depth || !mv || !out || !ngx_result) {
        if (ngx_result) *ngx_result = (int)NVSDK_NGX_Result_FAIL_NotInitialized;
        return 0;
    }
    ++g_calls;
    release_retired(false);
    if (!g_rear_feature || g_rear_w != w || g_rear_h != h ||
        g_rear_preset != preset || g_rear_inverted != (depth_inverted != 0)) {
        if (g_rear_feature) {
            bool retired = false;
            for (auto &r : g_retired) if (!r.h) {
                r.h = g_rear_feature; r.at = g_calls; retired = true; break;
            }
            // As with the world feature, never release a potentially in-flight handle.
            (void)retired;
            g_rear_feature = nullptr;
        }
        NVSDK_NGX_DLSS_Create_Params cp = {};
        cp.Feature.InWidth=w; cp.Feature.InHeight=h;
        cp.Feature.InTargetWidth=w; cp.Feature.InTargetHeight=h;
        cp.Feature.InPerfQualityValue=NVSDK_NGX_PerfQuality_Value_DLAA;
        cp.InFeatureCreateFlags=NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                                NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        if (depth_inverted) cp.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        g_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,(unsigned int)preset);
        NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(cl,1,1,&g_rear_feature,g_params,&cp);
        if (NVSDK_NGX_FAILED(r)) {
            *ngx_result=(int)r; g_rear_feature=nullptr; return 0;
        }
        g_rear_w=w; g_rear_h=h; g_rear_inverted=depth_inverted!=0;
        g_rear_preset=preset;
        reset=1;
    }
    NVSDK_NGX_D3D12_DLSS_Eval_Params ep = {};
    ep.Feature.pInColor=color; ep.Feature.pInOutput=out;
    ep.pInDepth=depth; ep.pInMotionVectors=mv;
    ep.InJitterOffsetX=jx; ep.InJitterOffsetY=jy;
    ep.InMVScaleX=mv_scale_x; ep.InMVScaleY=mv_scale_y;
    ep.InReset=reset; ep.Feature.InSharpness=0.0f;
    ep.InRenderSubrectDimensions.Width=w;
    ep.InRenderSubrectDimensions.Height=h;
    ep.InPreExposure=1.0f; ep.InExposureScale=1.0f;
    NVSDK_NGX_Result r=NGX_D3D12_EVALUATE_DLSS_EXT(cl,g_rear_feature,g_params,&ep);
    *ngx_result=(int)r;
    return NVSDK_NGX_SUCCEED(r)?1:0;
}

/* G1X: same-frame gameplay queue gets a distinct NGX handle/history.
   Never switch one feature across private DIRECT and game command queues. */
EXPORT int azngx_evaluate_rear_inline(ID3D12GraphicsCommandList *cl,
                                 ID3D12Resource *color, ID3D12Resource *depth,
                                 ID3D12Resource *mv, ID3D12Resource *out,
                                 unsigned w, unsigned h, float jx, float jy,
                                 float mv_scale_x, float mv_scale_y,
                                 int reset, int depth_inverted, int preset, int *ngx_result) {
    if (!g_ready || !g_params || !cl || !color || !depth || !mv || !out || !ngx_result) {
        if (ngx_result) *ngx_result = (int)NVSDK_NGX_Result_FAIL_NotInitialized;
        return 0;
    }
    ++g_calls;
    release_retired(false);
    if (!g_inline_feature || g_inline_w != w || g_inline_h != h ||
        g_inline_preset != preset || g_inline_inverted != (depth_inverted != 0)) {
        if (g_inline_feature) {
            bool retired = false;
            for (auto &r : g_retired) if (!r.h) {
                r.h = g_inline_feature; r.at = g_calls; retired = true; break;
            }
            // As with the world feature, never release a potentially in-flight handle.
            (void)retired;
            g_inline_feature = nullptr;
        }
        NVSDK_NGX_DLSS_Create_Params cp = {};
        cp.Feature.InWidth=w; cp.Feature.InHeight=h;
        cp.Feature.InTargetWidth=w; cp.Feature.InTargetHeight=h;
        cp.Feature.InPerfQualityValue=NVSDK_NGX_PerfQuality_Value_DLAA;
        cp.InFeatureCreateFlags=NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                                NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        if (depth_inverted) cp.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        g_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,(unsigned int)preset);
        NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(cl,1,1,&g_inline_feature,g_params,&cp);
        if (NVSDK_NGX_FAILED(r)) {
            *ngx_result=(int)r; g_inline_feature=nullptr; return 0;
        }
        g_inline_w=w; g_inline_h=h; g_inline_inverted=depth_inverted!=0;
        g_inline_preset=preset;
        reset=1;
    }
    NVSDK_NGX_D3D12_DLSS_Eval_Params ep = {};
    ep.Feature.pInColor=color; ep.Feature.pInOutput=out;
    ep.pInDepth=depth; ep.pInMotionVectors=mv;
    ep.InJitterOffsetX=jx; ep.InJitterOffsetY=jy;
    ep.InMVScaleX=mv_scale_x; ep.InMVScaleY=mv_scale_y;
    ep.InReset=reset; ep.Feature.InSharpness=0.0f;
    ep.InRenderSubrectDimensions.Width=w;
    ep.InRenderSubrectDimensions.Height=h;
    ep.InPreExposure=1.0f; ep.InExposureScale=1.0f;
    NVSDK_NGX_Result r=NGX_D3D12_EVALUATE_DLSS_EXT(cl,g_inline_feature,g_params,&ep);
    *ngx_result=(int)r;
    return NVSDK_NGX_SUCCEED(r)?1:0;
}

/* v1 ABI used by the FH2/FH3 engine (Azimuth-DLAA 0.2.x): no responsivity / extra masks, regular depth. */
EXPORT int azngx_evaluate(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, ID3D12Resource *depth,
                           ID3D12Resource *mv, ID3D12Resource *out, unsigned w, unsigned h, float jx, float jy,
                           float mv_scale_x, float mv_scale_y, int reset, int *ngx_result) {
    return azngx_evaluate_v2(cl,color,depth,mv,nullptr,nullptr,nullptr,out,w,h,jx,jy,
                             mv_scale_x,mv_scale_y,reset,0,ngx_result);
}

EXPORT void azngx_shutdown(void) {
    if (!g_ready) {
        return;
    }
    release_retired(true);
    if (g_house_feature) {
        NVSDK_NGX_D3D12_ReleaseFeature(g_house_feature);
        g_house_feature=nullptr;
    }
    if (g_rear_feature) {
        NVSDK_NGX_D3D12_ReleaseFeature(g_rear_feature);
        g_rear_feature = nullptr;
    }
    if (g_inline_feature) {
        NVSDK_NGX_D3D12_ReleaseFeature(g_inline_feature);
        g_inline_feature = nullptr;
    }
    if (g_feature) {
        NVSDK_NGX_D3D12_ReleaseFeature(g_feature);
        g_feature = nullptr;
    }
    NVSDK_NGX_D3D12_Shutdown1(g_device);
    g_ready = false;
}
