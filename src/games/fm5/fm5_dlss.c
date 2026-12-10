/* NVIDIA DLAA (DLSS Super Resolution at 1:1, no upscaling) through NVIDIA NGX.

   The NGX static library is built with MSVC and cannot be linked into this MinGW/Zig-built
   dxgi.dll, so all NGX calls live in a small separate DLL (azimuth_ngx.dll, see bridge/) that is
   loaded here at runtime. nvngx_dlss.dll (NVIDIA) must sit next to azimuth.exe as well.

   This file keeps the exact same job (and the same internal API) the FSR backend had:
   jitter sequence, feature creation, dispatch, copy of the result back into the game's
   scene colour. hooks.c supplies FM5-specific scene/depth/MV capture and the pre-FinalCombine injection point. */
#define COBJMACROS
#include "fm5_common.h"
#include <stdbool.h>
#include <string.h>

/* Exports of azimuth_ngx.dll. */
typedef int (*PfnNgxInit)(ID3D12Device *dev, const wchar_t *dir, int *ngx_result);
typedef int (*PfnNgxEvaluate)(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, ID3D12Resource *depth,
                              ID3D12Resource *mv, ID3D12Resource *responsivity, ID3D12Resource *out, unsigned w, unsigned h, float jx, float jy,
                              float mv_scale_x, float mv_scale_y, int reset, int depth_inverted, int *ngx_result);
typedef int (*PfnNgxEvaluateV2)(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, ID3D12Resource *depth,
                                ID3D12Resource *mv, ID3D12Resource *responsivity, ID3D12Resource *animated_texture_mask,
                                ID3D12Resource *reflection_motion, ID3D12Resource *out, unsigned w, unsigned h, float jx, float jy,
                                float mv_scale_x, float mv_scale_y, int reset, int depth_inverted, int *ngx_result);
typedef int (*PfnNgxEvaluateHousing)(ID3D12GraphicsCommandList *cl, ID3D12Resource *color,
        ID3D12Resource *depth, ID3D12Resource *mv, ID3D12Resource *out,
        unsigned w, unsigned h, float jx, float jy, float mv_scale_x,
        float mv_scale_y, int reset, int depth_inverted, int preset, int *ngx_result);
typedef const char *(*PfnNgxResultString)(int ngx_result);
typedef void (*PfnNgxSetCreateOptions)(int mv_jittered, int preset);

static PfnNgxInit p_init;
static PfnNgxEvaluateV2 p_evaluate_v2;
static PfnNgxEvaluateHousing p_evaluate_housing;
static PfnNgxEvaluateHousing p_evaluate_rear;
static PfnNgxEvaluateHousing p_evaluate_inline;
static PfnNgxResultString p_result_string;
static PfnNgxSetCreateOptions p_set_create_options;
static int load_failed;
static int ngx_ready;
static int ngx_failed;

static ID3D12Device *device;
static UINT ctx_w, ctx_h;
static ID3D12Resource *out_tex;
static int out_failed;
/* Independent cropped T16 DLAA feature, never submitted to the world feature. */
static ID3D12Resource *housing_out;
static UINT housing_w,housing_h;
static int housing_need_reset=1;
static ID3D12Resource *car_out;
static UINT car_w,car_h;
static int car_need_reset=1;
static LONG64 housing_evals;
static ID3D12Resource *inline_out;
static UINT inline_w,inline_h;
static int inline_reset=1;
static LONG64 inline_evals;

static volatile LONG enabled = 1;
static int need_reset = 1;
static int jitter_live;              /* DLSS ran last frame, so jitter the scene */
static const int phase_count = 8;    /* NVIDIA native-resolution/DLAA cadence: 8 * (output/render)^2 = 8 */
static int jitter_index;
static float jx, jy;                 /* jitter for the frame being recorded */
static int jitter_used;              /* the scene of this frame was rendered with (jx, jy) */
static volatile LONG preset_value = 5; /* E default (see preset_step) */

static void exe_dir(wchar_t *path) {
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    while (n && path[n - 1] != L'\\') {
        --n;
    }
    path[n] = 0;
}

static int file_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static int load(void) {
    if (p_evaluate_v2) {
        return 1;
    }
    if (load_failed) {
        return 0;
    }
    load_failed = 1;
    wchar_t dir[MAX_PATH], path[MAX_PATH + 32];
    exe_dir(dir);

    lstrcpyW(path, dir);
    lstrcatW(path, L"nvngx_dlss.dll");
    if (!file_exists(path)) {
        log_msg("DLSS: nvngx_dlss.dll not found next to azimuth.exe");
        return 0;
    }
    lstrcpyW(path, dir);
    lstrcatW(path, L"azimuth_ngx.dll");
    HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {
        log_msg("DLSS: azimuth_ngx.dll not found next to azimuth.exe (error %lu)", GetLastError());
        return 0;
    }
    *(FARPROC *)&p_init = GetProcAddress(m, "azngx_init");
    *(FARPROC *)&p_evaluate_v2 = GetProcAddress(m, "azngx_evaluate_v2");
    *(FARPROC *)&p_evaluate_housing = GetProcAddress(m, "azngx_evaluate_housing");
    *(FARPROC *)&p_evaluate_rear = GetProcAddress(m, "azngx_evaluate_rear");
    *(FARPROC *)&p_evaluate_inline = GetProcAddress(m, "azngx_evaluate_rear_inline");
    log_msg("FM5 [rear compose] inline bridge: %s",p_evaluate_inline?"READY":"OLD - rebuild bridge for same-frame mode");
    if(!p_evaluate_rear)log_msg("FM5 [rear] BRIDGE OLD: azngx_evaluate_rear export is missing. Rebuild bridge/build_bridge.bat; deploy new azimuth_ngx.dll with dxgi.dll. World DLAA still works.");
    else log_msg("FM5 [rear] BRIDGE REAR EXPORT OK: private T34 NGX can run after race begins");
    *(FARPROC *)&p_result_string = GetProcAddress(m, "azngx_result_string");
    *(FARPROC *)&p_set_create_options = GetProcAddress(m, "azngx_set_create_options");
    if (!p_init || !p_evaluate_v2 || !p_result_string || !p_set_create_options) {
        log_msg("DLSS: azimuth_ngx.dll exports missing (updated bridge required for F6/F7 diagnostics)");
        p_evaluate_v2 = NULL;
        return 0;
    }
    load_failed = 0;
    return 1;
}

void dlss_init(ID3D12Device *d) {
    device = d;
}

static int ensure_ngx_initialized(void) {
    if (ngx_ready) {
        return 1;
    }
    if (ngx_failed || !device || !load()) {
        return 0;
    }
    wchar_t dir[MAX_PATH];
    exe_dir(dir);
    int r = 0;
    if (!p_init(device, dir, &r)) {
        log_msg("DLSS: NGX init failed (%s, 0x%08x). Needs an NVIDIA RTX GPU, a recent driver and nvngx_dlss.dll.",
                p_result_string(r), (unsigned)r);
        ngx_failed = 1;
        return 0;
    }
    log_msg("DLSS: NGX initialised, DLAA available");
    ngx_ready = 1;
    return 1;
}

void dlss_preinit(void) {
    /* NGX initialization itself needs only the D3D12 device, not a command list.
       Do this once while FM5 is still in the pre-race/menu path so first gameplay
       dispatch only has feature creation/evaluation left. */
    (void)ensure_ngx_initialized();
}

int dlss_enabled(void) {
    return enabled;
}

void dlss_toggle(void) {
    enabled = !enabled;
    need_reset = 1;
    jitter_live = 0;
    log_msg("DLAA %s", enabled ? "ON" : "OFF");
}



void dlss_reset_history(void) {
    housing_need_reset = 1;
    car_need_reset = 1;
    need_reset = 1;
    jitter_live = 0;
    jitter_used = 0;
    jitter_index = 0;
    jx = 0.0f;
    jy = 0.0f;
}

/* Jitter the scene of the CURRENT frame was rendered with (0 when it was not jittered).
   Valid only before dlss_run() for this frame advances the sequence. */
void dlss_frame_jitter(float *x, float *y) {
    if (x) *x = jitter_used ? jx : 0.0f;
    if (y) *y = jitter_used ? jy : 0.0f;
}

void dlss_debug_jitter(float *x, float *y) {
    if (x) *x = jx;
    if (y) *y = jy;
}


















int dlss_preset_value(void) {
    return (int)InterlockedCompareExchange(&preset_value, 0, 0);
}

/* Preset steps (Ctrl+Shift+F7): E, F, M. Default E.
   E, F  CNN models for the world; the car (incl. its mirrors) always renders in its own preset-F pass and the
         rear-view mirrors always use preset F.
   M     transformer gen2 for the world (mirrors stay F) plus the M policies: native shadows, plain DLAA in chase
         view (no car pass), glyph text through the text layer. */
#define PRESET_N 4
static volatile LONG preset_step = 0; /* E */
static const int preset_values[PRESET_N] = {5, 6, 11, 13}; /* E F K M */

int dlss_preset_step(void) {
    return (int)InterlockedCompareExchange(&preset_step, 0, 0);
}

int dlss_aux_preset(void) {
    return 6; /* mirrors, housing and the car pass always preset F */
}

int dlss_m_policy(void) {
    return dlss_preset_step() == 3;
}

int dlss_cnn_preset(void) {
    return dlss_preset_step() <= 1; /* E, F */
}

const char *dlss_preset_name(void) {
    static const char *names[PRESET_N] = {"E", "F", "K", "M"};
    return names[dlss_preset_step() % PRESET_N];
}

void dlss_cycle_preset(void) {
    LONG next = (InterlockedCompareExchange(&preset_step, 0, 0) + 1) % PRESET_N;
    InterlockedExchange(&preset_step, next);
    InterlockedExchange(&preset_value, preset_values[next]);
    dlss_reset_history();
    log_msg("FM5 DLAA preset -> %s (world NGX %d, mirror/car NGX %d, %s policies); bridge will recreate the DLAA features",
            dlss_preset_name(), preset_values[next], dlss_aux_preset(), dlss_m_policy() ? "M" : (dlss_cnn_preset() ? "E/F" : "K"));
}

int dlss_jitter(float *x, float *y) {
    if (!enabled || !jitter_live || !ngx_ready) {
        return 0;
    }
    *x = jx;
    *y = jy;
    jitter_used = 1;
    return 1;
}

static float halton(int i, int base) {
    float f = 1.0f, r = 0.0f;
    while (i > 0) {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r;
}

static void next_jitter(void) {
    jitter_index = (jitter_index + 1) % phase_count;
    jx = halton(jitter_index + 1, 2) - 0.5f;
    jy = halton(jitter_index + 1, 3) - 0.5f;
}

static int ensure_ready(UINT w, UINT h) {
    if (ngx_ready && ctx_w == w && ctx_h == h && out_tex) {
        return 1;
    }
    if (out_failed || !ensure_ngx_initialized()) {
        return 0;
    }
    if (out_tex) {
        /* Size change: in-flight work may still use the old texture, so it is leaked rather
           than released mid-frame. Rare (only when the render size changes). */
        log_msg("DLSS: render size changed to %ux%u", w, h);
        out_tex = NULL;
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
    rd.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(ID3D12Device_CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL,
                                                    &IID_ID3D12Resource, (void **)&out_tex))) {
        log_msg("DLSS: output texture creation failed");
        out_tex = NULL;
        out_failed = 1;
        return 0;
    }
    ID3D12Resource_SetName(out_tex, L"AzimuthDLAA Output");
    ctx_w = w;
    ctx_h = h;
    need_reset = 1;
    return 1;
}

#define READ_STATE (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)

int dlss_run(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, D3D12_RESOURCE_STATES color_state,
             ID3D12Resource *depth, D3D12_RESOURCE_STATES depth_state, ID3D12Resource *motion,
             D3D12_RESOURCE_STATES motion_state, ID3D12Resource *responsivity,
             D3D12_RESOURCE_STATES responsivity_state, ID3D12Resource *animated_texture_mask,
             D3D12_RESOURCE_STATES animated_texture_state, ID3D12Resource *reflection_motion,
             D3D12_RESOURCE_STATES reflection_motion_state, int depth_inverted) {
    if (!enabled) {
        return 0;
    }
    D3D12_RESOURCE_DESC cd;
    color->lpVtbl->GetDesc(color, &cd);
    UINT w = (UINT)cd.Width, h = cd.Height;
    if (!ensure_ready(w, h)) {
        return 0;
    }
    /* Everything DLSS reads goes to a shader-read state. */
    if (color_state != READ_STATE) {
        hooks_transition(cl, color, color_state, READ_STATE);
    }
    if (depth_state != READ_STATE) {
        hooks_transition(cl, depth, depth_state, READ_STATE);
    }
    if (motion_state != READ_STATE) hooks_transition(cl, motion, motion_state, READ_STATE);
    if (responsivity && responsivity_state != READ_STATE) hooks_transition(cl, responsivity, responsivity_state, READ_STATE);
    if (animated_texture_mask && animated_texture_state != READ_STATE) hooks_transition(cl, animated_texture_mask, animated_texture_state, READ_STATE);
    if (reflection_motion && reflection_motion_state != READ_STATE) hooks_transition(cl, reflection_motion, reflection_motion_state, READ_STATE);
    int r = 0;
    float render_jx = jitter_used ? jx : 0.0f;
    float render_jy = jitter_used ? jy : 0.0f;
    float eval_jx = render_jx, eval_jy = render_jy;
    /* FM5 stores current->previous displacement in full-frame normalized UV units.
       Capture correlation against the resolved colour shows that multiplying by the
       full render dimensions reproduces pixel displacement; using half dimensions
       under-reported motion by exactly 2x. */
    float mv_scale_x = (float)w;
    float mv_scale_y = (float)h;

    D3D12_RESOURCE_DESC md;
    motion->lpVtbl->GetDesc(motion, &md);
    static LONG64 eval_seq;
    LONG64 eval = InterlockedIncrement64(&eval_seq);
    if (eval <= 12 || (eval % 300) == 0) {
        log_msg("DLSS eval=%lld render=%ux%u mv=%llux%u mv_scale=(%.3f,%.3f) render_jitter=(%.4f,%.4f) ngx_jitter=(%.4f,%.4f) reset=%d depth_inverted=%d preset=%s(%d) bias_current_color=%p animated_texture=%p reflection_mv=%p",
                eval, w, h, (unsigned long long)md.Width, md.Height, mv_scale_x, mv_scale_y,
                render_jx, render_jy, eval_jx, eval_jy, need_reset != 0, depth_inverted, dlss_preset_name(), dlss_preset_value(), (void *)responsivity, (void *)animated_texture_mask, (void *)reflection_motion);
    }

    /* These are feature-creation options. The bridge recreates its DLAA feature only when
       either value changes, so calling this every evaluation is cheap and keeps the C ABI simple. */
    p_set_create_options(0, dlss_preset_value()); /* MVs never include jitter */
    int ok;
    ok = p_evaluate_v2(cl, color, depth, motion, responsivity, animated_texture_mask, reflection_motion,
                       out_tex, w, h, eval_jx, eval_jy, mv_scale_x, mv_scale_y,
                       need_reset != 0, depth_inverted, &r);
    if (ok) {
        hooks_transition(cl, color, READ_STATE, D3D12_RESOURCE_STATE_COPY_DEST);
        hooks_transition(cl, out_tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->lpVtbl->CopyResource(cl, color, out_tex);
        hooks_transition(cl, out_tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        hooks_transition(cl, color, D3D12_RESOURCE_STATE_COPY_DEST, READ_STATE);
    } else {
        static int warned;
        if (warned++ < 5) {
            log_msg("DLSS: evaluate failed (%s, 0x%08x)", p_result_string(r), (unsigned)r);
        }
    }
    if (color_state != READ_STATE) {
        hooks_transition(cl, color, READ_STATE, color_state);
    }
    if (depth_state != READ_STATE) {
        hooks_transition(cl, depth, READ_STATE, depth_state);
    }
    if (motion_state != READ_STATE) hooks_transition(cl, motion, READ_STATE, motion_state);
    if (responsivity && responsivity_state != READ_STATE) hooks_transition(cl, responsivity, READ_STATE, responsivity_state);
    if (animated_texture_mask && animated_texture_state != READ_STATE) hooks_transition(cl, animated_texture_mask, READ_STATE, animated_texture_state);
    if (reflection_motion && reflection_motion_state != READ_STATE) hooks_transition(cl, reflection_motion, READ_STATE, reflection_motion_state);
    if (ok) {
        static int once;
        if (!once) {
            once = 1;
            log_msg("DLAA active at %ux%u", w, h);
        }
        need_reset = 0;
        /* Next frame's jitter. Advancing here ties the sequence to rendered scenes. */
        next_jitter();
        jitter_used = 0;
    }
    return ok;
}

/* Chase-view car pass: the player car (and other objects) get their own DLAA feature and history, so the car's
   colour can never be accumulated into road pixels. Uses the bridge's spare "rear" feature, which the chase
   view does not otherwise use. Jitter is this frame's world jitter. */
ID3D12Resource *dlss_car_output(void) {return car_out;}
void dlss_car_reset(void) {car_need_reset=1;}
int dlss_car_available(void) {return enabled&&ngx_ready&&p_evaluate_rear!=NULL;}
int dlss_run_car(ID3D12GraphicsCommandList *cl,ID3D12Resource *color,ID3D12Resource *depth,ID3D12Resource *motion,
    UINT w,UINT h,int depth_inverted,int preset){
    if(!enabled||!ngx_ready||!p_evaluate_rear||!color||!depth||!motion||!w||!h)return 0;
    if(!car_out||w!=car_w||h!=car_h){
        D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd;memset(&rd,0,sizeof(rd));
        rd.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;rd.Width=w;rd.Height=h;
        rd.DepthOrArraySize=1;rd.MipLevels=1;rd.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        rd.SampleDesc.Count=1;rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        car_out=NULL;
        if(FAILED(ID3D12Device_CreateCommittedResource(device,&hp,D3D12_HEAP_FLAG_NONE,&rd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,NULL,&IID_ID3D12Resource,(void**)&car_out))||!car_out){
            log_msg("FM5 [car pass] output allocation failed");return 0;
        }
        ID3D12Resource_SetName(car_out,L"Azimuth [car pass] DLAA Output");
        car_w=w;car_h=h;car_need_reset=1;
    }
    int r=0;
    float ex=jitter_used?jx:0,ey=jitter_used?jy:0;
    int ok=p_evaluate_rear(cl,color,depth,motion,car_out,w,h,ex,ey,(float)w,(float)h,car_need_reset,depth_inverted,preset,&r);
    static LONG64 n;
    LONG64 k=++n;
    if(k<=5||(k%600)==0||!ok)
        log_msg("FM5 [car pass] DLAA eval=%lld %ux%u jitter=(%.4f,%.4f) reset=%d preset=%d ok=%d result=0x%08x",
                (long long)k,w,h,ex,ey,car_need_reset,preset,ok,(unsigned)r);
    car_need_reset=!ok;
    return ok;
}
void dlss_housing_reset(void) { housing_need_reset=1; }
ID3D12Resource *dlss_housing_output(void) {return housing_out;}
int dlss_run_housing(ID3D12GraphicsCommandList *cl,ID3D12Resource *color,
    ID3D12Resource *depth,ID3D12Resource *motion,UINT w,UINT h,int depth_inverted){
    if(!enabled||!ngx_ready||!p_evaluate_housing||!color||!depth||!motion||!w||!h)return 0;
    if(!housing_out||w!=housing_w||h!=housing_h){
        D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd;memset(&rd,0,sizeof(rd));
        rd.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;rd.Width=w;rd.Height=h;
        rd.DepthOrArraySize=1;rd.MipLevels=1;rd.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        rd.SampleDesc.Count=1;rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        /* Old output deliberately remains alive across resize to avoid in-flight use-after-free. */
        housing_out=NULL;
        if(FAILED(ID3D12Device_CreateCommittedResource(device,&hp,D3D12_HEAP_FLAG_NONE,&rd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,NULL,&IID_ID3D12Resource,(void**)&housing_out))||!housing_out){
            log_msg("FM5 [chase housing] isolated housing output allocation failed");return 0;
        }
        ID3D12Resource_SetName(housing_out,L"Azimuth [chase housing] T16 Independent DLAA Output");
        housing_w=w;housing_h=h;housing_need_reset=1;
    }
    int r=0;
    float ex=jitter_used?jx:0,ey=jitter_used?jy:0;
    int ok=p_evaluate_housing(cl,color,depth,motion,housing_out,w,h,ex,ey,
                              (float)w,(float)h,housing_need_reset,depth_inverted,
                              dlss_aux_preset(),&r);
    LONG64 n=InterlockedIncrement64(&housing_evals);
    if(n<=5||(n%300)==0 || !ok){
        log_msg("FM5 [chase housing] INDEPENDENT T16 DLAA eval=%lld region=%ux%u jitter=(%.4f,%.4f) reset=%d preset=%s ok=%d result=0x%08x",
                n,w,h,ex,ey,housing_need_reset,dlss_preset_name(),ok,(unsigned)r);
    }
    housing_need_reset=!ok;
    return ok;
}
/* independent 3072x1024 NGX with actual scene jitter metadata.
   The private command queue remains separate from the game recording list. */
int dlss_rear_bridge_available(void){return p_evaluate_rear!=NULL;}

void dlss_end_frame(int ran) {
    jitter_live = ran && enabled;
    if (!ran) {
        housing_need_reset = 1;
        need_reset = 1;
        jitter_used = 0;
    }
}

/* unique NGX history and UAV for inline (game-list) T34 DLAA. */
int dlss_rear_inline_available(void){return p_evaluate_inline!=NULL;}
ID3D12Resource *dlss_rear_inline_output(void){return inline_out;}
void dlss_rear_inline_reset(void){inline_reset=1;}
int dlss_run_rear_inline(ID3D12GraphicsCommandList *cl,ID3D12Resource *color,
    ID3D12Resource *depth,ID3D12Resource *motion,UINT w,UINT h,int reset,float jx,float jy){
    if(!enabled||!ngx_ready||!p_evaluate_inline||!color||!depth||!motion||!w||!h)return 0;
    if(!inline_out||w!=inline_w||h!=inline_h){
        D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd;memset(&rd,0,sizeof(rd));
        rd.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;rd.Width=w;rd.Height=h;
        rd.DepthOrArraySize=1;rd.MipLevels=1;rd.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        rd.SampleDesc.Count=1;rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        /* Keep the old resource alive across changes while GPU work retires. */
        inline_out=NULL;
        if(FAILED(ID3D12Device_CreateCommittedResource(device,&hp,D3D12_HEAP_FLAG_NONE,&rd,
           D3D12_RESOURCE_STATE_UNORDERED_ACCESS,NULL,&IID_ID3D12Resource,(void**)&inline_out))||!inline_out)return 0;
        ID3D12Resource_SetName(inline_out,L"Azimuth [rear compose] Independent Inline Rear DLAA Output");
        inline_w=w;inline_h=h;inline_reset=1;
    }
    int result=0;
    int hard_reset=reset||inline_reset;
    int ok=p_evaluate_inline(cl,color,depth,motion,inline_out,w,h,jx,jy,
                  (float)w,(float)h,hard_reset,1,dlss_aux_preset(),&result);
    inline_reset=!ok;
    LONG64 n=InterlockedIncrement64(&inline_evals);
    if(n<=8||(n%300)==0||!ok) log_msg("FM5 [rear compose] INLINE NGX eval=%lld ok=%d result=0x%08x reset=%d",n,ok,(unsigned)result,hard_reset);
    return ok;
}
