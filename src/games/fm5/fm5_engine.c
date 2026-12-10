/* DLAA for Forza Motorsport 5 under Azimuth 1.0.4.

   This engine is a copy of the FM6 release engine (src/games/fm6/fm6_engine.c). FM5 runs the same ForzaTech
   image-processor chain (EQAA resolve -> GenerateVelocity/ProcessVelocity -> FinalCombine), so the FM6 pipeline is
   reused as-is: self-generated MVs, car pass on the player car only, temporal fill + 6-frame fade, opponent motion
   from the game's own per-object table, bonnet-view detection by pose. What differs for FM5 is collected in the
   "FM5 profile" block below (shader hashes, PostProcess constant-buffer layout, 17 object classes). Comments further
   down that mention captures and measurements describe what was found on FM6 when the code was written.
   FM6-only systems that key on exact FM6 shader hashes (rear-view mirror split, UI layer, cockpit materials) stay in
   the file but never activate in FM5; the mirror split is also switched off explicitly (FM5_MIRROR_SPLIT).

   Original FM6 description:
   Loaded as dxgi.dll next to azimuth.exe. Hooks D3D12CreateDevice through the exe's
   import table, then device / command-list / factory / swap-chain vtables.

   World: DLAA runs right before FinalCombine on the 4K resolved scene color, using
   self-generated motion vectors (class0 camera reprojection + per-object semantic
   transforms) and reverse-Z depth converted to standard Z. The world is evaluated on a
   private color/depth/MV copy so the mirrors can be restored afterwards.
   Rear-view mirrors: see rear_mirror.inc.

   Hotkeys: F11 DLAA on/off; Ctrl+Shift+F7 preset E, F, K, M (see dlss.c). No overlay.
   Logging is off unless fm5_dlaa_debug.txt exists next to dxgi.dll. */
#define COBJMACROS
#ifdef __clang__
#pragma clang diagnostic ignored "-Wdate-time" /* build stamp uses __DATE__/__TIME__ */
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "fm5_common.h"
#include "../../engine.h"

/* Live while the process is unclaimed or claimed by FM5; dormant (pure pass-through) once FH or FM6 claims it. */
static int fm5_live(void) { int e = engine_state(); return e == ENGINE_UNKNOWN || e == ENGINE_FM5; }


/* ---------------------------------------------------------------- logging */

static CRITICAL_SECTION log_lock;
static HANDLE log_file = INVALID_HANDLE_VALUE;
static wchar_t module_dir[MAX_PATH];

void log_msg(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n > (int)sizeof(buf) - 3) {
        n = sizeof(buf) - 3;
    }
    buf[n++] = '\r';
    buf[n++] = '\n';
    EnterCriticalSection(&log_lock);
    if (log_file != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(log_file, buf, (DWORD)n, &written, NULL);
    }
    LeaveCriticalSection(&log_lock);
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

/* FM5 candidate roles discovered from the first scanner capture. */
enum { ROLE_NONE, ROLE_MV, ROLE_RESOLVE_4F8S, ROLE_RESOLVE_2F4S, ROLE_FINAL_COMBINE };

/* ---------------------------------------------------------------- FM5 profile
   From the FM5 shader dump (Azimuth 1.0.4): ImageProcessor_* pixel shaders and the RDEF of
   ImageProcPostProcessConstBuffer, which FM5 binds to GenerateVelocity and FinalCombine (b1, root 37):
     ViewMtx @240, ProjMtx @304, VelocityTransformArray[17] @416 (row 26), VelocityParams1 @1504 (row 94).
   FM6 has one more float4 in front (ViewMtx @256, ProjMtx @320, transforms from row 27) and 26 transforms.
   GenerateVelocity bounds the class index at row 94, so FM5 has object classes 0..16. */
#define FM5_POST_VIEW_OFFSET 240u
#define FM5_POST_PROJ_OFFSET 304u
#define FM5_POST_VELOCITY_ROW 26u
/* The FM6 rear-view mirror split keys on FM6 mirror shader hashes; FM5's mirror shaders are not identified yet.
   With the split off FM5 runs plain world DLAA plus the car pass (chase), never the half-enabled mirror path. */
#define FM5_MIRROR_SPLIT 1

static SRWLOCK pso_lock = SRWLOCK_INIT;
static ID3D12Device *g_device;

/* Game PSOs we recognise, with our full-resolution replay variant for F9 mode 0. */
#define MAX_VARIANTS 32
static struct {
    ID3D12PipelineState *original, *variant, *recon_variant;
    int role;
} variants[MAX_VARIANTS];

/* Scene resources, found at the resolve draw. States are tracked from the game's barriers. */
static ID3D12Resource *scene_color, *scene_depth, *scene_render_color;
static D3D12_CPU_DESCRIPTOR_HANDLE scene_color_rtv_handle;
/* The game's own RTV descriptor for scene color can be reused by the game before our post-DLAA
   replays record. Replays use a private RTV for scene color that only we write. */
static ID3D12DescriptorHeap *scene_color_own_rtv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE scene_color_own_rtv;
static ID3D12Resource *scene_color_own_rtv_res;
static volatile LONG scene_color_rtv_valid;
/* Exact post-process inputs observed at FM5's own velocity/final-combine passes. */
static ID3D12Resource *mv_depth_tex;
static volatile LONG mv_depth_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static volatile LONG scene_color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static volatile LONG scene_render_color_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
static volatile LONG scene_depth_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

/* v7: FM5 applies velocity-based motion blur in FinalCombine after DLAA.
   Keep the game's post-processing shader, but optionally substitute a copied
   root37 constant buffer with VelocityParams2.y=0 for that draw only. */
static volatile LONG scene_depth_inverted;
static volatile LONG scene_depth_convention_known;
static volatile LONG64 scene_depth_last_present = -1;

/* RTV/DSV descriptor -> resource, from the device's view-creation calls. */
typedef struct {
    SIZE_T handle;
    ID3D12Resource *resource;
    DXGI_FORMAT format;   /* view format, or resource format when the view had no desc */
    DXGI_FORMAT resource_format;
    UINT width, height;
    UINT sample_count;
    BOOL clear_seen;
    FLOAT last_clear_depth;
} ViewEntry;
#define MAX_VIEWS 16384
static ViewEntry views[MAX_VIEWS];

/* Shader-visible binding metadata used only by the one-shot MV reconstruction capture.
   D3D12 descriptors are opaque, so we mirror SRV/CBV/UAV creation and descriptor copies. */
enum { DESC_META_NONE, DESC_META_SRV, DESC_META_CBV, DESC_META_UAV };
typedef struct {
    SIZE_T handle;
    int kind;
    ID3D12Resource *resource;
    BOOL has_resource_desc;
    D3D12_RESOURCE_DESC resource_desc;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
} DescMeta;
/* Descriptor metadata registry. It holds 2^18 records; an older build kept
   a >>48 hash shift producing just 16
   index bits. Only ~65K starting buckets were reachable, overflowing 256-slot
   collision chains millions of times while most of the table was empty.
   Hash bits MUST match capacity; entries are never evicted. */
#define MAX_DESC_META 262144u
#define DESC_META_HASH_BITS 18u
#if MAX_DESC_META != (1u << DESC_META_HASH_BITS)
#error Descriptor metadata hash width must match registry capacity
#endif
#define DESC_META_PROBE 256
static DescMeta desc_meta[MAX_DESC_META];
static SRWLOCK desc_meta_lock = SRWLOCK_INIT;
static volatile LONG desc_stats_unique;
static volatile LONG desc_stats_updates;
static volatile LONG desc_stats_drop_full;
static volatile LONG desc_stats_probe_peak;
static volatile LONG desc_stats_bucket_highwater;

typedef struct {
    ID3D12Resource *resource;
    D3D12_GPU_VIRTUAL_ADDRESS gpu;
    UINT64 size;
    D3D12_HEAP_TYPE heap_type;
    void *mapped;
} BufferMeta;
#define MAX_BUFFER_META 32768
static BufferMeta buffer_meta[MAX_BUFFER_META];
static volatile LONG buffer_meta_count;
static SRWLOCK buffer_meta_lock = SRWLOCK_INIT;

typedef struct {
    ID3D12RootSignature *root;
    BYTE *blob;
    SIZE_T size;
} RootSigMeta;
#define MAX_ROOTSIG_META 512
static RootSigMeta rootsig_meta[MAX_ROOTSIG_META];
static volatile LONG rootsig_meta_count;
static SRWLOCK rootsig_meta_lock = SRWLOCK_INIT;

/* F5 captures several consecutive native MV draws so matrix/constant deltas can be compared. */

/* Private full-resolution MV target. */
static ID3D12Resource *mv_tex;
static UINT mv_w, mv_h;

/* Camera-vibration high-pass experiment. The native reconstruction still writes
   exact MVs to mv_tex. A second replay writes the far-depth camera field to
   mv_camera_tex; a private fullscreen pass keeps an EMA of that field and
   subtracts only its high-frequency residual before DLSS. */

/* Hybrid self-authored full-resolution motion field. Class 0 is reconstructed from
   the selected current depth plus the camera actually bound on scene geometry. Nonzero
   semantic classes are reconstructed at 4K from FM5's per-class transform rows and
   the full-resolution class texture. The native/processed velocity textures are never
   sampled by the production DLAA path. */
static float mv_jitter_dx,mv_jitter_dy; /* prev-current subpixel jitter */
static ID3D12Resource *self_mv_tex;
/* v6: per-pixel bias-current-color mask generated from motion-compensated raw color.
   This catches moving shadows / disocclusion without altering the v4 MV field. */
static ID3D12Resource *self_reactive_tex;
/* V17: R32_FLOAT copy of the exact depth sampled by the self-MV pass. When the
   game-owned GenerateVelocity depth is stale, NGX receives this copy of live scene
   depth so motion vectors and depth are derived from the same current frame data. */
static ID3D12Resource *self_depth_copy_tex;
static ID3D12Resource *self_hist_color[2];
static ID3D12Resource *self_hist_class[2];
static UINT self_hist_index;

/* shadow provenance plus post-DLAA chroma-gated road leakage repair, no MV edits.
   Road repair blends CURRENT RAW into the NGX result only when DLAA introduces
   abnormal chroma on class-0 pixels near the lower chase-camera car. Shadow isolation skips only the
   known full-resolution stencil-128 projected-car PSO when explicitly enabled. */
/* 0 NATIVE, 1 DEFER after NGX, 2 SKIP (diagnostic). Startup stays native. */
static volatile LONG shadow_race_gate; /* per-frame eligibility diagnostic */
static volatile LONG64 shadow_race_gated;
/* Optional road luminance residual probe for mirror-adjacent asphalt trails. */
/* exact T34/T16 geometry before NGX as bias-current-color; never defer opaque draws. */
/* diagnose disocclusion when previously occluded road is revealed around T34/T16.
   Modes 1/2 alter only class0-neighbor MV promotion, not class1 geometry MVs.
   Mode 3 additionally sends previous-class-aware class0 disocclusion to NGX.
   Mode 4 requests a one-shot NGX history reset each evaluation without resetting jitter. */
/* geometry-directed mirror isolation. Before the original mirror draw,
   capture the actual scene background. Before NGX, remove T34/T16 image content
   from its temporal input; after NGX, recompose the native mirror pixels.
   It touches no road-shaped region and uses no unsafe replay. */
/* native DLSS mirror semantics. No black-hole split is needed in this path.
   T34/T16 get rigid class-1 surface motion. T34 is additionally tagged as an
   animated texture for DLSS; future reflection-camera MVs can use the bridge's
   reflection-MV input without changing this geometry capture. */
/* retain correct scene MVs; use only NVIDIA's per-pixel current-color
   bias on newly uncovered mirror silhouettes. Zero mask everywhere else.
   Four A/B modes plus safe OFF; no forced out-of-bounds motion vectors. */
static volatile LONG world_mode = 0; /* 0 OFF; 1 sampling debug; 2 backplate preview; 3 independent world + native mirror overlay */
static volatile LONG fringe_mode = 7; /* latched at pre-NGX for same-pass post-NGX coverage */
/* cautious camera routing. AX hashes are positive cockpit evidence only.
   T34/T16 absence is NOT an authoritative camera signal; bonnet classification
   is bounded/heuristic and can always be overridden manually. */
static LONG64 rear_scene_resolve=-1;
static volatile LONG view_active=1; /* conservative chase until identified */
static volatile LONG view_auto=1;
/* true viewpoint evidence (root22 camera relative to confirmed class1
 * vehicle base transform). A missing cockpit material is never negative evidence.
 * Keep conservative chase until five coherent frame observations agree. */
static volatile LONG camdetect_candidate_view=1,camdetect_candidate_streak;
static volatile LONG64 camdetect_camera_samples,camdetect_camera_missing;
static volatile LONG camdetect_last_radius_mm;
static LONG camdetect_detect_camera_view(LONG64 rs);
static volatile LONG64 view_cockpit_last=-1, view_t16_last=-1, view_t34_last=-1;
static volatile LONG view_cockpit_streak, view_t16_streak, view_t34_streak;
static volatile LONG64 view_transition_resolve=-1;
static volatile LONG view_gameplay_enabled;
/* declarations are visible to the existing hooks and hotkey handlers;
 * the implementation is included below, after the mirror view prerequisites. */
static volatile LONG rear_mode=178, rear_ready; /* rear mirror mode: 70, 178 or 208; 178 is the default */
static volatile LONG64 rear_mode_enter_resolve;
static ID3D12CommandQueue *main_game_queue;
static IDXGISwapChain *main_swapchain;
static int rear_active(void);
static void rear_scene_barrier_observe(const D3D12_RESOURCE_BARRIER *, UINT);
static void rear_fm5_on_barrier(ID3D12GraphicsCommandList *, const D3D12_RESOURCE_BARRIER *, UINT);

static const char *view_name(LONG v){
    return v==2?"COCKPIT":(v==3?"BONNET":"CHASE");
}
static LONG view_current(void){return InterlockedCompareExchange(&view_active,0,0);}
static int view_chase(void){return view_current()==1;}
/* In chase view M/L and the CNN presets (C/E/F) bypass the mirror isolation: CNN presets get their mirror housings
   and the whole car from the separate car pass, M/L run plain DLAA. J/K keep the isolated mirror fix.
   Cockpit/bonnet always split T34. */
/* Car pass scope (Ctrl+Shift+F1): bit0 = also on K (replaces the chase mirror fix), bit1 = also in cinematic/replay routes. */
static volatile LONG car_scope; /* always 0: game cameras in replays get the car pass, cinematic cameras do not */
/* Edge smoothing of the car pass composite (Ctrl+Shift+F8): 0 hard, 1..3 progressively softer. */
static volatile LONG car_smooth=3; /* softest edge blend (fixed) */
static int car_pass_wanted(void){return !dlss_m_policy();} /* every preset except M; player car only */
static int chase_bypass_policy(void){return dlss_m_policy() || car_pass_wanted();}
static int view_mirror_isolated(void){return !chase_bypass_policy() || !view_chase();}
/* coverage AA + mirror optional housing-in-NGX comparison.
   OFF remains the fringe ghost-free baseline. */
static volatile LONG mirror_aa_mode; /* 0..5 mirror restore, 6 mirror T16 in NGX, 7 housing mirror jitter OFF, 8 + 4x housing coverage */
static volatile LONG mirror_frame_mode; /* latched with world inputs, not live hotkey */
static void mirror_invalidate(void); /* frame history reset on camera cut / preset change */


static volatile LONG64 shadow_eligible;

static int self_hist_valid;
static float self_hist_jx, self_hist_jy;
static UINT self_mv_w, self_mv_h;
static ID3D12DescriptorHeap *self_mv_heap;
static UINT self_mv_inc;
/* Full-resolution semantic object MV support. GenerateVelocity already exposes a
   per-class current->previous transform block; copy it once per frame into a private
   upload buffer and evaluate it at 4K for nonzero stencil classes. Class 0 continues
   to use our high-precision geometry-camera reprojection. */
static ID3D12Resource *self_obj_rows_buf;
static void *self_obj_rows_mapped;
#define SELF_OBJ_CLASSES 17 /* FM5: VelocityTransformArray[17] (FM6: 26) */
#define SELF_OBJ_ROWS (SELF_OBJ_CLASSES * 4)
#define SELF_OBJ_UPLOAD_SLOTS 32
typedef struct {
    LONG64 resolve_id;
    UINT valid;
    UINT rows[SELF_OBJ_ROWS * 4];
} ObjectMvSnapshot;
static ObjectMvSnapshot object_mv_snapshot[SELF_OBJ_UPLOAD_SLOTS];
static SRWLOCK object_mv_lock = SRWLOCK_INIT;
static ID3D12DescriptorHeap *self_mv_rtv_heap;
static UINT self_mv_rtv_inc;
static ID3D12RootSignature *self_mv_rs;
static ID3D12PipelineState *self_mv_pso;
static int self_mv_failed;
static int self_mv_history_valid;
static float self_mv_prev_vp[16];
static LONG64 self_last_color_id;
static ID3D12Resource *self_last_reactive;
/* photo mode can render with root22 View diverging from FinalCombine View.
   Use FinalCombine View only during sustained moderate divergence; keep root22 elsewhere. */
static int self_final_view_camera_active;
/* an opt-in class-1-only camera-pair probe. gameplay guard's world/cockpit
   reconstruction and photo camera selection are untouched by default. */
/* confirmed class1 cockpit fix is now the initial mode. B still A/Bs. */
static volatile LONG class1_root22_mode = 1;
/* Forensic view layout only; no runtime rendering changes. */
static float class1_previous_root22_vp[16];
static LONG64 class1_previous_root22_resolve = -1;
static volatile LONG64 class1_replacements;

/* 2F4S gameplay is fail-safe to the proven gameplay guard scene_color path.
   Native velocity is used only as positive evidence to learn stable gameplay producer
   signatures; MV staleness, allocation changes and opponent/class-7 presence are never
   used to switch away from gameplay. */
static volatile LONG64 colorwriter_semantic_hint = -1; /* diagnostics only */
static volatile LONG colorwriter_semantic_mask;        /* diagnostics only */
#define FINAL_ROUTE_GAMEPLAY_WRITER_SLOTS 4
#define FINAL_ROUTE_CINEMATIC_WRITER_SLOTS 8
static DWORD final_route_gameplay_writer_ps[FINAL_ROUTE_GAMEPLAY_WRITER_SLOTS][4];
static volatile LONG final_route_gameplay_writer_count;
static DWORD final_route_learn_ps[4];
static volatile LONG final_route_learn_valid;
static volatile LONG final_route_learn_streak;
static DWORD final_route_cinematic_writer_ps[FINAL_ROUTE_CINEMATIC_WRITER_SLOTS][4];
static volatile LONG final_route_cinematic_writer_count;
static DWORD final_route_cine_learn_ps[4];
static volatile LONG final_route_cine_learn_valid;
static volatile LONG final_route_cine_learn_streak;
static volatile LONG final_route_final;
static volatile LONG final_route_native_fresh_2f4s;
static volatile LONG final_route_native_fresh_streak_2f4s;

/* 2F4S color source. Defaults to the verified FINAL
   mode, with current-producer checks and the original scene fallback intact. */
static volatile LONG final_route_color_override = 1; /* default FINAL; 0=AUTO, 1=FINAL, 2=SCENE */
/* 2F4S depth source. Defaults to the
   verified live-scene depth branch for 2F4S only. */
static volatile LONG depth_guard_no_cut; /* 0 camera cut cut guard, 1 bypass (diagnostic) */
static volatile LONG depth_guard_force_scene = 1; /* default SCENE for 2F4S only; 0=gameplay guard auto */
static volatile LONG final_route_trace_budget;

/* Lightweight F11-triggered replay presentation trace. */
static volatile LONG64 mv_seq;          /* motion-vector passes recorded; declared early for the F11 trace */

/* Latest selector-derived transform-array offset. FinalCombine binds the same Post[]
   transform block, so this remains valid when cockpit view stops issuing GenerateVelocity. */
static volatile LONG object_velocity_offset;

/* Scene geometry camera latch. FM5 root 22 is a global per-frame scene camera CBV on
   dsv_scene geometry draws. It can diverge from FinalCombine ViewMtx during abrupt
   throttle/brake camera motion, exactly where road reprojection otherwise breaks. */
#define SCENE_GEOM_CAMERA_RING 16
typedef struct {
    LONG64 resolve_hint;
    LONG64 present;
    UINT64 cbv_gpu;
    float view[16];
    BOOL valid;
} SceneGeomCamera;
static SceneGeomCamera scene_geom_camera[SCENE_GEOM_CAMERA_RING];
static SRWLOCK scene_geom_camera_lock = SRWLOCK_INIT;
/* capture_009 proves root22's View matrix is bit-identical across all scene draws
   belonging to one resolve frame. Latch once; do not rescan mapped CB metadata on
   every draw call. */
static volatile LONG64 scene_geom_latched_hint;

/* live per-semantic object origins reconstructed from the actual stencil-
   writing scene draws. gameplay guard showed root CBV 23 has this stable layout on FM5
   vehicle/interior geometry:

       M0 = objectBase * localPart
       M3 = localPart

   and M0 * inverse(M3) collapses to the same base transform for every draw that
   writes a given stencil class. In the captured cockpit run that base transform is
   a pure translation for classes 1,7,9,10,12,13,14. We only need that translation
   to recreate the current->previous clip transform while GenerateVelocity is stale.

   The ring is keyed by the same resolve hint used by the scene-camera latch so the
   current and previous semantic transforms line up with the DLAA color frame. */
#define COCKPIT_OBJ_RING 32
typedef struct {
    LONG64 resolve_hint;
    UINT candidate_mask;
    UINT confirmed_mask;
    float world[SELF_OBJ_CLASSES][16];
    UINT confirmations[SELF_OBJ_CLASSES];
    /* Rigid mesh-part transforms (with a local pivot offset), per class, in draw order. They move with the
       object exactly like the entity basis does; used only when no entity basis was seen for the class. */
    float lw[SELF_OBJ_CLASSES][4][16];
    UINT lconf[SELF_OBJ_CLASSES][4];
    float lpiv[SELF_OBJ_CLASSES][4][3]; /* local pivot of each part (M3 translation): identifies the same part across frames */
    UINT ln[SELF_OBJ_CLASSES];
    UINT lscans[SELF_OBJ_CLASSES];
} CockpitObjectFrame;
static CockpitObjectFrame cockpit_object_frame[COCKPIT_OBJ_RING];
static SRWLOCK cockpit_object_lock = SRWLOCK_INIT;
static volatile LONG64 cockpit_object_last_log_resolve = -1;

/* Game-owned native half-resolution MV target, borrowed and tracked through barriers. */
static ID3D12Resource *native_mv_tex;
static UINT native_mv_w, native_mv_h;
static volatile LONG native_mv_state = D3D12_RESOURCE_STATE_RENDER_TARGET;

/* FM5's velocity-like SRV actually consumed by FinalCombine (root 17 / slot 3). */
static ID3D12Resource *final_velocity_tex;
static volatile LONG final_velocity_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
static volatile LONG final_velocity_state_valid;
/* FM5 FinalCombine full-resolution stencil/class resource. Used for 4K semantic object MV and capture. */
static ID3D12Resource *forensic_stencil_tex;

/* Runtime-compiled point expansion used by F9 modes 1..3. */
/* Isolated pixel-shader class0 gate. Modes 0-2 never touch this path. */
static volatile LONG64 present_count;
/* Ctrl+Shift+F5: widen where generated DLSS viewport jitter is applied.
   0=exact scene color+DSV pair (v6 baseline).
   2=all full-resolution depth-tested geometry draws, regardless of render target.
   The latter intentionally tests offscreen/G-buffer vehicle passes that the old
   scene-color-only GEOMETRY mode could never reach. */
static volatile LONG jitter_coverage_mode = 2;
/* Ctrl+Shift+F8: FM5's GenerateVelocity object transforms output NDC deltas.
   The hybrid self-MV texture otherwise stores UV deltas, so dynamic-object values
   must be multiplied by 0.5 before the common NGX render-size scale is applied. */
static volatile LONG object_mv_uv_fix = 1;
/* Ctrl+Shift+F4: minimum reactive-mask value on car pixels (history rejection), to test chase-view colour ghosting. */
/* Ctrl+Shift+F4: pass the self-MV reactive mask (NGX bias-current-color mask) to DLAA. It was computed but never
   handed to NGX, so every reactive change so far had no effect. {car floor, road rr/shadow scale, disocclusion}. */
static volatile LONG64 jitter_coverage_jittered_draws;
static volatile LONG64 jitter_coverage_raw_scene_draws;
/* FM5 frame-phase diagnostic. Present is not assumed to be the true scene-frame
   boundary; these counters let us correlate command recording order anyway. */
static volatile LONG64 phase_event_seq;
static volatile LONG64 mv_last_present = -1;
static volatile LONG64 mv_last_event = -1;
static volatile LONG64 resolve_last_present = -1;
static volatile LONG64 resolve_last_event = -1;
static volatile LONG phase_trace_remaining;
static volatile LONG64 resolve_seq;
/* track which EQAA resolve family produced the scene color consumed by FinalCombine. */
static volatile LONG active_resolve_role = ROLE_NONE;
static ID3D12Resource *retired[16];
static LONG64 retired_at[16];
static SRWLOCK mv_lock = SRWLOCK_INIT;

/* ---------------------------------------------------------------- originals */

static HRESULT(STDMETHODCALLTYPE *real_CreateGraphicsPipelineState)(ID3D12Device *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreateCommandList)(ID3D12Device *, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator *, ID3D12PipelineState *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreateCommittedResource)(ID3D12Device *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreatePlacedResource)(ID3D12Device *, ID3D12Heap *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
static HRESULT(STDMETHODCALLTYPE *real_CreateRootSignature)(ID3D12Device *, UINT, const void *, SIZE_T, REFIID, void **);
static void(STDMETHODCALLTYPE *real_CreateShaderResourceView)(ID3D12Device *, ID3D12Resource *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CreateConstantBufferView)(ID3D12Device *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CreateUnorderedAccessView)(ID3D12Device *, ID3D12Resource *, ID3D12Resource *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CopyDescriptorsSimple)(ID3D12Device *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
static void(STDMETHODCALLTYPE *real_CopyDescriptors)(ID3D12Device *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, D3D12_DESCRIPTOR_HEAP_TYPE);
static HRESULT(STDMETHODCALLTYPE *real_Reset)(ID3D12GraphicsCommandList *, ID3D12CommandAllocator *, ID3D12PipelineState *);
static void(STDMETHODCALLTYPE *real_SetPipelineState)(ID3D12GraphicsCommandList *, ID3D12PipelineState *);
static void(STDMETHODCALLTYPE *real_OMSetRenderTargets)(ID3D12GraphicsCommandList *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE *);
static void(STDMETHODCALLTYPE *real_OMSetStencilRef)(ID3D12GraphicsCommandList *, UINT);
static void(STDMETHODCALLTYPE *real_RSSetViewports)(ID3D12GraphicsCommandList *, UINT, const D3D12_VIEWPORT *);
static void(STDMETHODCALLTYPE *real_RSSetScissorRects)(ID3D12GraphicsCommandList *, UINT, const D3D12_RECT *);
static void(STDMETHODCALLTYPE *real_ClearDepthStencilView)(ID3D12GraphicsCommandList *, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT *);
static void(STDMETHODCALLTYPE *real_DrawInstanced)(ID3D12GraphicsCommandList *, UINT, UINT, UINT, UINT);
static void(STDMETHODCALLTYPE *real_DrawIndexedInstanced)(ID3D12GraphicsCommandList *, UINT, UINT, UINT, INT, UINT);
static void(STDMETHODCALLTYPE *real_IASetPrimitiveTopology)(ID3D12GraphicsCommandList *, D3D12_PRIMITIVE_TOPOLOGY);
static void(STDMETHODCALLTYPE *real_IASetIndexBuffer)(ID3D12GraphicsCommandList *, const D3D12_INDEX_BUFFER_VIEW *);
static void(STDMETHODCALLTYPE *real_IASetVertexBuffers)(ID3D12GraphicsCommandList *, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW *);
static void(STDMETHODCALLTYPE *real_ResourceBarrier)(ID3D12GraphicsCommandList *, UINT, const D3D12_RESOURCE_BARRIER *);
static void(STDMETHODCALLTYPE *real_SetDescriptorHeaps)(ID3D12GraphicsCommandList *, UINT, ID3D12DescriptorHeap *const *);
static void(STDMETHODCALLTYPE *real_SetComputeRootSignature)(ID3D12GraphicsCommandList *, ID3D12RootSignature *);
static void(STDMETHODCALLTYPE *real_SetComputeRootDescriptorTable)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_SetComputeRoot32BitConstant)(ID3D12GraphicsCommandList *, UINT, UINT, UINT);
static void(STDMETHODCALLTYPE *real_SetComputeRoot32BitConstants)(ID3D12GraphicsCommandList *, UINT, UINT, const void *, UINT);
static void(STDMETHODCALLTYPE *real_SetComputeRootConstantBufferView)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
static void(STDMETHODCALLTYPE *real_SetComputeRootShaderResourceView)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
static void(STDMETHODCALLTYPE *real_SetComputeRootUnorderedAccessView)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootSignature)(ID3D12GraphicsCommandList *, ID3D12RootSignature *);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootDescriptorTable)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_SetGraphicsRoot32BitConstant)(ID3D12GraphicsCommandList *, UINT, UINT, UINT);
static void(STDMETHODCALLTYPE *real_SetGraphicsRoot32BitConstants)(ID3D12GraphicsCommandList *, UINT, UINT, const void *, UINT);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootConstantBufferView)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootShaderResourceView)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
static void(STDMETHODCALLTYPE *real_SetGraphicsRootUnorderedAccessView)(ID3D12GraphicsCommandList *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
static HRESULT(STDMETHODCALLTYPE *real_ResourceMap)(ID3D12Resource *, UINT, const D3D12_RANGE *, void **);
static void(STDMETHODCALLTYPE *real_ResourceUnmap)(ID3D12Resource *, UINT, const D3D12_RANGE *);
static HRESULT STDMETHODCALLTYPE hook_ResourceMap(ID3D12Resource *, UINT, const D3D12_RANGE *, void **);
static void STDMETHODCALLTYPE hook_ResourceUnmap(ID3D12Resource *, UINT, const D3D12_RANGE *);
static void(STDMETHODCALLTYPE *real_CreateRenderTargetView)(ID3D12Device *, ID3D12Resource *, const D3D12_RENDER_TARGET_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
static void(STDMETHODCALLTYPE *real_CreateDepthStencilView)(ID3D12Device *, ID3D12Resource *, const D3D12_DEPTH_STENCIL_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);

/* ---------------------------------------------------------------- FM5 shader discovery */

static SRWLOCK scan_lock = SRWLOCK_INIT;

/* Map runtime PSOs back to their DXBC hashes so likely fullscreen passes can be traced. */
typedef struct ScanPsoMapEntry {
    ID3D12PipelineState *pso;
    DWORD hash[4];
    volatile LONG64 hits;
    UINT blend_enable;
    UINT src_blend;
    UINT dst_blend;
    UINT blend_op;
    UINT depth_enable;
    UINT stencil_enable;
    UINT stencil_read_mask;
    UINT stencil_write_mask;
    UINT front_stencil_func;
    UINT front_stencil_fail;
    UINT front_stencil_depth_fail;
    UINT front_stencil_pass;
    UINT back_stencil_func;
    UINT back_stencil_fail;
    UINT back_stencil_depth_fail;
    UINT back_stencil_pass;
    DWORD vs_hash[4];
    UINT num_rt;
    UINT rtv0_format;
    ID3D12RootSignature *root_signature;
    BYTE *ps_copy;
    SIZE_T ps_size;
    BYTE *vs_copy;
    SIZE_T vs_size;
} ScanPsoMapEntry;

#define SCAN_PSO_MAP_SIZE 16384
#define SCAN_PSO_PROBE 32
static ScanPsoMapEntry scan_pso_map[SCAN_PSO_MAP_SIZE];
static volatile LONG scan_swap_w, scan_swap_h;

static UINT scan_pso_slot(ID3D12PipelineState *pso) {
    UINT64 v = (UINT64)(uintptr_t)pso >> 4;
    return (UINT)((v * 0x9E3779B97F4A7C15ull) >> 50) & (SCAN_PSO_MAP_SIZE - 1);
}

static void scan_register_pso(ID3D12PipelineState *pso, const DWORD h[4],
                              const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d) {
    if (!pso) return;
    UINT base = scan_pso_slot(pso);
    AcquireSRWLockExclusive(&scan_lock);
    for (UINT i = 0; i < SCAN_PSO_PROBE; ++i) {
        ScanPsoMapEntry *e = &scan_pso_map[(base + i) & (SCAN_PSO_MAP_SIZE - 1)];
        if (!e->pso || e->pso == pso) {
            int fresh = e->pso == NULL;
            e->pso = pso;
            memcpy(e->hash, h, 16);
            if (d) {
                e->blend_enable = d->BlendState.RenderTarget[0].BlendEnable ? 1u : 0u;
                e->src_blend = (UINT)d->BlendState.RenderTarget[0].SrcBlend;
                e->dst_blend = (UINT)d->BlendState.RenderTarget[0].DestBlend;
                e->blend_op = (UINT)d->BlendState.RenderTarget[0].BlendOp;
                e->depth_enable = d->DepthStencilState.DepthEnable ? 1u : 0u;
                e->stencil_enable = d->DepthStencilState.StencilEnable ? 1u : 0u;
                e->stencil_read_mask = d->DepthStencilState.StencilReadMask;
                e->stencil_write_mask = d->DepthStencilState.StencilWriteMask;
                e->front_stencil_func = (UINT)d->DepthStencilState.FrontFace.StencilFunc;
                e->front_stencil_fail = (UINT)d->DepthStencilState.FrontFace.StencilFailOp;
                e->front_stencil_depth_fail = (UINT)d->DepthStencilState.FrontFace.StencilDepthFailOp;
                e->front_stencil_pass = (UINT)d->DepthStencilState.FrontFace.StencilPassOp;
                e->back_stencil_func = (UINT)d->DepthStencilState.BackFace.StencilFunc;
                e->back_stencil_fail = (UINT)d->DepthStencilState.BackFace.StencilFailOp;
                e->back_stencil_depth_fail = (UINT)d->DepthStencilState.BackFace.StencilDepthFailOp;
                e->back_stencil_pass = (UINT)d->DepthStencilState.BackFace.StencilPassOp;
                memset(e->vs_hash, 0, sizeof(e->vs_hash));
                if (d->VS.pShaderBytecode && d->VS.BytecodeLength >= 20 &&
                    !memcmp(d->VS.pShaderBytecode, "DXBC", 4))
                    memcpy(e->vs_hash, (const BYTE *)d->VS.pShaderBytecode + 4, 16);
                e->num_rt = d->NumRenderTargets;
                e->rtv0_format = d->NumRenderTargets ? (UINT)d->RTVFormats[0] : 0u;
                e->root_signature = d->pRootSignature;
                if (fresh && d->PS.pShaderBytecode && d->PS.BytecodeLength &&
                    d->PS.BytecodeLength <= (1u << 20)) {
                    e->ps_copy = (BYTE *)HeapAlloc(GetProcessHeap(), 0, d->PS.BytecodeLength);
                    if (e->ps_copy) {
                        memcpy(e->ps_copy, d->PS.pShaderBytecode, d->PS.BytecodeLength);
                        e->ps_size = d->PS.BytecodeLength;
                    }
                }
                if (fresh && d->VS.pShaderBytecode && d->VS.BytecodeLength &&
                    d->VS.BytecodeLength <= (1u << 20)) {
                    e->vs_copy = (BYTE *)HeapAlloc(GetProcessHeap(), 0, d->VS.BytecodeLength);
                    if (e->vs_copy) {
                        memcpy(e->vs_copy, d->VS.pShaderBytecode, d->VS.BytecodeLength);
                        e->vs_size = d->VS.BytecodeLength;
                    }
                }
            }
            ReleaseSRWLockExclusive(&scan_lock);
            return;
        }
    }
    ReleaseSRWLockExclusive(&scan_lock);
    static LONG warned;
    if (!InterlockedExchange(&warned, 1)) log_msg("SCAN: runtime PSO map probe overflow");
}

static ScanPsoMapEntry *scan_find_pso(ID3D12PipelineState *pso) {
    if (!pso) return NULL;
    UINT base = scan_pso_slot(pso);
    for (UINT i = 0; i < SCAN_PSO_PROBE; ++i) {
        ScanPsoMapEntry *e = &scan_pso_map[(base + i) & (SCAN_PSO_MAP_SIZE - 1)];
        if (e->pso == pso) return e;
        if (!e->pso) break;
    }
    return NULL;
}

static int hash_role(const DWORD h[4]) {
    /* FM5 ImageProcessor_GenerateVelocity */
    static const DWORD MV[4] = {0x52eefe02, 0x551a7f7b, 0xcdeb4e4e, 0x4665a192};
    /* FM5 ImageProcessor_EQAADownsampleColor_4Frag_8Samp_TonemapAA (menus, showroom, some cinematics) */
    static const DWORD RESOLVE_4F8S[4] = {0x5502236b, 0xfad47c48, 0x6f6da2f7, 0x888717ea};
    /* FM5 ImageProcessor_EQAADownsampleColor_2Frag_4Samp and its _TonemapAA variant: both seen during races */
    static const DWORD RESOLVE_2F4S[4] = {0x6044886b, 0x3f2978aa, 0x420de045, 0x10052c24};
    static const DWORD RESOLVE_2F4S_TONEMAP[4] = {0xddc6f815, 0xdffbeb52, 0xb367e809, 0xd9aae3a0};
    /* FM5 ImageProcessor_FinalCombine */
    static const DWORD FINAL_COMBINE[4] = {0xeaad88ce, 0x80aadcfa, 0x5edeee2e, 0x91618353};
    if (!memcmp(h, MV, 16)) return ROLE_MV;
    if (!memcmp(h, RESOLVE_4F8S, 16)) return ROLE_RESOLVE_4F8S;
    if (!memcmp(h, RESOLVE_2F4S, 16) || !memcmp(h, RESOLVE_2F4S_TONEMAP, 16)) return ROLE_RESOLVE_2F4S;
    if (!memcmp(h, FINAL_COMBINE, 16)) return ROLE_FINAL_COMBINE;
    return ROLE_NONE;
}

static const char *role_name(int role) {
    switch (role) {
    case ROLE_MV: return "MV";
    case ROLE_RESOLVE_4F8S: return "RESOLVE-4F8S";
    case ROLE_RESOLVE_2F4S: return "RESOLVE-2F4S";
    case ROLE_FINAL_COMBINE: return "FINAL-COMBINE";
    default: return "NONE";
    }
}

static int fm5_claim_logged;
static void scan_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, ID3D12PipelineState *pso, const char *source) {
    (void)source;
    if (!d || !d->PS.pShaderBytecode || d->PS.BytecodeLength < 20 ||
        memcmp(d->PS.pShaderBytecode, "DXBC", 4)) return;
    DWORD h[4];
    memcpy(h, (const BYTE *)d->PS.pShaderBytecode + 4, 16);
    if (hash_role(h) != ROLE_NONE && engine_claim(ENGINE_FM5) && !fm5_claim_logged) {
        fm5_claim_logged = 1;
        log_msg("FM5 shader recognised: FM5 engine owns this process");
    }
    /* Keep hashes for all runtime PSOs so diagnostics can identify previously unknown passes. */
    scan_register_pso(pso, h, d);
}

static int shader_role(const D3D12_SHADER_BYTECODE *ps) {
    if (!ps || !ps->pShaderBytecode || ps->BytecodeLength < 20 ||
        memcmp(ps->pShaderBytecode, "DXBC", 4)) return ROLE_NONE;
    DWORD h[4];
    memcpy(h, (const BYTE *)ps->pShaderBytecode + 4, 16);
    return hash_role(h);
}

/* ---------------------------------------------------------------- PSO hook */

static int pso_known(ID3D12PipelineState *pso);

typedef HRESULT(WINAPI *PfnD3DDisassemble)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob **);

typedef struct {
    BYTE *vs;
    SIZE_T vs_size;
    BYTE *ps;
    SIZE_T ps_size;
    ID3D12RootSignature *root;
    volatile LONG ready;
} ForensicShaderAssets;

static ForensicShaderAssets forensic_resolve_assets;
static ForensicShaderAssets forensic_mv_assets;
static ForensicShaderAssets forensic_final_assets;

static void forensic_capture_shader_assets(int role, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc) {
    if (!desc || (role != ROLE_RESOLVE_2F4S && role != ROLE_MV && role != ROLE_FINAL_COMBINE)) return;
    ForensicShaderAssets *a = role == ROLE_RESOLVE_2F4S ? &forensic_resolve_assets :
        (role == ROLE_MV ? &forensic_mv_assets : &forensic_final_assets);
    if (InterlockedCompareExchange(&a->ready, 0, 0)) return;
    BYTE *vs = NULL, *ps = NULL;
    if (desc->VS.pShaderBytecode && desc->VS.BytecodeLength) {
        vs = (BYTE *)HeapAlloc(GetProcessHeap(), 0, desc->VS.BytecodeLength);
        if (vs) memcpy(vs, desc->VS.pShaderBytecode, desc->VS.BytecodeLength);
    }
    if (desc->PS.pShaderBytecode && desc->PS.BytecodeLength) {
        ps = (BYTE *)HeapAlloc(GetProcessHeap(), 0, desc->PS.BytecodeLength);
        if (ps) memcpy(ps, desc->PS.pShaderBytecode, desc->PS.BytecodeLength);
    }
    if ((desc->VS.BytecodeLength && !vs) || (desc->PS.BytecodeLength && !ps)) {
        if (vs) HeapFree(GetProcessHeap(), 0, vs);
        if (ps) HeapFree(GetProcessHeap(), 0, ps);
        return;
    }
    a->vs = vs;
    a->vs_size = desc->VS.BytecodeLength;
    a->ps = ps;
    a->ps_size = desc->PS.BytecodeLength;
    a->root = desc->pRootSignature;
    InterlockedExchange(&a->ready, 1);
    log_msg("SELF-MV: cached exact %s VS=%llu PS=%llu root=%p", role_name(role),
            (unsigned long long)a->vs_size, (unsigned long long)a->ps_size, (void *)a->root);
}

typedef HRESULT(WINAPI *PfnD3DCompileRecon)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
        LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static HRESULT compile_mv_recon_ps(ID3DBlob **out_blob) {
    static HMODULE compiler_module; /* Keep loaded for the lifetime of returned ID3DBlob COM objects. */
    static const char src[] =
        "Texture2D<float4> txWorldDepth : register(t0);\n"
        "Texture2D<uint4> txWorldStencil : register(t1);\n"
        "SamplerState NativeDepthSampler : register(s0);\n"
        "cbuffer TexDimCB : register(b0) { float4 TexBlock[17]; };\n"
        "cbuffer PostCB : register(b1) { float4 Post[109]; };\n"
        "cbuffer NativeRoot : register(b13) { uint2 NativeSelector; };\n"
        "struct IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
        "float2 calc_mv(uint st, uint velocityOffset, float2 cur, float depth) {\n"
        "  uint b = 26 + velocityOffset + st * 4;\n"
        "  float4 a = Post[b+0], c = Post[b+1], d = Post[b+2], e = Post[b+3];\n"
        "  float3 q = cur.x * a.xyw + cur.y * c.xyw + depth * d.xyw + e.xyw;\n"
        "  if (abs(q.z) < 1e-8) return float2(0.0,0.0);\n"
        "  float2 mv = q.xy / q.z - cur;\n"
        "  mv.y = -mv.y;\n"
        "  float n = length(mv);\n"
        "  if (n > 0.1) mv *= 0.1 / n;\n"
        "  return mv;\n"
        "}\n"
        "float4 main(IN i) : SV_TARGET {\n"
        "  uint selector = NativeSelector.x;\n"
        "  uint control = (selector >> 8) & 255;\n"
        "  uint texSelector = selector & 15;\n"
        "  uint velocityOffset = (selector >> 4) & 15;\n"
        "  float2 dims = TexBlock[texSelector + 1].xy;\n"
        "  bool nativeGrid = (control == 28 || control == 29);\n"
        "  bool nativeSample = (control == 27 || control == 29);\n"
        "  float2 evalUv = i.uv;\n"
        "  if (nativeGrid) {\n"
        "    float2 halfDims = max(dims * 0.5, float2(1.0,1.0));\n"
        "    float2 hp = floor(i.uv * halfDims);\n"
        "    evalUv = (hp + 0.5) / halfDims;\n"
        "  }\n"
        "  uint2 p = (uint2)min(max(evalUv * dims, float2(0.0,0.0)), dims - float2(1.0,1.0));\n"
        "  uint st = txWorldStencil.Load(int3(p,0)).x;\n"
        "  float2 cur = float2(evalUv.x * 2.0 - 1.0, 1.0 - evalUv.y * 2.0);\n"
        "  if (control == 60) {\n"
        "    float2 cameraMv = calc_mv(0, velocityOffset, cur, 1.0);\n"
        "    return float4(cameraMv, 0.0, 0.0);\n"
        "  }\n"
        "  if (control == 61) return float4(st == 0 ? 1.0 : 0.0, 0.0, 0.0, 0.0);\n"
        "  if (st >= 17) return float4(0.0,0.0,0.0,0.0);\n"
        "  float depth = nativeSample ? txWorldDepth.SampleLevel(NativeDepthSampler, evalUv, 0.0).x : txWorldDepth.Load(int3(p,0)).x;\n"
        "  float2 mv = calc_mv(st, velocityOffset, cur, depth);\n"
        "  if (st == 0 && (control == 22 || (control >= 27 && control <= 29))) {\n"
        "    float2 px = mv * dims * 0.5;\n"
        "    if (length(px) < 1.0) mv = float2(0.0,0.0);\n"
        "  }\n"
        "  if (st == 0 && (control == 23 || control == 24)) {\n"
        "    float n = length(mv * dims * 0.5);\n"
        "    float lo = (control == 23) ? 0.5 : 1.0;\n"
        "    float hi = (control == 23) ? 2.0 : 3.0;\n"
        "    mv *= smoothstep(lo, hi, n);\n"
        "  }\n"
        "  if (st == 0 && (control == 40 || control == 42 || control == 43)) {\n"
        "    float2 cameraMv = calc_mv(0, velocityOffset, cur, 1.0);\n"
        "    float strength = (control == 40) ? 1.0 : ((control == 42) ? 0.75 : 0.50);\n"
        "    mv -= cameraMv * strength;\n"
        "  }\n"
        "  return float4(mv, 0.0, 0.0);\n"
        "}\n";
    if (!out_blob) return E_INVALIDARG;
    *out_blob = NULL;
    HMODULE comp = compiler_module;
    if (!comp) {
        comp = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!comp) return HRESULT_FROM_WIN32(GetLastError());
        compiler_module = comp;
    }
    PfnD3DCompileRecon fn = NULL;
    *(FARPROC *)&fn = GetProcAddress(comp, "D3DCompile");
    if (!fn) {
        DWORD e = GetLastError();
        return HRESULT_FROM_WIN32(e ? e : ERROR_PROC_NOT_FOUND);
    }
    ID3DBlob *err = NULL;
    HRESULT hr = fn(src, sizeof(src) - 1, "fm5_mv_recon", NULL, NULL, "main", "ps_5_0",
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out_blob, &err);
    if (FAILED(hr) && err) {
        log_msg("MVRECON: custom PS compile failed: %.*s", (int)err->lpVtbl->GetBufferSize(err),
                (const char *)err->lpVtbl->GetBufferPointer(err));
    }
    if (err) err->lpVtbl->Release(err);
    /* Do not FreeLibrary(comp): ID3DBlob's vtable is implemented by d3dcompiler_47.dll. */
    return hr;
}

/* runtime shader discovery remains; obsolete shader sidecar dumps are disabled. */
static void dump_mv_shader_assets(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc) {
    static LONG once;
    if(desc && InterlockedCompareExchange(&once,1,0)==0)
        log_msg("FM5 [native MV] native MV shader identified; automatic DXBC/ASM/rootsig file dumps disabled");
}

static void remember_pso(ID3D12PipelineState *pso, ID3D12PipelineState *variant, ID3D12PipelineState *recon_variant, int role) {
    AcquireSRWLockExclusive(&pso_lock);
    int i = 0;
    for (; i < MAX_VARIANTS && variants[i].original; ++i) {
    }
    if (i < MAX_VARIANTS) {
        variants[i].original = pso;
        variants[i].variant = variant;
        variants[i].recon_variant = recon_variant;
        variants[i].role = role;
        variant = NULL;
        recon_variant = NULL;
    }
    ReleaseSRWLockExclusive(&pso_lock);
    if (variant) ID3D12PipelineState_Release(variant);
    if (recon_variant) ID3D12PipelineState_Release(recon_variant);
    if (variant || recon_variant) log_msg("PSO table full");
}

/* Records the game passes we key on. For FM5 MV we create two full-resolution replay PSOs:
   one keeps the native pixel shader unchanged, and one uses our reconstruction shader while
   preserving FM5's original VS, root signature, depth/stencil SRVs and velocity transform CBs. */
static void mirror_mask_record_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, ID3D12PipelineState *original);
/* remember the native VS + input layout for eligible rear geometry.
   Do not create variants on startup or on the native PSO creation path. */
#define OBJMV_PSO_CAP 512u
#define OBJMV_INPUT_CAP 32u
typedef struct {
    ID3D12PipelineState *original,*velocity;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
    D3D12_INPUT_ELEMENT_DESC input[OBJMV_INPUT_CAP];
    char semantic[OBJMV_INPUT_CAP][48];
    LONG failed;
} ObjectPso;
static ObjectPso objmv_psos[OBJMV_PSO_CAP];
static SRWLOCK objmv_pso_lock=SRWLOCK_INIT;
static UINT objmv_pso_slot(ID3D12PipelineState *p){
    return (UINT)(((UINT64)(uintptr_t)p>>4)*0x9E3779B97F4A7C15ull>>55)&(OBJMV_PSO_CAP-1u);
}
static void objmv_register_geometry_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d,ID3D12PipelineState *p){
    if(!d||!p||d->NumRenderTargets!=1||d->RTVFormats[0]!=DXGI_FORMAT_R11G11B10_FLOAT||
       d->DSVFormat!=DXGI_FORMAT_D32_FLOAT_S8X24_UINT||d->SampleDesc.Count!=1||
       !d->DepthStencilState.DepthEnable||d->DepthStencilState.DepthWriteMask!=D3D12_DEPTH_WRITE_MASK_ALL||
       d->PrimitiveTopologyType!=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE||
       d->HS.BytecodeLength||d->DS.BytecodeLength||d->GS.BytecodeLength||
       !d->VS.BytecodeLength||d->InputLayout.NumElements>OBJMV_INPUT_CAP||
       d->StreamOutput.NumEntries)return;
    ScanPsoMapEntry *meta=scan_find_pso(p);
    if(!meta||!meta->vs_copy||!meta->vs_size)return;
    AcquireSRWLockExclusive(&objmv_pso_lock);
    UINT slot=objmv_pso_slot(p);
    for(UINT i=0;i<16;++i){
        ObjectPso *e=&objmv_psos[(slot+i)&(OBJMV_PSO_CAP-1)];
        if(e->original){if(e->original==p)break;continue;}
        e->desc=*d;
        e->desc.VS.pShaderBytecode=meta->vs_copy;
        e->desc.VS.BytecodeLength=meta->vs_size;
        e->desc.PS.pShaderBytecode=meta->ps_copy;
        e->desc.PS.BytecodeLength=meta->ps_copy?meta->ps_size:0;
        e->desc.CachedPSO.pCachedBlob=NULL;e->desc.CachedPSO.CachedBlobSizeInBytes=0;
        if(d->InputLayout.NumElements){
            int safe=1;
            for(UINT k=0;k<d->InputLayout.NumElements;++k){
                e->input[k]=d->InputLayout.pInputElementDescs[k];
                const char *name=e->input[k].SemanticName;
                if(!name||strlen(name)>=sizeof(e->semantic[k])){safe=0;break;}
                strcpy(e->semantic[k],name);e->input[k].SemanticName=e->semantic[k];
            }
            if(!safe){e->failed=1;break;}
            e->desc.InputLayout.pInputElementDescs=e->input;
        }
        e->original=p;break;
    }
    ReleaseSRWLockExclusive(&objmv_pso_lock);
}
static ObjectPso *objmv_find_geometry_pso(ID3D12PipelineState *p){
    if(!p)return NULL;
    UINT slot=objmv_pso_slot(p);
    for(UINT i=0;i<16;++i){
        ObjectPso *e=&objmv_psos[(slot+i)&(OBJMV_PSO_CAP-1)];
        if(e->original==p)return e;
        if(!e->original)return NULL;
    }
    return NULL;
}

static void consider_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, ID3D12PipelineState *pso) {
    if (!desc || !pso || !g_device) {
        return;
    }
    scan_pso(desc, pso, "graphics-pso");
    objmv_register_geometry_pso(desc,pso);
    mirror_mask_record_pso(desc, pso); /* trace IDs 34,16,40 only; no native draw alteration */
    int role = shader_role(&desc->PS);
    if (role == ROLE_NONE || pso_known(pso)) {
        return;
    }
    if (role != ROLE_MV) {
        forensic_capture_shader_assets(role, desc);
        remember_pso(pso, NULL, NULL, role);
        log_msg("FM5 candidate %s PSO found", role_name(role));
        return;
    }

    forensic_capture_shader_assets(role, desc);
    dump_mv_shader_assets(desc);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = *desc;
    /* d.PS stays byte-for-byte identical to FM5's ImageProcessor_GenerateVelocity PS. */
    d.NumRenderTargets = 1;
    for (int i = 0; i < 8; ++i) {
        d.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    d.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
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
    if (FAILED(vhr)) {
        log_msg("native motion-vector replay PSO failed 0x%08lx", vhr);
        return;
    }

    ID3D12PipelineState *recon_variant = NULL;
    ID3DBlob *recon_ps = NULL;
    HRESULT chr = compile_mv_recon_ps(&recon_ps);
    if (SUCCEEDED(chr) && recon_ps) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC rd = d;
        rd.PS.pShaderBytecode = recon_ps->lpVtbl->GetBufferPointer(recon_ps);
        rd.PS.BytecodeLength = recon_ps->lpVtbl->GetBufferSize(recon_ps);
        HRESULT rhr = real_CreateGraphicsPipelineState(g_device, &rd, &IID_ID3D12PipelineState,
                                                        (void **)&recon_variant);
        if (FAILED(rhr)) log_msg("MVRECON: custom full-resolution PSO failed 0x%08lx", rhr);
        recon_ps->lpVtbl->Release(recon_ps);
    } else {
        log_msg("MVRECON: custom shader unavailable 0x%08lx; native modes still work", chr);
    }

    int recon_ready = recon_variant != NULL;
    remember_pso(pso, variant, recon_variant, ROLE_MV);
    static LONG logged_mv;
    if (!InterlockedExchange(&logged_mv, 1)) {
        log_msg("motion-vector pass found; native replay + custom 4K reconstruction ready=%d", recon_ready);
    }
}

static HRESULT STDMETHODCALLTYPE hook_CreateGraphicsPipelineState(
    ID3D12Device *dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out) {
    if (!fm5_live()) return real_CreateGraphicsPipelineState(dev, desc, riid, out);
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
    if (!fm5_live()) return real_LoadGraphicsPipeline(lib, name, desc, riid, out);
    HRESULT hr = real_LoadGraphicsPipeline(lib, name, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        consider_pso(desc, (ID3D12PipelineState *)*out);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_CreatePipelineLibrary(ID3D12Device1 *dev, const void *blob, SIZE_T size,
                                                            REFIID riid, void **out) {
    if (!fm5_live()) return real_CreatePipelineLibrary(dev, blob, size, riid, out);
    HRESULT hr = real_CreatePipelineLibrary(dev, blob, size, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        patch_slot(VT_SLOT(*out, ID3D12PipelineLibraryVtbl, LoadGraphicsPipeline), (void *)hook_LoadGraphicsPipeline,
                   (void **)&real_LoadGraphicsPipeline);
        static LONG logged;
        if (!InterlockedExchange(&logged, 1)) {
            log_msg("pipeline library hooked");
        }
    }
    return hr;
}

static int pso_lookup(ID3D12PipelineState *pso, ID3D12PipelineState **variant, ID3D12PipelineState **recon_variant) {
    int role = ROLE_NONE;
    if (!pso) {
        return role;
    }
    AcquireSRWLockShared(&pso_lock);
    for (int i = 0; i < MAX_VARIANTS && variants[i].original; ++i) {
        if (variants[i].original == pso) {
            role = variants[i].role;
            if (variant) *variant = variants[i].variant;
            if (recon_variant) *recon_variant = variants[i].recon_variant;
            break;
        }
    }
    ReleaseSRWLockShared(&pso_lock);
    return role;
}

static int pso_known(ID3D12PipelineState *pso) {
    return pso_lookup(pso, NULL, NULL) != ROLE_NONE;
}

/* ---------------------------------------------------------------- command-list state */

#define MAX_TRACKED_ROOT_CONSTANTS 64

typedef struct {
    ID3D12GraphicsCommandList *list;
    ID3D12PipelineState *pso;
    UINT num_rtv;
    BOOL rtv_single;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[8];
    BOOL has_dsv;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv;
    UINT stencil_ref;
    BOOL stencil_ref_valid;
    BOOL dsv_scene;      /* exact FM5 scene color+depth pair is bound: viewports get DLSS jitter */
    BOOL vp_jittered;
    UINT num_vp, num_sc;
    D3D12_VIEWPORT vp[4]; /* as the game set them (unjittered) */
    D3D12_RECT sc[4];
    UINT num_heaps;
    ID3D12DescriptorHeap *heaps[2];
    ID3D12RootSignature *compute_rs;
    /* capture native compute state before inline NGX mutates this list.
       Tracking compute separately is essential: NGX's shader heaps and root
       tables must not leak into the game's later command list operations. */
    UINT compute_table_mask,compute_cbv_mask,compute_srv_mask,compute_uav_mask,compute_constants_mask;
    D3D12_GPU_DESCRIPTOR_HANDLE compute_tables[32];
    D3D12_GPU_VIRTUAL_ADDRESS compute_cbv[32],compute_srv[32],compute_uav[32];
    UINT8 compute_constant_count[32];
    UINT compute_constants[32][16]; /* 8 MiB instead of 32 MiB for 4096-list storage. */
    BOOL compute_out_of_range;
    BOOL compute_observed_after_arm;
    ID3D12RootSignature *graphics_rs;
    UINT tables_mask;
    D3D12_GPU_DESCRIPTOR_HANDLE tables[32];
    UINT cbv_mask, srv_mask, uav_mask, constants_mask;
    D3D12_GPU_VIRTUAL_ADDRESS cbv[32], srv[32], uav[32];
    UINT8 constants_count[32];
    UINT constants[32][MAX_TRACKED_ROOT_CONSTANTS];
    D3D12_PRIMITIVE_TOPOLOGY ia_topology;
    BOOL ia_topology_valid;
    BOOL ia_ib_valid;
    D3D12_INDEX_BUFFER_VIEW ia_ib;
    UINT ia_vb_mask;
    D3D12_VERTEX_BUFFER_VIEW ia_vb[8];
    D3D12_GPU_VIRTUAL_ADDRESS cbv_root37;
    BOOL cbv_root37_valid;
} ListState;

/* ListState is complete here, before the pre-NGX call site. */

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

/* ---------------------------------------------------------------- binding metadata */

static UINT desc_meta_hash(SIZE_T handle) {
    /* Multiplicative hashing takes the highest N bits of the 64-bit product.
       >>48 was correct ONLY for the old 2^16 table; 2^18 requires >>46. */
    return (UINT)(((UINT64)handle * 0x9E3779B97F4A7C15ull) >>
                  (64u - DESC_META_HASH_BITS));
}

static DescMeta *desc_meta_find_nolock(SIZE_T handle) {
    UINT base = desc_meta_hash(handle);
    for (UINT i = 0; i < DESC_META_PROBE; ++i) {
        DescMeta *e = &desc_meta[(base + i) & (MAX_DESC_META - 1)];
        if (e->handle == handle) return e;
        if (!e->handle) return NULL;
    }
    return NULL;
}

static void desc_meta_store(const DescMeta *src) {
    if (!src || !src->handle) return;
    UINT base = desc_meta_hash(src->handle);
    AcquireSRWLockExclusive(&desc_meta_lock);
    if ((LONG)base > desc_stats_bucket_highwater)
        desc_stats_bucket_highwater = (LONG)base;
    DescMeta *slot = NULL;
    UINT probes = 0;
    for (UINT i = 0; i < DESC_META_PROBE; ++i) {
        DescMeta *e = &desc_meta[(base + i) & (MAX_DESC_META - 1)];
        probes = i + 1;
        if (e->handle == src->handle || !e->handle) { slot = e; break; }
    }
    if ((LONG)probes > desc_stats_probe_peak) desc_stats_probe_peak = (LONG)probes;
    if (slot) {
        if (slot->handle) ++desc_stats_updates;
        else ++desc_stats_unique;
        *slot = *src;
    } else {
        /* Never overwrite the base of an occupied probe chain: doing so also
           makes other valid records behind that bucket impossible to find.
           Preserve known bindings and report pressure to the diagnostic log. */
        ++desc_stats_drop_full;
    }
    ReleaseSRWLockExclusive(&desc_meta_lock);
}

static int desc_meta_copy_out(SIZE_T handle, DescMeta *out) {
    int ok = 0;
    AcquireSRWLockShared(&desc_meta_lock);
    DescMeta *e = desc_meta_find_nolock(handle);
    if (e) { *out = *e; ok = 1; }
    ReleaseSRWLockShared(&desc_meta_lock);
    return ok;
}

static void desc_meta_copy_handle(SIZE_T dst, SIZE_T src) {
    DescMeta m;
    if (!desc_meta_copy_out(src, &m)) {
        memset(&m, 0, sizeof(m));
        m.handle = dst;
        desc_meta_store(&m);
        return;
    }
    m.handle = dst;
    desc_meta_store(&m);
}

static void buffer_meta_set_mapped(ID3D12Resource *res, void *mapped) {
    LONG count = InterlockedCompareExchange(&buffer_meta_count, 0, 0);
    AcquireSRWLockExclusive(&buffer_meta_lock);
    for (LONG i = count - 1; i >= 0; --i) {
        if (buffer_meta[i].resource == res) {
            buffer_meta[i].mapped = mapped;
            break;
        }
    }
    ReleaseSRWLockExclusive(&buffer_meta_lock);
}

static HRESULT STDMETHODCALLTYPE hook_ResourceMap(ID3D12Resource *res, UINT subresource,
        const D3D12_RANGE *read_range, void **data) {
    if (!fm5_live()) return real_ResourceMap(res, subresource, read_range, data);
    HRESULT hr = real_ResourceMap(res, subresource, read_range, data);
    if (SUCCEEDED(hr) && subresource == 0 && data) buffer_meta_set_mapped(res, *data);
    return hr;
}

static void STDMETHODCALLTYPE hook_ResourceUnmap(ID3D12Resource *res, UINT subresource, const D3D12_RANGE *written) {
    if (!fm5_live()) { real_ResourceUnmap(res, subresource, written); return; }
    if (subresource == 0) buffer_meta_set_mapped(res, NULL);
    real_ResourceUnmap(res, subresource, written);
}

static void buffer_meta_record(ID3D12Resource *res, const D3D12_RESOURCE_DESC *desc, D3D12_HEAP_TYPE heap_type) {
    if (!res || !desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
    patch_slot(VT_SLOT(res, ID3D12ResourceVtbl, Map), (void *)hook_ResourceMap, (void **)&real_ResourceMap);
    patch_slot(VT_SLOT(res, ID3D12ResourceVtbl, Unmap), (void *)hook_ResourceUnmap, (void **)&real_ResourceUnmap);
    D3D12_GPU_VIRTUAL_ADDRESS gpu = res->lpVtbl->GetGPUVirtualAddress(res);
    LONG count = InterlockedCompareExchange(&buffer_meta_count, 0, 0);
    AcquireSRWLockExclusive(&buffer_meta_lock);
    for (LONG i = 0; i < count; ++i) {
        if (buffer_meta[i].resource == res) {
            buffer_meta[i].gpu = gpu;
            buffer_meta[i].size = desc->Width;
            buffer_meta[i].heap_type = heap_type;
            ReleaseSRWLockExclusive(&buffer_meta_lock);
            return;
        }
    }
    LONG idx = InterlockedCompareExchange(&buffer_meta_count, 0, 0);
    if (idx < MAX_BUFFER_META) {
        buffer_meta[idx].resource = res;
        buffer_meta[idx].gpu = gpu;
        buffer_meta[idx].size = desc->Width;
        buffer_meta[idx].heap_type = heap_type;
        InterlockedExchange(&buffer_meta_count, idx + 1);
    }
    ReleaseSRWLockExclusive(&buffer_meta_lock);
}

static int buffer_meta_for_gpu(D3D12_GPU_VIRTUAL_ADDRESS gpu, BufferMeta *out) {
    LONG count = InterlockedCompareExchange(&buffer_meta_count, 0, 0);
    int ok = 0;
    AcquireSRWLockShared(&buffer_meta_lock);
    for (LONG i = count - 1; i >= 0; --i) {
        UINT64 start = buffer_meta[i].gpu;
        UINT64 end = start + buffer_meta[i].size;
        if (start && gpu >= start && gpu < end) {
            *out = buffer_meta[i];
            ok = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&buffer_meta_lock);
    return ok;
}

static void rootsig_record(ID3D12RootSignature *root, const void *blob, SIZE_T size) {
    if (!root || !blob || !size) return;
    BYTE *copy = (BYTE *)HeapAlloc(GetProcessHeap(), 0, size);
    if (!copy) return;
    memcpy(copy, blob, size);
    AcquireSRWLockExclusive(&rootsig_meta_lock);
    LONG count = InterlockedCompareExchange(&rootsig_meta_count, 0, 0);
    if (count < MAX_ROOTSIG_META) {
        rootsig_meta[count].root = root;
        rootsig_meta[count].blob = copy;
        rootsig_meta[count].size = size;
        InterlockedExchange(&rootsig_meta_count, count + 1);
        copy = NULL;
    }
    ReleaseSRWLockExclusive(&rootsig_meta_lock);
    if (copy) HeapFree(GetProcessHeap(), 0, copy);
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
    UINT w = 0, ht = 0, samples = 1;
    DXGI_FORMAT f = view_format, rf = DXGI_FORMAT_UNKNOWN;
    if (res) {
        D3D12_RESOURCE_DESC d;
        res->lpVtbl->GetDesc(res, &d);
        w = (UINT)d.Width;
        ht = d.Height;
        samples = d.SampleDesc.Count;
        rf = d.Format;
        if (f == DXGI_FORMAT_UNKNOWN) {
            f = d.Format;
        }
    }
    e->format = f;
    e->resource_format = rf;
    e->width = w;
    e->height = ht;
    e->sample_count = samples;
    e->clear_seen = FALSE;
    e->last_clear_depth = 1.0f;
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

static ViewEntry *view_find_mut(SIZE_T handle) {
    return (ViewEntry *)view_find(handle);
}

static void update_scene_depth_convention(const ViewEntry *e) {
    if (!e || !e->clear_seen || !e->resource || e->resource != scene_depth) return;
    LONG inverted = e->last_clear_depth < 0.5f ? 1 : 0;
    LONG old_known = InterlockedExchange(&scene_depth_convention_known, 1);
    LONG old_inv = InterlockedExchange(&scene_depth_inverted, inverted);
    if (!old_known || old_inv != inverted) {
        log_msg("FM5 scene depth convention: clear=%.3f -> %s (samples=%u resource_format=%d view_format=%d)",
                e->last_clear_depth, inverted ? "INVERTED" : "normal", e->sample_count,
                (int)e->resource_format, (int)e->format);
    }
}

static HRESULT STDMETHODCALLTYPE hook_CreateCommittedResource(ID3D12Device *dev,
        const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *desc,
        D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE *clear, REFIID riid, void **out) {
    if (!fm5_live()) return real_CreateCommittedResource(dev, hp, flags, desc, initial, clear, riid, out);
    HRESULT hr = real_CreateCommittedResource(dev, hp, flags, desc, initial, clear, riid, out);
    if (SUCCEEDED(hr) && out && *out && desc) {
        ID3D12Resource *res = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12Resource, (void **)&res))) {
            buffer_meta_record(res, desc, hp ? hp->Type : D3D12_HEAP_TYPE_CUSTOM);
            ID3D12Resource_Release(res);
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_CreatePlacedResource(ID3D12Device *dev, ID3D12Heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE *clear,
        REFIID riid, void **out) {
    if (!fm5_live()) return real_CreatePlacedResource(dev, heap, offset, desc, initial, clear, riid, out);
    HRESULT hr = real_CreatePlacedResource(dev, heap, offset, desc, initial, clear, riid, out);
    if (SUCCEEDED(hr) && out && *out && desc) {
        D3D12_HEAP_DESC hd;
        memset(&hd, 0, sizeof(hd));
        if (heap) heap->lpVtbl->GetDesc(heap, &hd);
        ID3D12Resource *res = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12Resource, (void **)&res))) {
            buffer_meta_record(res, desc, hd.Properties.Type);
            ID3D12Resource_Release(res);
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_CreateRootSignature(ID3D12Device *dev, UINT node_mask, const void *blob,
        SIZE_T size, REFIID riid, void **out) {
    if (!fm5_live()) return real_CreateRootSignature(dev, node_mask, blob, size, riid, out);
    HRESULT hr = real_CreateRootSignature(dev, node_mask, blob, size, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12RootSignature *rs = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D12RootSignature, (void **)&rs))) {
            rootsig_record(rs, blob, size);
            ID3D12RootSignature_Release(rs);
        }
    }
    return hr;
}

static void STDMETHODCALLTYPE hook_CreateShaderResourceView(ID3D12Device *dev, ID3D12Resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!fm5_live()) { real_CreateShaderResourceView(dev, res, desc, h); return; }
    real_CreateShaderResourceView(dev, res, desc, h);
    DescMeta m;
    memset(&m, 0, sizeof(m));
    m.handle = h.ptr;
    m.kind = DESC_META_SRV;
    m.resource = res;
    if (res) { res->lpVtbl->GetDesc(res, &m.resource_desc); m.has_resource_desc = TRUE; }
    if (desc) m.srv = *desc;
    desc_meta_store(&m);
}

static void STDMETHODCALLTYPE hook_CreateConstantBufferView(ID3D12Device *dev,
        const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!fm5_live()) { real_CreateConstantBufferView(dev, desc, h); return; }
    real_CreateConstantBufferView(dev, desc, h);
    DescMeta m;
    memset(&m, 0, sizeof(m));
    m.handle = h.ptr;
    m.kind = DESC_META_CBV;
    if (desc) m.cbv = *desc;
    desc_meta_store(&m);
}

static void STDMETHODCALLTYPE hook_CreateUnorderedAccessView(ID3D12Device *dev, ID3D12Resource *res,
        ID3D12Resource *counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!fm5_live()) { real_CreateUnorderedAccessView(dev, res, counter, desc, h); return; }
    real_CreateUnorderedAccessView(dev, res, counter, desc, h);
    DescMeta m;
    memset(&m, 0, sizeof(m));
    m.handle = h.ptr;
    m.kind = DESC_META_UAV;
    m.resource = res;
    if (res) { res->lpVtbl->GetDesc(res, &m.resource_desc); m.has_resource_desc = TRUE; }
    if (desc) m.uav = *desc;
    desc_meta_store(&m);
}

static void STDMETHODCALLTYPE hook_CopyDescriptorsSimple(ID3D12Device *dev, UINT count,
        D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (!fm5_live()) { real_CopyDescriptorsSimple(dev, count, dst, src, type); return; }
    real_CopyDescriptorsSimple(dev, count, dst, src, type);
    UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, type);
    for (UINT i = 0; i < count; ++i) desc_meta_copy_handle(dst.ptr + (SIZE_T)i * inc, src.ptr + (SIZE_T)i * inc);
}

static void STDMETHODCALLTYPE hook_CopyDescriptors(ID3D12Device *dev, UINT num_dst,
        const D3D12_CPU_DESCRIPTOR_HANDLE *dst_starts, const UINT *dst_sizes, UINT num_src,
        const D3D12_CPU_DESCRIPTOR_HANDLE *src_starts, const UINT *src_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (!fm5_live()) { real_CopyDescriptors(dev, num_dst, dst_starts, dst_sizes, num_src, src_starts, src_sizes, type); return; }
    real_CopyDescriptors(dev, num_dst, dst_starts, dst_sizes, num_src, src_starts, src_sizes, type);
    UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, type);
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < num_dst && si < num_src) {
        UINT dn = dst_sizes ? dst_sizes[di] : 1;
        UINT sn = src_sizes ? src_sizes[si] : 1;
        if (doff >= dn) { ++di; doff = 0; continue; }
        if (soff >= sn) { ++si; soff = 0; continue; }
        SIZE_T dh = dst_starts[di].ptr + (SIZE_T)doff * inc;
        SIZE_T sh = src_starts[si].ptr + (SIZE_T)soff * inc;
        desc_meta_copy_handle(dh, sh);
        ++doff;
        ++soff;
    }
}

static void STDMETHODCALLTYPE hook_CreateRenderTargetView(ID3D12Device *dev, ID3D12Resource *res,
                                                          const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                                                          D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!fm5_live()) { real_CreateRenderTargetView(dev, res, desc, h); return; }
    real_CreateRenderTargetView(dev, res, desc, h);
    view_record(h, res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN);
}

static void STDMETHODCALLTYPE hook_CreateDepthStencilView(ID3D12Device *dev, ID3D12Resource *res,
                                                          const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                                                          D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (!fm5_live()) { real_CreateDepthStencilView(dev, res, desc, h); return; }
    real_CreateDepthStencilView(dev, res, desc, h);
    view_record(h, res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN);
}

static void STDMETHODCALLTYPE hook_ClearDepthStencilView(ID3D12GraphicsCommandList *cl,
                                                          D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                                                          D3D12_CLEAR_FLAGS flags, FLOAT depth,
                                                          UINT8 stencil, UINT num_rects,
                                                          const D3D12_RECT *rects) {
    if (!fm5_live()) { real_ClearDepthStencilView(cl, dsv, flags, depth, stencil, num_rects, rects); return; }
    ViewEntry *e = view_find_mut(dsv.ptr);
    if (e && (flags & D3D12_CLEAR_FLAG_DEPTH)) {
        e->clear_seen = TRUE;
        e->last_clear_depth = depth;
        update_scene_depth_convention(e);
    }
    real_ClearDepthStencilView(cl, dsv, flags, depth, stencil, num_rects, rects);
}



/* FM5's EQAA resolve does not have the scene DSV bound. Capture the depth resource
   earlier, while the full-resolution scene colour + depth pair is actively bound. */
static void maybe_capture_scene_depth(ListState *s) {
    if (!s || !s->has_dsv || !s->num_rtv) {
        return;
    }
    const ViewEntry *c = view_find(s->rtv[0].ptr);
    const ViewEntry *d = view_find(s->dsv.ptr);
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    if (!c || !d || !c->resource || !d->resource || sw <= 0 || sh <= 0) {
        return;
    }
    BOOL depth_format = d->format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                        d->format == DXGI_FORMAT_R32G8X24_TYPELESS;
    if (!depth_format || c->format != DXGI_FORMAT_R11G11B10_FLOAT ||
        c->width != (UINT)sw || c->height != (UINT)sh ||
        d->width != (UINT)sw || d->height != (UINT)sh) {
        return;
    }
    /* Refresh this every time the actual full-resolution scene DSV is bound.
       The resource can change across menu/race transitions, and we intentionally keep
       only a borrowed pointer, so never let an old transition depth reach NGX. */
    InterlockedExchange64(&scene_depth_last_present, InterlockedCompareExchange64(&present_count, 0, 0));
    if (scene_render_color != c->resource) {
        scene_render_color = c->resource;
        InterlockedExchange(&scene_render_color_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (scene_depth != d->resource) {
        scene_depth = d->resource;
        InterlockedExchange(&scene_depth_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        InterlockedExchange(&scene_depth_convention_known, 0);
        log_msg("FM5 full-resolution scene depth captured at %ux%u view_format=%d resource_format=%d samples=%u clear=%s%.3f present=%lld",
                d->width, d->height, (int)d->format, (int)d->resource_format, d->sample_count,
                d->clear_seen ? "" : "unknown/", d->last_clear_depth,
                InterlockedCompareExchange64(&present_count, 0, 0));
    }
    update_scene_depth_convention(d);
    dlss_preinit();
}

static BOOL is_scene_render_pair(const ListState *s) {
    if (!s || !s->has_dsv || !s->num_rtv || !scene_depth || !scene_render_color) return FALSE;
    const ViewEntry *d = view_find(s->dsv.ptr);
    const ViewEntry *c = view_find(s->rtv[0].ptr);
    return d && c && d->resource == scene_depth && c->resource == scene_render_color;
}

static BOOL is_scene_render_target(const ListState *s) {
    if (!s || !s->num_rtv || !scene_render_color) return FALSE;
    const ViewEntry *c = view_find(s->rtv[0].ptr);
    return c && c->resource == scene_render_color;
}

/* ---------------------------------------------------------------- list hooks */

static void set_viewport_jitter(ID3D12GraphicsCommandList *cl, ListState *s, BOOL want_jitter) {
    float jx, jy;
    if (want_jitter && s->num_vp && dlss_jitter(&jx, &jy)) {
        D3D12_VIEWPORT vp[4];
        LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
        LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
        memcpy(vp, s->vp, s->num_vp * sizeof(*vp));
        for (UINT i = 0; i < s->num_vp; ++i) {
            float w = vp[i].Width, h = vp[i].Height;
            /* VP_PAD: the tested viewport-only bottom-line fix. Restrict the
               symmetric 1px overscan to full-resolution 3D draws, so native
               3072x1024 T34 geometry, mirrors and post passes keep their paths. */
            BOOL fullres_3d = s->has_dsv && sw >= 640 && sh >= 360 &&
                fabsf(w - (float)sw) < 1.0f && fabsf(h - (float)sh) < 1.0f;
            if (fullres_3d) {
                vp[i].TopLeftX += -0.5f + jx * ((w + 1.0f) / w);
                vp[i].TopLeftY += -0.5f + jy * ((h + 1.0f) / h);
                vp[i].Width = w + 1.0f;
                vp[i].Height = h + 1.0f;
            } else {
                vp[i].TopLeftX += jx;
                vp[i].TopLeftY += jy;
            }
        }
        real_RSSetViewports(cl, s->num_vp, vp);
        s->vp_jittered = TRUE;
    } else {
        if (s->num_vp) {
            real_RSSetViewports(cl, s->num_vp, s->vp);
        }
        s->vp_jittered = FALSE;
    }
}

static void apply_viewports(ID3D12GraphicsCommandList *cl, ListState *s) {
    LONG scope = InterlockedCompareExchange(&jitter_coverage_mode, 0, 0);
    /* Wide-coverage modes decide per draw so fullscreen post passes can be kept
       unjittered in geometry-only mode. At state-bind time keep the raw viewport. */
    set_viewport_jitter(cl, s, scope == 0 && s->dsv_scene);
}

static int housing_is_mirror_draw(const ListState *s);
static volatile LONG64 housing_unjitter_draws;
static BOOL housing_native_unjitter(const ListState *s, BOOL indexed){
    if(!indexed||!dlss_enabled()||
       InterlockedCompareExchange(&world_mode,0,0)!=3||
       (InterlockedCompareExchange(&mirror_aa_mode,0,0)<7 ||
        InterlockedCompareExchange(&mirror_aa_mode,0,0)>8)||
       !housing_is_mirror_draw(s))return FALSE;
    LONG64 n=InterlockedIncrement64(&housing_unjitter_draws);
    if(n<=5||(n%600)==0)
        log_msg("FM5 [housing] native T16/T34 viewport unjittered n=%lld mode=%ld (world jitter unchanged)",
                n,InterlockedCompareExchange(&mirror_aa_mode,0,0));
    return TRUE;
}
static void prepare_draw_viewport(ID3D12GraphicsCommandList *cl, ListState *s, UINT count, BOOL indexed) {
    if (!s || !s->num_vp) return;
    LONG scope = InterlockedCompareExchange(&jitter_coverage_mode, 0, 0);
    if (scope == 0) {
        /* Preserve the original exact color+DSV behavior. */
        BOOL want=s->dsv_scene;
        if (housing_native_unjitter(s,indexed)) want=FALSE;
        set_viewport_jitter(cl, s, want);
        return;
    }

    BOOL scene_target = is_scene_render_target(s);
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    BOOL fullres = sw > 0 && sh > 0 && s->num_vp &&
                   s->vp[0].Width > (float)sw - 1.0f && s->vp[0].Width < (float)sw + 1.0f &&
                   s->vp[0].Height > (float)sh - 1.0f && s->vp[0].Height < (float)sh + 1.0f;
    BOOL want = FALSE;
    if (scope == 2) {
        /* Target-independent 3D coverage. Requiring a DSV and full-size viewport
           avoids UI/fullscreen post passes while also reaching full-res offscreen
           vehicle/G-buffer draws that never bind scene_render_color. */
        want = fullres && s->has_dsv;
    } else {
        BOOL geometry_like = s->has_dsv || indexed || count > 6;
        want = scene_target && geometry_like;
    }
    /* only the traced native T16/T34 geometry. World stays on full
       jitter and scene/MV/NGX settings are never changed. The mirror's depth,
       private mask and raw current-frame colour all see the same viewport. */
    if (housing_native_unjitter(s,indexed)) want=FALSE;
    set_viewport_jitter(cl, s, want);
    if ((scope == 2 && fullres && s->has_dsv) || scene_target) {
        if (want && s->vp_jittered) InterlockedIncrement64(&jitter_coverage_jittered_draws);
        else InterlockedIncrement64(&jitter_coverage_raw_scene_draws);
    }
}

static HRESULT STDMETHODCALLTYPE hook_Reset(ID3D12GraphicsCommandList *cl, ID3D12CommandAllocator *a,
                                            ID3D12PipelineState *pso) {
    if (!fm5_live()) return real_Reset(cl, a, pso);
    ListState *s = state_for(cl);
    if (s) {
        memset((char *)s + sizeof(s->list), 0, sizeof(*s) - sizeof(s->list));
        s->pso = pso;
    }
    return real_Reset(cl, a, pso);
}

static void STDMETHODCALLTYPE hook_SetPipelineState(ID3D12GraphicsCommandList *cl, ID3D12PipelineState *pso) {
    if (!fm5_live()) { real_SetPipelineState(cl, pso); return; }
    ListState *s = state_for(cl);
    if (s) {
        s->pso = pso;
    }
    real_SetPipelineState(cl, pso);
}

static void STDMETHODCALLTYPE hook_OMSetRenderTargets(ID3D12GraphicsCommandList *cl, UINT n,
                                                      const D3D12_CPU_DESCRIPTOR_HANDLE *rt, BOOL single,
                                                      const D3D12_CPU_DESCRIPTOR_HANDLE *ds) {
    if (!fm5_live()) { real_OMSetRenderTargets(cl, n, rt, single, ds); return; }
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
        maybe_capture_scene_depth(s);
        BOOL scene = is_scene_render_pair(s);
        if (scene != s->dsv_scene) {
            s->dsv_scene = scene;
            if (s->num_vp && (scene || s->vp_jittered)) {
                apply_viewports(cl, s);
            }
        }
    }
}

static void STDMETHODCALLTYPE hook_OMSetStencilRef(ID3D12GraphicsCommandList *cl, UINT stencil_ref) {
    if (!fm5_live()) { real_OMSetStencilRef(cl, stencil_ref); return; }
    ListState *s = state_for(cl);
    if (s) { s->stencil_ref = stencil_ref; s->stencil_ref_valid = TRUE; }
    real_OMSetStencilRef(cl, stencil_ref);
}

static void STDMETHODCALLTYPE hook_RSSetViewports(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_VIEWPORT *vp) {
    if (!fm5_live()) { real_RSSetViewports(cl, n, vp); return; }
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
        real_RSSetViewports(cl, n, vp);
        s->vp_jittered = FALSE;
    }
}

static void STDMETHODCALLTYPE hook_RSSetScissorRects(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_RECT *r) {
    if (!fm5_live()) { real_RSSetScissorRects(cl, n, r); return; }
    ListState *s = state_for(cl);
    if (s) {
        s->num_sc = n > 4 ? 4 : n;
        memcpy(s->sc, r, s->num_sc * sizeof(*r));
    }
    real_RSSetScissorRects(cl, n, r);
}

static void STDMETHODCALLTYPE hook_IASetPrimitiveTopology(ID3D12GraphicsCommandList *cl, D3D12_PRIMITIVE_TOPOLOGY topology) {
    if (!fm5_live()) { real_IASetPrimitiveTopology(cl, topology); return; }
    ListState *s = state_for(cl);
    if (s) {
        s->ia_topology = topology;
        s->ia_topology_valid = TRUE;
    }
    real_IASetPrimitiveTopology(cl, topology);
}

static void STDMETHODCALLTYPE hook_IASetIndexBuffer(ID3D12GraphicsCommandList *cl, const D3D12_INDEX_BUFFER_VIEW *view) {
    if (!fm5_live()) { real_IASetIndexBuffer(cl, view); return; }
    ListState *s = state_for(cl);
    if (s) {
        s->ia_ib_valid = view != NULL;
        if (view) s->ia_ib = *view;
    }
    real_IASetIndexBuffer(cl, view);
}

static void STDMETHODCALLTYPE hook_IASetVertexBuffers(ID3D12GraphicsCommandList *cl, UINT start_slot,
                                                       UINT num_views, const D3D12_VERTEX_BUFFER_VIEW *views) {
    if (!fm5_live()) { real_IASetVertexBuffers(cl, start_slot, num_views, views); return; }
    ListState *s = state_for(cl);
    if (s && start_slot < 8) {
        UINT n = num_views;
        if (n > 8 - start_slot) n = 8 - start_slot;
        if (views) {
            for (UINT i = 0; i < n; ++i) {
                UINT slot = start_slot + i;
                s->ia_vb[slot] = views[i];
                s->ia_vb_mask |= 1u << slot;
            }
        } else {
            /* D3D12 permits a null view pointer to unbind the requested range. */
            for (UINT i = 0; i < n; ++i) s->ia_vb_mask &= ~(1u << (start_slot + i));
        }
    }
    real_IASetVertexBuffers(cl, start_slot, num_views, views);
}

static void STDMETHODCALLTYPE hook_SetDescriptorHeaps(ID3D12GraphicsCommandList *cl, UINT n, ID3D12DescriptorHeap *const *h) {
    if (!fm5_live()) { real_SetDescriptorHeaps(cl, n, h); return; }
    ListState *s = state_for(cl);
    if (s) {
        s->num_heaps = n > 2 ? 2 : n;
        memcpy(s->heaps, h, s->num_heaps * sizeof(*h));
    }
    real_SetDescriptorHeaps(cl, n, h);
}

/* NO additional compute hooks until an explicit in-game test mode.
   rear inline installed them during loading and crashed before first gameplay NGX. */
static volatile LONG compute_hooks_state; /* 0 native startup; -1 installing; 1 live */
static volatile LONG64 compute_hooks_root_events;
static void STDMETHODCALLTYPE hook_SetComputeRootSignature(ID3D12GraphicsCommandList *cl, ID3D12RootSignature *rs) {
    if (!fm5_live()) { real_SetComputeRootSignature(cl, rs); return; }
    ListState *s = state_for(cl);
    if (s) {
        if(s->compute_rs != rs){
            s->compute_table_mask=s->compute_cbv_mask=s->compute_srv_mask=s->compute_uav_mask=s->compute_constants_mask=0;
            memset(s->compute_constant_count,0,sizeof(s->compute_constant_count));
            s->compute_out_of_range=FALSE;
        }
        s->compute_rs = rs;
        if(InterlockedCompareExchange(&compute_hooks_state,0,0)==1){
            s->compute_observed_after_arm=TRUE;
            LONG64 n=InterlockedIncrement64(&compute_hooks_root_events);
            if(n<=8||n%1800==0)log_msg("FM5 [compute hooks] NATIVE COMPUTE ROOT n=%lld cl=%p",n,(void*)cl);
        }
    }
    real_SetComputeRootSignature(cl, rs);
}

static void STDMETHODCALLTYPE hook_SetComputeRootDescriptorTable(ID3D12GraphicsCommandList *cl,UINT idx,D3D12_GPU_DESCRIPTOR_HANDLE v){
    if (!fm5_live()) { real_SetComputeRootDescriptorTable(cl, idx, v); return; }
    ListState *s=state_for(cl);
    if(s){if(idx<32){s->compute_tables[idx]=v;s->compute_table_mask|=1u<<idx;}
          else s->compute_out_of_range=TRUE;}
    real_SetComputeRootDescriptorTable(cl,idx,v);
}
static void STDMETHODCALLTYPE hook_SetComputeRoot32BitConstant(ID3D12GraphicsCommandList *cl,UINT idx,UINT v,UINT off){
    if (!fm5_live()) { real_SetComputeRoot32BitConstant(cl, idx, v, off); return; }
    ListState *s=state_for(cl);
    if(s){if(idx<32&&off<16){
        s->compute_constants[idx][off]=v;
        if(s->compute_constant_count[idx]<off+1)s->compute_constant_count[idx]=(UINT8)(off+1);
        s->compute_constants_mask|=1u<<idx;
    }else s->compute_out_of_range=TRUE;}
    real_SetComputeRoot32BitConstant(cl,idx,v,off);
}
static void STDMETHODCALLTYPE hook_SetComputeRoot32BitConstants(ID3D12GraphicsCommandList *cl,UINT idx,UINT n,const void *v,UINT off){
    if (!fm5_live()) { real_SetComputeRoot32BitConstants(cl, idx, n, v, off); return; }
    ListState *s=state_for(cl);
    if(s&&v){if(idx<32&&off<16&&n<=16-off){
        memcpy(s->compute_constants[idx]+off,v,n*sizeof(UINT));
        if(s->compute_constant_count[idx]<off+n)s->compute_constant_count[idx]=(UINT8)(off+n);
        s->compute_constants_mask|=1u<<idx;
    }else s->compute_out_of_range=TRUE;}
    real_SetComputeRoot32BitConstants(cl,idx,n,v,off);
}
static void STDMETHODCALLTYPE hook_SetComputeRootConstantBufferView(ID3D12GraphicsCommandList *cl,UINT idx,D3D12_GPU_VIRTUAL_ADDRESS v){
    if (!fm5_live()) { real_SetComputeRootConstantBufferView(cl, idx, v); return; }
    ListState *s=state_for(cl);
    if(s){if(idx<32){s->compute_cbv[idx]=v;s->compute_cbv_mask|=1u<<idx;}
          else s->compute_out_of_range=TRUE;}
    real_SetComputeRootConstantBufferView(cl,idx,v);
}
static void STDMETHODCALLTYPE hook_SetComputeRootShaderResourceView(ID3D12GraphicsCommandList *cl,UINT idx,D3D12_GPU_VIRTUAL_ADDRESS v){
    if (!fm5_live()) { real_SetComputeRootShaderResourceView(cl, idx, v); return; }
    ListState *s=state_for(cl);
    if(s){if(idx<32){s->compute_srv[idx]=v;s->compute_srv_mask|=1u<<idx;}
          else s->compute_out_of_range=TRUE;}
    real_SetComputeRootShaderResourceView(cl,idx,v);
}
static void STDMETHODCALLTYPE hook_SetComputeRootUnorderedAccessView(ID3D12GraphicsCommandList *cl,UINT idx,D3D12_GPU_VIRTUAL_ADDRESS v){
    if (!fm5_live()) { real_SetComputeRootUnorderedAccessView(cl, idx, v); return; }
    ListState *s=state_for(cl);
    if(s){if(idx<32){s->compute_uav[idx]=v;s->compute_uav_mask|=1u<<idx;}
          else s->compute_out_of_range=TRUE;}
    real_SetComputeRootUnorderedAccessView(cl,idx,v);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootSignature(ID3D12GraphicsCommandList *cl, ID3D12RootSignature *rs) {
    if (!fm5_live()) { real_SetGraphicsRootSignature(cl, rs); return; }
    ListState *s = state_for(cl);
    /* D3D12 keeps root arguments when the same root signature is set again; clearing our mirror in that case made
       deferred replays miss bindings the game relied on . */
    if (s && s->graphics_rs == rs && rs) {
        real_SetGraphicsRootSignature(cl, rs);
        return;
    }
    if (s) {
        s->graphics_rs = rs;
        s->tables_mask = 0;
        s->cbv_mask = s->srv_mask = s->uav_mask = s->constants_mask = 0;
        memset(s->constants_count, 0, sizeof(s->constants_count));
        s->cbv_root37 = 0;
        s->cbv_root37_valid = FALSE;
    }
    real_SetGraphicsRootSignature(cl, rs);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList *cl, UINT index,
                                                                  D3D12_GPU_DESCRIPTOR_HANDLE base) {
    if (!fm5_live()) { real_SetGraphicsRootDescriptorTable(cl, index, base); return; }
    ListState *s = state_for(cl);
    if (s && index < 32) {
        s->tables[index] = base;
        s->tables_mask |= 1u << index;
    }
    real_SetGraphicsRootDescriptorTable(cl, index, base);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRoot32BitConstant(ID3D12GraphicsCommandList *cl, UINT index,
                                                                 UINT value, UINT offset) {
    if (!fm5_live()) { real_SetGraphicsRoot32BitConstant(cl, index, value, offset); return; }
    ListState *s = state_for(cl);
    if (s && index < 32 && offset < MAX_TRACKED_ROOT_CONSTANTS) {
        s->constants[index][offset] = value;
        if (s->constants_count[index] <= offset) s->constants_count[index] = (UINT8)(offset + 1);
        s->constants_mask |= 1u << index;
    }
    real_SetGraphicsRoot32BitConstant(cl, index, value, offset);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRoot32BitConstants(ID3D12GraphicsCommandList *cl, UINT index,
        UINT count, const void *data, UINT offset) {
    if (!fm5_live()) { real_SetGraphicsRoot32BitConstants(cl, index, count, data, offset); return; }
    ListState *s = state_for(cl);
    if (s && index < 32 && data && offset < MAX_TRACKED_ROOT_CONSTANTS) {
        UINT n = count;
        if (n > MAX_TRACKED_ROOT_CONSTANTS - offset) n = MAX_TRACKED_ROOT_CONSTANTS - offset;
        memcpy(&s->constants[index][offset], data, n * sizeof(UINT));
        if (s->constants_count[index] < offset + n) s->constants_count[index] = (UINT8)(offset + n);
        s->constants_mask |= 1u << index;
    }
    real_SetGraphicsRoot32BitConstants(cl, index, count, data, offset);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList *cl, UINT index,
                                                                      D3D12_GPU_VIRTUAL_ADDRESS gpu) {
    if (!fm5_live()) { real_SetGraphicsRootConstantBufferView(cl, index, gpu); return; }
    ListState *s = state_for(cl);
    if (s && index < 32) { s->cbv[index] = gpu; s->cbv_mask |= 1u << index; }
    if (s && index == 37) { s->cbv_root37 = gpu; s->cbv_root37_valid = TRUE; }
    real_SetGraphicsRootConstantBufferView(cl, index, gpu);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootShaderResourceView(ID3D12GraphicsCommandList *cl, UINT index,
                                                                      D3D12_GPU_VIRTUAL_ADDRESS gpu) {
    if (!fm5_live()) { real_SetGraphicsRootShaderResourceView(cl, index, gpu); return; }
    ListState *s = state_for(cl);
    if (s && index < 32) { s->srv[index] = gpu; s->srv_mask |= 1u << index; }
    real_SetGraphicsRootShaderResourceView(cl, index, gpu);
}

static void STDMETHODCALLTYPE hook_SetGraphicsRootUnorderedAccessView(ID3D12GraphicsCommandList *cl, UINT index,
                                                                       D3D12_GPU_VIRTUAL_ADDRESS gpu) {
    if (!fm5_live()) { real_SetGraphicsRootUnorderedAccessView(cl, index, gpu); return; }
    ListState *s = state_for(cl);
    if (s && index < 32) { s->uav[index] = gpu; s->uav_mask |= 1u << index; }
    real_SetGraphicsRootUnorderedAccessView(cl, index, gpu);
}

static void STDMETHODCALLTYPE hook_ResourceBarrier(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_RESOURCE_BARRIER *b) {
    if (!fm5_live()) { real_ResourceBarrier(cl, n, b); return; }
    if(rear_active())rear_fm5_on_barrier(cl,b,n);
    if(rear_active())rear_scene_barrier_observe(b,n);
    ID3D12Resource *color = scene_color, *render_color = scene_render_color, *depth = scene_depth, *native_mv = native_mv_tex, *mv_depth = mv_depth_tex, *final_mv = final_velocity_tex;
    if (color || render_color || depth || native_mv || mv_depth || final_mv) {
        for (UINT i = 0; i < n; ++i) {
            if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                continue;
            }
            if (b[i].Transition.pResource == color) {
                InterlockedExchange(&scene_color_state, (LONG)b[i].Transition.StateAfter);
            } else if (b[i].Transition.pResource == render_color) {
                InterlockedExchange(&scene_render_color_state, (LONG)b[i].Transition.StateAfter);
            } else if (b[i].Transition.pResource == depth) {
                InterlockedExchange(&scene_depth_state, (LONG)b[i].Transition.StateAfter);
            } else if (b[i].Transition.pResource == native_mv) {
                InterlockedExchange(&native_mv_state, (LONG)b[i].Transition.StateAfter);
            } else if (b[i].Transition.pResource == mv_depth) {
                InterlockedExchange(&mv_depth_state, (LONG)b[i].Transition.StateAfter);
            } else if (b[i].Transition.pResource == final_mv) {
                InterlockedExchange(&final_velocity_state, (LONG)b[i].Transition.StateAfter);
                InterlockedExchange(&final_velocity_state_valid, 1);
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

static void restore_game_ia_state(ID3D12GraphicsCommandList *cl, const ListState *s) {
    if (!cl || !s) return;
    if (s->ia_topology_valid) real_IASetPrimitiveTopology(cl, s->ia_topology);
    if (s->ia_ib_valid) real_IASetIndexBuffer(cl, &s->ia_ib);
    else real_IASetIndexBuffer(cl, NULL);
    for (UINT slot = 0; slot < 8; ++slot) {
        if (s->ia_vb_mask & (1u << slot))
            real_IASetVertexBuffers(cl, slot, 1, &s->ia_vb[slot]);
    }
}

/* NGX records compute state into the game's command list. Restore the state our
   hook tracks so later game draws see the same bindings they had before DLAA. */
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

/* A custom graphics pass must restore more than NGX's compute state. In
   particular FinalCombine expects its graphics root signature, root bindings,
   RTV/DSV, and viewport/scissor to be exactly as the game set them. */
static void restore_game_graphics_bindings_only(ID3D12GraphicsCommandList *cl, const ListState *s) {
    if (!cl || !s) return;
    if (s->num_heaps) real_SetDescriptorHeaps(cl, s->num_heaps, (ID3D12DescriptorHeap *const *)s->heaps);
    if (s->graphics_rs) real_SetGraphicsRootSignature(cl, s->graphics_rs);
    for (UINT i = 0; i < 32; ++i) {
        UINT bit = 1u << i;
        if (s->tables_mask & bit) real_SetGraphicsRootDescriptorTable(cl, i, s->tables[i]);
        if (s->cbv_mask & bit) real_SetGraphicsRootConstantBufferView(cl, i, s->cbv[i]);
        if (s->srv_mask & bit) real_SetGraphicsRootShaderResourceView(cl, i, s->srv[i]);
        if (s->uav_mask & bit) real_SetGraphicsRootUnorderedAccessView(cl, i, s->uav[i]);
        if ((s->constants_mask & bit) && s->constants_count[i])
            real_SetGraphicsRoot32BitConstants(cl, i, s->constants_count[i], s->constants[i], 0);
    }
    if (s->cbv_root37_valid) real_SetGraphicsRootConstantBufferView(cl, 37, s->cbv_root37);
    real_SetPipelineState(cl, s->pso);
    restore_game_ia_state(cl, s);
}

static void restore_game_graphics_state(ID3D12GraphicsCommandList *cl, const ListState *s) {
    if (!cl || !s) return;
    if (s->num_heaps) real_SetDescriptorHeaps(cl, s->num_heaps, (ID3D12DescriptorHeap *const *)s->heaps);
    if (s->graphics_rs) real_SetGraphicsRootSignature(cl, s->graphics_rs);
    for (UINT i = 0; i < 32; ++i) {
        UINT bit = 1u << i;
        if (s->tables_mask & bit) real_SetGraphicsRootDescriptorTable(cl, i, s->tables[i]);
        if (s->cbv_mask & bit) real_SetGraphicsRootConstantBufferView(cl, i, s->cbv[i]);
        if (s->srv_mask & bit) real_SetGraphicsRootShaderResourceView(cl, i, s->srv[i]);
        if (s->uav_mask & bit) real_SetGraphicsRootUnorderedAccessView(cl, i, s->uav[i]);
        if ((s->constants_mask & bit) && s->constants_count[i]) {
            real_SetGraphicsRoot32BitConstants(cl, i, s->constants_count[i], s->constants[i], 0);
        }
    }
    if (s->cbv_root37_valid) real_SetGraphicsRootConstantBufferView(cl, 37, s->cbv_root37);
    real_SetPipelineState(cl, s->pso);
    restore_game_ia_state(cl, s);
    real_OMSetRenderTargets(cl, s->num_rtv, s->num_rtv ? s->rtv : NULL, s->rtv_single,
                            s->has_dsv ? &s->dsv : NULL);
    apply_viewports(cl, (ListState *)s);
    if (s->num_sc) real_RSSetScissorRects(cl, s->num_sc, s->sc);
}

/* rebind BOTH graphics and native compute roots. NGX can replace
 * graphics heaps and compute tables through COM even on a graphics-only
 * render pass. The snapshot is taken immediately before NGX Evaluate. */
static void rear_inline_restore_state(ID3D12GraphicsCommandList *cl, ListState *live,const ListState *saved){
    if(!cl||!live||!saved)return;
    restore_game_graphics_state(cl,saved);
    if(saved->compute_rs){
        real_SetComputeRootSignature(cl,saved->compute_rs);
        for(UINT i=0;i<32;++i){
            UINT bit=1u<<i;
            if(saved->compute_table_mask&bit)real_SetComputeRootDescriptorTable(cl,i,saved->compute_tables[i]);
            if(saved->compute_cbv_mask&bit)real_SetComputeRootConstantBufferView(cl,i,saved->compute_cbv[i]);
            if(saved->compute_srv_mask&bit)real_SetComputeRootShaderResourceView(cl,i,saved->compute_srv[i]);
            if(saved->compute_uav_mask&bit)real_SetComputeRootUnorderedAccessView(cl,i,saved->compute_uav[i]);
            if((saved->compute_constants_mask&bit)&&saved->compute_constant_count[i])
                real_SetComputeRoot32BitConstants(cl,i,saved->compute_constant_count[i],saved->compute_constants[i],0);
        }
    }
    /* The real_ calls above do not update our hook's cached ListState. */
    memcpy(live,saved,sizeof(*live));
}


static BOOL read_cb_range_bytes(D3D12_GPU_VIRTUAL_ADDRESS gpu, UINT64 range_offset, void *dst, UINT64 size) {
    BufferMeta b;
    if (!buffer_meta_for_gpu(gpu, &b)) return FALSE;
    UINT64 base_off = gpu - b.gpu;
    UINT64 avail = b.size > base_off ? b.size - base_off : 0;
    if (range_offset > avail || size > avail - range_offset) return FALSE;
    if ((b.heap_type != D3D12_HEAP_TYPE_UPLOAD && b.heap_type != D3D12_HEAP_TYPE_READBACK) || !b.mapped) return FALSE;
    memcpy(dst, (const BYTE *)b.mapped + base_off + range_offset, (SIZE_T)size);
    return TRUE;
}

typedef HRESULT (WINAPI *PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER_LOCAL)(
    LPCVOID, SIZE_T, REFIID, void **);

  

static int descriptor_cpu_from_gpu(const ListState *s, D3D12_GPU_DESCRIPTOR_HANDLE gpu,
        D3D12_CPU_DESCRIPTOR_HANDLE *cpu, D3D12_DESCRIPTOR_HEAP_TYPE *type, UINT *index, UINT *inc_out) {
    if (!s || !gpu.ptr) return 0;
    for (UINT i = 0; i < s->num_heaps; ++i) {
        ID3D12DescriptorHeap *heap = s->heaps[i];
        if (!heap) continue;
        D3D12_DESCRIPTOR_HEAP_DESC hd;
        memset(&hd, 0, sizeof(hd));
        heap->lpVtbl->GetDesc(heap, &hd);
        UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_device, hd.Type);
        D3D12_GPU_DESCRIPTOR_HANDLE gs;
        D3D12_CPU_DESCRIPTOR_HANDLE cs;
        heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(heap, &gs);
        heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &cs);
        UINT64 span = (UINT64)hd.NumDescriptors * inc;
        if (gpu.ptr >= gs.ptr && gpu.ptr < gs.ptr + span && ((gpu.ptr - gs.ptr) % inc) == 0) {
            UINT idx = (UINT)((gpu.ptr - gs.ptr) / inc);
            cpu->ptr = cs.ptr + (SIZE_T)idx * inc;
            *type = hd.Type;
            *index = idx;
            *inc_out = inc;
            return 1;
        }
    }
    return 0;
}

static int table_srv_meta(const ListState *s, UINT root_index, UINT slot, DescMeta *out) {
    if (!s || !out || root_index >= 32 || !(s->tables_mask & (1u << root_index))) return 0;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    UINT index = 0, inc = 0;
    if (!descriptor_cpu_from_gpu(s, s->tables[root_index], &cpu, &type, &index, &inc) ||
        type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return 0;
    DescMeta m;
    if (!desc_meta_copy_out(cpu.ptr + (SIZE_T)slot * inc, &m) || m.kind != DESC_META_SRV || !m.resource) return 0;
    *out = m;
    return 1;
}

/* after each F11 edge, log only the actual FinalCombine and known Azimuth
   presentation PSO for a few frames. This is intentionally one-hop and low-volume:
   enough to prove whether a problematic replay camera reaches the same displayed
   chain as gameplay without a recursive tracer. */

  
static void capture_mv_depth_source(const ListState *s) {
    /* The FM5 GenerateVelocity PS binds txWorldDepth at pixel t0. In this generic
       root signature that is descriptor-table root 17, slot 0. Capture the exact
       R32_FLOAT texture the game uses for reprojection instead of assuming the DSV
       resource we observed earlier is byte-for-byte identical at DLAA time. */
    DescMeta m;
    if (!table_srv_meta(s, 17, 0, &m) || !m.has_resource_desc) return;
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    if (sw <= 0 || sh <= 0 || m.resource_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        m.resource_desc.Width != (UINT64)sw || m.resource_desc.Height != (UINT)sh ||
        m.srv.Format != DXGI_FORMAT_R32_FLOAT) return;
    if (mv_depth_tex != m.resource) {
        mv_depth_tex = m.resource;
        InterlockedExchange(&mv_depth_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        log_msg("FM5 exact MV depth captured from GenerateVelocity t0: %ux%u resource_fmt=%d view_fmt=%d resource=%p",
                (UINT)m.resource_desc.Width, m.resource_desc.Height, (int)m.resource_desc.Format,
                (int)m.srv.Format, (void *)m.resource);
    } else {
        /* It is actively sampled by the native pixel shader at this draw. */
        InterlockedExchange(&mv_depth_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
}


static void refresh_finalcombine_class_texture(const ListState *s) {
    DescMeta m;
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    if (!s || sw <= 0 || sh <= 0 || !table_srv_meta(s, 17, 5, &m) ||
        !m.resource || !m.has_resource_desc ||
        m.resource_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        m.resource_desc.Width != (UINT64)sw || m.resource_desc.Height != (UINT)sh) return;
    forensic_stencil_tex = m.resource;
}

static ID3D12Resource *find_finalcombine_color(const ListState *s, UINT *candidate_count) {
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    ID3D12Resource *unique[8] = {0};
    UINT count = 0;
    if (candidate_count) *candidate_count = 0;
    if (!s || sw <= 0 || sh <= 0) return NULL;

    /* The common FM5 image-processor root signature places pixel SRVs at root 17.
       Prefer slot 0 when it is the expected full-resolution world-render format. */
    DescMeta preferred;
    if (table_srv_meta(s, 17, 0, &preferred) && preferred.has_resource_desc &&
        preferred.resource_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        preferred.resource_desc.Width == (UINT64)sw && preferred.resource_desc.Height == (UINT)sh &&
        preferred.resource_desc.SampleDesc.Count == 1 && preferred.srv.Format == DXGI_FORMAT_R11G11B10_FLOAT) {
        if (candidate_count) *candidate_count = 1;
        return preferred.resource;
    }

    /* Fallback: scan the tracked descriptor tables and accept a resource only when
       there is a single distinct 4K R11G11B10 SRV bound at FinalCombine. */
    for (UINT root = 0; root < 32; ++root) {
        if (!(s->tables_mask & (1u << root))) continue;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_DESCRIPTOR_HEAP_TYPE type;
        UINT base_index = 0, inc = 0;
        if (!descriptor_cpu_from_gpu(s, s->tables[root], &cpu, &type, &base_index, &inc) ||
            type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
        for (UINT slot = 0; slot < 64; ++slot) {
            DescMeta m;
            if (!desc_meta_copy_out(cpu.ptr + (SIZE_T)slot * inc, &m) || m.kind != DESC_META_SRV ||
                !m.resource || !m.has_resource_desc) continue;
            if (m.resource_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                m.resource_desc.Width != (UINT64)sw || m.resource_desc.Height != (UINT)sh ||
                m.resource_desc.SampleDesc.Count != 1 || m.srv.Format != DXGI_FORMAT_R11G11B10_FLOAT) continue;
            int seen = 0;
            for (UINT i = 0; i < count; ++i) if (unique[i] == m.resource) { seen = 1; break; }
            if (!seen && count < 8) unique[count++] = m.resource;
        }
    }
    if (candidate_count) *candidate_count = count;
    if (count == 1) return unique[0];
    if (count > 1 && scene_color) {
        for (UINT i = 0; i < count; ++i) if (unique[i] == scene_color) return scene_color;
    }
    return NULL;
}

/* last no-DSV fullscreen writer for full-resolution R11G11B10 resources.
   Geometry/shadow draws are deliberately excluded so the signature describes the
   producer/compositor that created the color allocation consumed by FinalCombine. */
typedef struct {
    ID3D12Resource *resource;
    DWORD ps[4];
    UINT role;
    LONG64 present;
    LONG64 resolve;
} ColorWriter;
#define COLORWRITER_COLOR_WRITER_SLOTS 64
static ColorWriter colorwriter_color_writers[COLORWRITER_COLOR_WRITER_SLOTS];
static SRWLOCK colorwriter_color_writer_lock = SRWLOCK_INIT;

static ColorWriter *colorwriter_color_writer_slot(ID3D12Resource *r) {
    UINT64 x=(UINT64)(uintptr_t)r >> 4;
    UINT base=(UINT)((x * 0x9E3779B97F4A7C15ull) >> 58) & (COLORWRITER_COLOR_WRITER_SLOTS-1);
    for (UINT i=0;i<8;i++) {
        ColorWriter *w=&colorwriter_color_writers[(base+i)&(COLORWRITER_COLOR_WRITER_SLOTS-1)];
        if (!w->resource || w->resource==r) return w;
    }
    return &colorwriter_color_writers[base];
}

static int colorwriter_fullres_r11_color(ID3D12Resource *r) {
    if (!r) return 0;
    LONG sw=InterlockedCompareExchange(&scan_swap_w,0,0), sh=InterlockedCompareExchange(&scan_swap_h,0,0);
    if (sw<=0 || sh<=0) return 0;
    D3D12_RESOURCE_DESC d; r->lpVtbl->GetDesc(r,&d);
    return d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
           d.Width==(UINT64)(UINT)sw && d.Height==(UINT)sh && d.SampleDesc.Count==1 &&
           d.Format==DXGI_FORMAT_R11G11B10_FLOAT;
}

static void colorwriter_record_color_writer(const ListState *s, UINT count) {
    if (!s || !s->pso || !s->num_rtv || s->has_dsv || !s->num_vp || count>6) return;
    LONG sw=InterlockedCompareExchange(&scan_swap_w,0,0), sh=InterlockedCompareExchange(&scan_swap_h,0,0);
    if (sw<=0 || sh<=0) return;
    const D3D12_VIEWPORT *vp=&s->vp[0];
    if (vp->TopLeftX!=0.0f || vp->TopLeftY!=0.0f || vp->Width!=(float)sw || vp->Height!=(float)sh) return;
    const ViewEntry *v=view_find(s->rtv[0].ptr);
    if (!v || !colorwriter_fullres_r11_color(v->resource)) return;
    ScanPsoMapEntry *m=scan_find_pso(s->pso);
    if (!m) return;
    ColorWriter nw; memset(&nw,0,sizeof(nw));
    nw.resource=v->resource; memcpy(nw.ps,m->hash,sizeof(nw.ps)); nw.role=(UINT)hash_role(m->hash);
    nw.present=InterlockedCompareExchange64(&present_count,0,0);
    nw.resolve=InterlockedCompareExchange64(&resolve_seq,0,0);
    AcquireSRWLockExclusive(&colorwriter_color_writer_lock);
    *colorwriter_color_writer_slot(nw.resource)=nw;
    ReleaseSRWLockExclusive(&colorwriter_color_writer_lock);
}

static int colorwriter_get_color_writer(ID3D12Resource *r, ColorWriter *out) {
    if (!r || !out) return 0;
    int ok=0;
    AcquireSRWLockShared(&colorwriter_color_writer_lock);
    ColorWriter *w=colorwriter_color_writer_slot(r);
    if (w->resource==r) { *out=*w; ok=1; }
    ReleaseSRWLockShared(&colorwriter_color_writer_lock);
    return ok;
}

static int hash_eq4(const DWORD a[4], const DWORD b[4]) {
    return a[0]==b[0] && a[1]==b[1] && a[2]==b[2] && a[3]==b[3];
}

static int final_route_gameplay_writer_match(const DWORD ps[4]) {
    LONG n = InterlockedCompareExchange(&final_route_gameplay_writer_count, 0, 0);
    if (n < 0) n = 0;
    if (n > FINAL_ROUTE_GAMEPLAY_WRITER_SLOTS) n = FINAL_ROUTE_GAMEPLAY_WRITER_SLOTS;
    for (LONG i = 0; i < n; ++i)
        if (hash_eq4(ps, final_route_gameplay_writer_ps[i])) return 1;
    return 0;
}

static int final_route_cinematic_writer_match(const DWORD ps[4]) {
    LONG n = InterlockedCompareExchange(&final_route_cinematic_writer_count, 0, 0);
    if (n < 0) n = 0;
    if (n > FINAL_ROUTE_CINEMATIC_WRITER_SLOTS) n = FINAL_ROUTE_CINEMATIC_WRITER_SLOTS;
    for (LONG i = 0; i < n; ++i)
        if (hash_eq4(ps, final_route_cinematic_writer_ps[i])) return 1;
    return 0;
}

static void final_route_learn_startup_cinematic_writer(const ColorWriter *w, LONG64 rseq) {
    if (!w || final_route_cinematic_writer_match(w->ps) || final_route_gameplay_writer_match(w->ps)) {
        InterlockedExchange(&final_route_cine_learn_streak, 0);
        InterlockedExchange(&final_route_cine_learn_valid, 0);
        return;
    }
    LONG valid = InterlockedCompareExchange(&final_route_cine_learn_valid, 0, 0);
    LONG streak;
    if (!valid || !hash_eq4(final_route_cine_learn_ps, w->ps)) {
        memcpy(final_route_cine_learn_ps, w->ps, sizeof(final_route_cine_learn_ps));
        InterlockedExchange(&final_route_cine_learn_valid, 1);
        InterlockedExchange(&final_route_cine_learn_streak, 1);
        streak = 1;
    } else {
        streak = InterlockedIncrement(&final_route_cine_learn_streak);
    }
    /* Startup-only learning: after gameplay has been established we never classify a
       new producer as cinematic merely because native MV is absent. */
    if (streak >= 4 && InterlockedCompareExchange(&final_route_gameplay_writer_count, 0, 0) == 0) {
        LONG n = InterlockedCompareExchange(&final_route_cinematic_writer_count, 0, 0);
        if (n < FINAL_ROUTE_CINEMATIC_WRITER_SLOTS) {
            memcpy(final_route_cinematic_writer_ps[n], w->ps, sizeof(final_route_cinematic_writer_ps[n]));
            if (InterlockedCompareExchange(&final_route_cinematic_writer_count, n + 1, n) == n) {
                log_msg("FM5 [final route] learned startup cinematic producer slot=%ld PS=%08lx-%08lx-%08lx-%08lx role=%u resolve=%lld",
                        n, w->ps[0], w->ps[1], w->ps[2], w->ps[3], w->role, rseq);
            }
        }
        InterlockedExchange(&final_route_cine_learn_streak, 0);
        InterlockedExchange(&final_route_cine_learn_valid, 0);
    }
}

static void final_route_learn_gameplay_writer(const ColorWriter *w, LONG64 rseq, UINT sem_mask,
                                       ID3D12Resource *final_color, ID3D12Resource *scene) {
    if (!w || final_route_gameplay_writer_match(w->ps)) {
        InterlockedExchange(&final_route_learn_streak, 0);
        InterlockedExchange(&final_route_learn_valid, 0);
        return;
    }
    LONG valid = InterlockedCompareExchange(&final_route_learn_valid, 0, 0);
    LONG streak;
    if (!valid || !hash_eq4(final_route_learn_ps, w->ps)) {
        memcpy(final_route_learn_ps, w->ps, sizeof(final_route_learn_ps));
        InterlockedExchange(&final_route_learn_valid, 1);
        InterlockedExchange(&final_route_learn_streak, 1);
        streak = 1;
    } else {
        streak = InterlockedIncrement(&final_route_learn_streak);
    }
    /* Four consecutive current-frame writes are enough to survive a cockpit handoff,
       while still rejecting one-off transition/replay bursts. The signature, not MV age,
       remains authoritative after it has been learned. */
    if (streak >= 4) {
        LONG n = InterlockedCompareExchange(&final_route_gameplay_writer_count, 0, 0);
        if (n < FINAL_ROUTE_GAMEPLAY_WRITER_SLOTS) {
            memcpy(final_route_gameplay_writer_ps[n], w->ps, sizeof(final_route_gameplay_writer_ps[n]));
            if (InterlockedCompareExchange(&final_route_gameplay_writer_count, n + 1, n) == n) {
                log_msg("FM5 [final route] learned gameplay color producer slot=%ld PS=%08lx-%08lx-%08lx-%08lx role=%u resolve=%lld sem=0x%08x final=%p scene=%p",
                        n, w->ps[0], w->ps[1], w->ps[2], w->ps[3], w->role, rseq, sem_mask,
                        (void *)final_color, (void *)scene);
            }
        }
        InterlockedExchange(&final_route_learn_streak, 0);
        InterlockedExchange(&final_route_learn_valid, 0);
    }
}

 

/* ---------------------------------------------------------------- MV target */

#define transition hooks_transition

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(ID3D12DescriptorHeap *heap, UINT index, UINT inc) {
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &h);
    h.ptr += (SIZE_T)index * inc;
    return h;
}

static D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(ID3D12DescriptorHeap *heap, UINT index, UINT inc) {
    D3D12_GPU_DESCRIPTOR_HANDLE h;
    heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(heap, &h);
    h.ptr += (UINT64)index * inc;
    return h;
}

typedef HRESULT(WINAPI *PfnD3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                       LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT(WINAPI *PfnD3D12SerializeRootSignature)(const D3D12_ROOT_SIGNATURE_DESC *,
                                                        D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);

/* ---------------------------------------------------------------- self-authored class0 motion vectors */

static void self_mat4_mul(const float a[16], const float b[16], float out[16]) {
    float t[16];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            t[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] +
                           a[r * 4 + 1] * b[1 * 4 + c] +
                           a[r * 4 + 2] * b[2 * 4 + c] +
                           a[r * 4 + 3] * b[3 * 4 + c];
        }
    }
    memcpy(out, t, sizeof(t));
}

static int self_mat4_inverse_double(const float in[16], double out[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) a[r][c] = (double)in[r * 4 + c];
        for (int c = 0; c < 4; ++c) a[r][4 + c] = r == c ? 1.0 : 0.0;
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        double best = a[c][c] < 0.0 ? -a[c][c] : a[c][c];
        for (int r = c + 1; r < 4; ++r) {
            double v = a[r][c] < 0.0 ? -a[r][c] : a[r][c];
            if (v > best) { best = v; pivot = r; }
        }
        if (best < 1.0e-12) return 0;
        if (pivot != c) {
            for (int k = 0; k < 8; ++k) {
                double tmp = a[c][k]; a[c][k] = a[pivot][k]; a[pivot][k] = tmp;
            }
        }
        double invp = 1.0 / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= invp;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            double f = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = a[r][4 + c];
    return 1;
}

static int self_build_clip_reprojection(const float cur_vp[16], const float prev_vp[16], float out[16]) {
    double inv_cur[16];
    if (!self_mat4_inverse_double(cur_vp, inv_cur)) return 0;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double v = (double)prev_vp[r * 4 + 0] * inv_cur[0 * 4 + c] +
                       (double)prev_vp[r * 4 + 1] * inv_cur[1 * 4 + c] +
                       (double)prev_vp[r * 4 + 2] * inv_cur[2 * 4 + c] +
                       (double)prev_vp[r * 4 + 3] * inv_cur[3 * 4 + c];
            out[r * 4 + c] = (float)v;
        }
    }
    return 1;
}

/* Film/replay camera cuts must not send an unrelated prior shot as
   valid world motion. Probe the same current->previous clip transform used by
   the shader, at several representative standard-Z depths. A 35%-of-screen
   displacement on >=12 of 27 probes is a cut, not normal camera movement.
   This intentionally leaves the gameplay guard driving path alone for ordinary motion. */
static int camera_cut_probe(const float reproj[16], float *out_max_uv) {
    static const float p[3] = {-0.60f, 0.00f, 0.60f};
    static const float d[3] = {0.94f, 0.975f, 0.995f};
    int bad = 0;
    float max_uv = 0.0f;
    for (int zi = 0; zi < 3; ++zi) {
        for (int yi = 0; yi < 3; ++yi) {
            for (int xi = 0; xi < 3; ++xi) {
                const float x = p[xi], y = p[yi], z = d[zi];
                const float xp = reproj[0]*x + reproj[1]*y + reproj[2]*z + reproj[3];
                const float yp = reproj[4]*x + reproj[5]*y + reproj[6]*z + reproj[7];
                const float wp = reproj[12]*x + reproj[13]*y + reproj[14]*z + reproj[15];
                if (!(wp > 1.0e-5f || wp < -1.0e-5f)) { ++bad; continue; }
                float dx = (xp/wp - x)*0.5f;
                float dy = (yp/wp - y)*0.5f;
                if (dx < 0.0f) dx = -dx;
                if (dy < 0.0f) dy = -dy;
                if (dx > max_uv) max_uv = dx;
                if (dy > max_uv) max_uv = dy;
                if (dx > 0.35f || dy > 0.35f) ++bad;
            }
        }
    }
    if (out_max_uv) *out_max_uv = max_uv;
    return bad >= 12;
}

static int self_matrix_finite(const float m[16]) {
    if (!m) return 0;
    for (int i = 0; i < 16; ++i) {
        if (m[i] != m[i] || m[i] < -1.0e20f || m[i] > 1.0e20f) return 0;
    }
    return 1;
}

static int self_final_projection(const ListState *s, float proj[16]) {
    if (!s || !s->cbv_root37_valid) return 0;
    if (!read_cb_range_bytes(s->cbv_root37, FM5_POST_PROJ_OFFSET, proj, 64)) return 0;
    return self_matrix_finite(proj);
}

static int self_final_view(const ListState *s, float view[16]) {
    if (!s || !s->cbv_root37_valid) return 0;
    if (!read_cb_range_bytes(s->cbv_root37, FM5_POST_VIEW_OFFSET, view, 64)) return 0;
    return self_matrix_finite(view);
}

static void latch_scene_geometry_camera(const ListState *s) {
    if (!s || !s->dsv_scene || !(s->cbv_mask & (1u << 22)) || !s->cbv[22]) return;
    LONG64 hint = InterlockedCompareExchange64(&resolve_seq, 0, 0) + 1;
    if (InterlockedCompareExchange64(&scene_geom_latched_hint, 0, 0) == hint) return;

    float view[16];
    if (!read_cb_range_bytes(s->cbv[22], 0, view, sizeof(view)) || !self_matrix_finite(view)) return;
    /* Root 22 begins with the row-major high-precision View matrix. capture_009 has
       hundreds of root22 records per frame and every matrix in a frame is identical,
       so the first valid scene draw is the exact camera we need. */
    float w = view[15];
    if (w < 0.5f || w > 1.5f) return;

    UINT idx = (UINT)(hint & (SCENE_GEOM_CAMERA_RING - 1));
    AcquireSRWLockExclusive(&scene_geom_camera_lock);
    scene_geom_camera[idx].resolve_hint = hint;
    scene_geom_camera[idx].present = InterlockedCompareExchange64(&present_count, 0, 0);
    scene_geom_camera[idx].cbv_gpu = (UINT64)s->cbv[22];
    memcpy(scene_geom_camera[idx].view, view, sizeof(view));
    scene_geom_camera[idx].valid = TRUE;
    ReleaseSRWLockExclusive(&scene_geom_camera_lock);
    InterlockedExchange64(&scene_geom_latched_hint, hint);
}

static int scene_geometry_camera_for_resolve(LONG64 resolve_id, float view[16],
                                              UINT64 *cbv_gpu, LONG64 *present) {
    if (resolve_id <= 0 || !view) return 0;
    UINT idx = (UINT)(resolve_id & (SCENE_GEOM_CAMERA_RING - 1));
    int ok = 0;
    AcquireSRWLockShared(&scene_geom_camera_lock);
    const SceneGeomCamera *c = &scene_geom_camera[idx];
    if (c->valid && c->resolve_hint == resolve_id) {
        memcpy(view, c->view, sizeof(c->view));
        if (cbv_gpu) *cbv_gpu = c->cbv_gpu;
        if (present) *present = c->present;
        ok = 1;
    }
    ReleaseSRWLockShared(&scene_geom_camera_lock);
    return ok;
}

static int cockpit_object_matrix_affine(const float m[16]) {
    if (!self_matrix_finite(m)) return 0;
    if (m[12] < -1.0e-4f || m[12] > 1.0e-4f ||
        m[13] < -1.0e-4f || m[13] > 1.0e-4f ||
        m[14] < -1.0e-4f || m[14] > 1.0e-4f ||
        m[15] < 0.999f || m[15] > 1.001f) return 0;
    return 1;
}

/* exposed a canonical root23 draw for every observed semantic class:
   M3 has zero local translation, while M0 is the full live world transform for
   the entity and is repeated bit-for-bit across many mesh draws in the frame.
   M0/M3 share the same 3x3 orientation. Using M0 instead of only its translation
   preserves the cockpit/car rotation that changes from frame to frame. */
static int cockpit_object_extract_world(const ListState *s, float out_world[16], float out_pivot[3]) {
    if (!s || !(s->cbv_mask & (1u << 23)) || !s->cbv[23] || !out_world) { return 0; }
    float v[64];
    if (!read_cb_range_bytes(s->cbv[23], 0, v, sizeof(v))) { return 0; }
    const float *m0 = v;
    const float *m3 = v + 48;
    if (!cockpit_object_matrix_affine(m0) || !cockpit_object_matrix_affine(m3)) { return 0; }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            float d = m0[r * 4 + c] - m3[r * 4 + c];
            if (d < -2.0e-3f || d > 2.0e-3f) { return 0; }
        }
    }
    /* The canonical entity-basis draws have no local-part offset. gameplay guard had
       12..23 such agreeing records per semantic class/resolve. */
    int loose = 0;
    if (m3[3] < -2.0e-4f || m3[3] > 2.0e-4f ||
        m3[7] < -2.0e-4f || m3[7] > 2.0e-4f ||
        m3[11] < -2.0e-4f || m3[11] > 2.0e-4f) { loose = 1; }
    /* Reject the zero-base records that coexist in root23. */
    if (m0[3] * m0[3] + m0[7] * m0[7] + m0[11] * m0[11] < 1.0e-4f) { return 0; }
    memcpy(out_world, m0, 16 * sizeof(float));
    if (out_pivot) { out_pivot[0] = m3[3]; out_pivot[1] = m3[7]; out_pivot[2] = m3[11]; }
    /* 2 = a rigid mesh-part transform (has a local pivot offset): not the entity basis, but it moves rigidly
       with the car. Used per class only when no entity basis was seen. */
    return loose ? 2 : 1;
}

static int cockpit_object_matrix_agrees(const float a[16], const float b[16]) {
    for (int i = 0; i < 16; ++i) {
        float d = a[i] - b[i];
        if (d < -2.0e-3f || d > 2.0e-3f) return 0;
    }
    return 1;
}

static void latch_cockpit_object_transform(const ListState *s) {
    if (!s || !s->pso || !s->stencil_ref_valid || s->stencil_ref == 0 || s->stencil_ref >= SELF_OBJ_CLASSES) return;
    if (!s->has_dsv || !is_scene_render_target(s)) return;
    ScanPsoMapEntry *m = scan_find_pso(s->pso);
    if (!m || hash_role(m->hash) != ROLE_NONE || !m->depth_enable || !m->stencil_enable ||
        !m->stencil_write_mask || m->front_stencil_pass != D3D12_STENCIL_OP_REPLACE) return;

    LONG64 hint = InterlockedCompareExchange64(&resolve_seq, 0, 0) + 1;
    UINT slot = (UINT)((UINT64)hint & (COCKPIT_OBJ_RING - 1));
    UINT cls = s->stencil_ref;
    UINT bit = 1u << cls;

    /* Once two independent mesh draws have agreed for this class/resolve, the
       entity transform is final for the frame. Avoid root23 reads on all later
       parts, keeping gameplay guard much lighter than the gameplay guard forensic trace. */
    int already_confirmed = 0;
    AcquireSRWLockShared(&cockpit_object_lock);
    const CockpitObjectFrame *cached = &cockpit_object_frame[slot];
    if (cached->resolve_hint == hint && ((cached->confirmed_mask & bit) || cached->lscans[cls] >= 96)) already_confirmed = 1;
    ReleaseSRWLockShared(&cockpit_object_lock);
    if (already_confirmed) return;

    float world[16], pivot[3] = {0, 0, 0};
    int ex = cockpit_object_extract_world(s, world, pivot);
    if (ex == 0) return;

    if (ex == 2) {
        /* Loose part transform: keep in draw order per class, a stable pick across frames. */
        AcquireSRWLockExclusive(&cockpit_object_lock);
        CockpitObjectFrame *f2 = &cockpit_object_frame[slot];
        if (f2->resolve_hint != hint) {
            memset(f2, 0, sizeof(*f2));
            f2->resolve_hint = hint;
        }
        ++f2->lscans[cls];
        UINT k = 0;
        for (; k < f2->ln[cls]; ++k)
            if (cockpit_object_matrix_agrees(world, f2->lw[cls][k])) break;
        if (k < f2->ln[cls]) {
            if (f2->lconf[cls][k] < 0xffffu) ++f2->lconf[cls][k];
        } else if (f2->ln[cls] < 4) {
            memcpy(f2->lw[cls][f2->ln[cls]], world, sizeof(world));
            memcpy(f2->lpiv[cls][f2->ln[cls]], pivot, sizeof(pivot));
            f2->lconf[cls][f2->ln[cls]] = 1;
            ++f2->ln[cls];
        }
        ReleaseSRWLockExclusive(&cockpit_object_lock);
        return;
    }

    AcquireSRWLockExclusive(&cockpit_object_lock);
    CockpitObjectFrame *f = &cockpit_object_frame[slot];
    if (f->resolve_hint != hint) {
        memset(f, 0, sizeof(*f));
        f->resolve_hint = hint;
    }
    if (!(f->candidate_mask & bit)) {
        f->candidate_mask |= bit;
        memcpy(f->world[cls], world, sizeof(world));
        f->confirmations[cls] = 1;
    } else if (cockpit_object_matrix_agrees(world, f->world[cls])) {
        if (f->confirmations[cls] < 0xffffu) ++f->confirmations[cls];
    } else {
        /* A different full transform means this is not the repeated entity-basis
           record for this class. Restart consensus instead of mixing objects. */
        memcpy(f->world[cls], world, sizeof(world));
        f->confirmations[cls] = 1;
        f->confirmed_mask &= ~bit;
    }
    if (f->confirmations[cls] >= 2u) f->confirmed_mask |= bit;
    ReleaseSRWLockExclusive(&cockpit_object_lock);
}

/* class id of the player's car (0 = unknown); opponents can also be class 1 */
static volatile LONG g_player_cls;
static UINT cockpit_object_transforms_for_resolve(LONG64 resolve_id,
                                                   float world[SELF_OBJ_CLASSES][16]) {
    if (resolve_id <= 0) return 0;
    UINT slot = (UINT)((UINT64)resolve_id & (COCKPIT_OBJ_RING - 1));
    UINT mask = 0;
    AcquireSRWLockShared(&cockpit_object_lock);
    const CockpitObjectFrame *f = &cockpit_object_frame[slot];
    if (f->resolve_hint == resolve_id) {
        mask = f->confirmed_mask;
        if (world) memcpy(world, f->world, sizeof(f->world));
        for (UINT c = 1; c < SELF_OBJ_CLASSES; ++c) {
            if (mask & (1u << c)) continue;
            for (UINT k = 0; k < f->ln[c]; ++k) {
                if (f->lconf[c][k] < 2) continue;
                mask |= 1u << c;
                if (world) memcpy(world[c], f->lw[c][k], sizeof(f->lw[c][k]));
                break;
            }
        }
    }
    ReleaseSRWLockShared(&cockpit_object_lock);
    return mask;
}

/* camera classifier: two independent pieces of renderer state must agree
   on the SAME gameplay resolve: root22 View and class1 vehicle-world basis.
   The class1 transform is already reconstructed for world motion vectors.
   No D3D allocations, shader creation, or GPU readback are involved.
   Relative radius is deliberately conservative and logged for calibration.
   0=unknown: preserve last confirmed view instead of inventing a change. */
/* Bonnet/helmet detection: in those views the player's car body is not drawn, so no object transform lies near the
   camera and the pose classifier below can never see the car. Chase and cockpit always find it. When the camera is
   known but no car is near it, return 4 ("car not found"); view_activate_and_route turns a long enough run of these
   during gameplay into BONNET. Without this a race that starts in bonnet/helmet view stayed "chase" (raw mirrors)
   until the camera was cycled through cockpit. */
#define CAMDETECT_NO_CAR 4
static LONG camdetect_detect_camera_view(LONG64 rs){
    if(rs<=0||InterlockedCompareExchange(&active_resolve_role,0,0)!=ROLE_RESOLVE_2F4S)return 0;
    float view[16], car[SELF_OBJ_CLASSES][16];
    UINT cmask;
    if(!scene_geometry_camera_for_resolve(rs,view,NULL,NULL)){
        InterlockedIncrement64(&camdetect_camera_missing);return 0;
    }
    if(!((cmask=cockpit_object_transforms_for_resolve(rs,car))&~1u)){
        InterlockedIncrement64(&camdetect_camera_missing);return CAMDETECT_NO_CAR;
    }
    double inv[16];
    if(!self_mat4_inverse_double(view,inv))return 0;
    /* Stencil classes are per-object ids, not "1 = car": the player's car was class 1 with one car and class 20
       with another. The player's car is the object whose transform lies within a few metres of the camera.
       Keep the previous pick while it stays in range, so a passing opponent cannot steal it. */
    static LONG player_lost;
    int pick=-1;double pick_d=1e30;LONG player_cls=g_player_cls;
    for(UINT c=1;c<SELF_OBJ_CLASSES;++c){
        if(!(cmask&(1u<<c)))continue;
        double ex=inv[3]-(double)car[c][3],ey=inv[7]-(double)car[c][7],ez=inv[11]-(double)car[c][11];
        double d=sqrt(ex*ex+ey*ey+ez*ez);
        if(d<0.01||d>15.0)continue;
        /* Pose filter: an opponent is not "the player's car" just because it is near. Chase cameras sit 1.6-2.5 m
           above the car's origin along the car's own up axis (logs: radius 4-7 m), cockpit cameras inside it
           (radius < 2.6 m). From a bonnet/helmet camera, cars on the grid or alongside are only 0.3-0.9 m below it,
           and they made a bonnet race start with opponents read as chase (raw mirrors). */
        {
            int ui=0;float uy=0;
            for(int a=0;a<3;++a){float yv=car[c][4+a];if(fabsf(yv)>fabsf(uy)){uy=yv;ui=a;}}
            double ux=car[c][ui],uyy=car[c][4+ui],uz=car[c][8+ui],ul=sqrt(ux*ux+uyy*uyy+uz*uz);
            double up=ul>1e-6?(ex*ux+ey*uyy+ez*uz)/ul:ey;
            if(uyy<0)up=-up;
            int inside=d<2.6||(InterlockedCompareExchange(&view_auto,0,0)==2&&d<3.0);
            if(!inside&&!(d<=9.5&&up>=1.2)){
                static LONG64 rejected;LONG64 rn=++rejected;
                if(rn<=8||(rn%600)==0)
                    log_msg("FM5 [camera detect] NOT PLAYER POSE cls=%u d=%.2f up=%.2f (opponent/bonnet view) n=%lld",c,d,up,rn);
                continue;
            }
        }
        if((LONG)c==player_cls){pick=(int)c;pick_d=d;break;}
        if(d<pick_d){pick_d=d;pick=(int)c;}
    }
    if(pick<0){InterlockedIncrement64(&camdetect_camera_missing);return CAMDETECT_NO_CAR;}
    if(player_cls!=0&&pick!=(int)player_cls&&player_lost<90){
        /* The previous pick dropped out for a moment (partly culled, one draw missing): hold it instead of
           switching to whichever opponent is close. Re-pick only after ~1.5 s without it. */
        ++player_lost;return 0;
    }
    player_lost=0;
    if(player_cls!=pick){log_msg("FM5 [camera detect] PLAYER CLASS %ld -> %d d=%.2f",(long)player_cls,pick,pick_d);g_player_cls=pick;}
    const double dx=inv[3]-(double)car[pick][3];
    const double dy=inv[7]-(double)car[pick][7];
    const double dz=inv[11]-(double)car[pick][11];
    const double radius=sqrt(dx*dx+dy*dy+dz*dz);
    if(!(radius>0.01&&radius<10000.0))return 0;
    InterlockedExchange(&camdetect_last_radius_mm,(LONG)(radius*1000.0));
    /* Distances are world units, NOT pixels. Candidate ranges are hypotheses
       until the car-specific radius trace is confirmed in-game. */
    LONG stable=InterlockedCompareExchange(&view_auto,0,0);
    /* Bonnet/helmet are detected by the car NOT being found (CAMDETECT_NO_CAR). The old 2.6-5.2 m "bonnet" band
       caught FM5's near chase camera (5.2-5.7 m), which switched the car pass off there (red CNN ghosting). */
    LONG candidate=radius<2.6?2:1;
    /* Hysteresis keeps road bumps/steering-camera sway from flapping ownership. */
    if(stable==2 && radius<3.0)candidate=2;
    LONG64 n=InterlockedIncrement64(&camdetect_camera_samples);
    static LONG last;
    if(n<=12||(n%240)==0||candidate!=last){
        if(candidate!=last)last=candidate;
        log_msg("FM5 [camera detect] CAMERA POSE n=%lld rs=%lld radius=%.3f car_delta=(%.3f,%.3f,%.3f) candidate=%s stable=%s (not validated for all cars)",
          n,rs,radius,dx,dy,dz,view_name(candidate),view_name(InterlockedCompareExchange(&view_auto,0,0)));
    }
    return candidate;
}

/* Build V13-format per-class current->previous clip transforms from the live full
   world matrices recovered from root23. self_build_clip_reprojection returns the
   column-vector matrix; FM5 GenerateVelocity consumes a row-vector table, so T^T
   is uploaded into the existing objmv() buffer. */
/* Current and previous transforms of the SAME thing per class. The old path took each frame's pick on its own: when
   one frame had the entity basis and the other only a mesh part, or the two frames picked different mesh parts
   (each has its own pivot offset), the object's motion was off by that offset for the frame. That is one source of
   the opponent shake. Pairs are now basis+basis, or parts with the same local pivot. */
static UINT cockpit_object_transform_pairs(LONG64 cur_id, float cw[SELF_OBJ_CLASSES][16], float pw[SELF_OBJ_CLASSES][16]) {
    if (cur_id <= 1) return 0;
    UINT cs = (UINT)((UINT64)cur_id & (COCKPIT_OBJ_RING - 1)), ps = (UINT)((UINT64)(cur_id - 1) & (COCKPIT_OBJ_RING - 1));
    UINT mask = 0;
    AcquireSRWLockShared(&cockpit_object_lock);
    const CockpitObjectFrame *c = &cockpit_object_frame[cs], *p = &cockpit_object_frame[ps];
    if (c->resolve_hint == cur_id && p->resolve_hint == cur_id - 1) {
        for (UINT k = 1; k < SELF_OBJ_CLASSES; ++k) {
            UINT bit = 1u << k;
            if ((c->confirmed_mask & bit) && (p->confirmed_mask & bit)) {
                memcpy(cw[k], c->world[k], sizeof(c->world[k]));
                memcpy(pw[k], p->world[k], sizeof(p->world[k]));
                mask |= bit;
                continue;
            }
            if ((c->confirmed_mask | p->confirmed_mask) & bit) continue; /* basis in one frame only: no safe pair */
            for (UINT i = 0; i < c->ln[k] && !(mask & bit); ++i) {
                if (c->lconf[k][i] < 2) continue;
                for (UINT j = 0; j < p->ln[k]; ++j) {
                    if (p->lconf[k][j] < 2) continue;
                    float dx = c->lpiv[k][i][0] - p->lpiv[k][j][0], dy = c->lpiv[k][i][1] - p->lpiv[k][j][1],
                          dz = c->lpiv[k][i][2] - p->lpiv[k][j][2];
                    if (dx * dx + dy * dy + dz * dz > 1.0e-6f) continue;
                    memcpy(cw[k], c->lw[k][i], sizeof(c->lw[k][i]));
                    memcpy(pw[k], p->lw[k][j], sizeof(p->lw[k][j]));
                    mask |= bit;
                    break;
                }
            }
        }
    }
    ReleaseSRWLockShared(&cockpit_object_lock);
    return mask;
}

static UINT build_cockpit_object_rows(LONG64 color_id,
                                      const float cur_vp[16], const float prev_vp[16],
                                      UINT out_rows[SELF_OBJ_ROWS * 4]) {
    float cw[SELF_OBJ_CLASSES][16], pw[SELF_OBJ_CLASSES][16];
    UINT mask = cockpit_object_transform_pairs(color_id, cw, pw);
    mask &= ~1u; /* class 0 remains the dedicated world reprojection path */
    if (!mask) return 0;
    memset(out_rows, 0, SELF_OBJ_ROWS * 4 * sizeof(UINT));

    UINT valid = 0;
    for (UINT cls = 1; cls < SELF_OBJ_CLASSES; ++cls) {
        UINT bit = 1u << cls;
        if (!(mask & bit)) continue;
        float cobj[16], pobj[16], reproj[16], trans[16];
        self_mat4_mul(cur_vp, cw[cls], cobj);
        self_mat4_mul(prev_vp, pw[cls], pobj);
        if (!self_build_clip_reprojection(cobj, pobj, reproj)) continue;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                trans[r * 4 + c] = reproj[c * 4 + r];
        memcpy(out_rows + cls * 16, trans, 16 * sizeof(float));
        valid |= bit;
    }
    return valid;
}

static int ensure_self_mv_texture(UINT w, UINT h) {
    if (self_mv_tex && self_mv_w == w && self_mv_h == h) return 1;
    if (!g_device) return 0;
    if (self_mv_tex) {
        int parked = 0;
        for (int i = 0; i < 16; ++i) {
            if (!retired[i]) {
                retired[i] = self_mv_tex;
                retired_at[i] = present_count;
                self_mv_tex = NULL;
                parked = 1;
                break;
            }
        }
        if (!parked) return 0;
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
    rd.Format = DXGI_FORMAT_R16G16_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    HRESULT hr = ID3D12Device_CreateCommittedResource(g_device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                                                       &IID_ID3D12Resource, (void **)&self_mv_tex);
    if (FAILED(hr) || !self_mv_tex) {
        log_msg("FM5 self-MV texture %ux%u creation failed 0x%08lx", w, h, hr);
        self_mv_tex = NULL;
        return 0;
    }
    ID3D12Resource_SetName(self_mv_tex, L"AzimuthDLAA FM5 Self MotionVectors");
    D3D12_RESOURCE_DESC aux = rd;
    aux.Format = DXGI_FORMAT_R8_UNORM;
    D3D12_CLEAR_VALUE cv8; memset(&cv8,0,sizeof(cv8)); cv8.Format=DXGI_FORMAT_R8_UNORM;
    if (FAILED(ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&aux,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,&cv8,&IID_ID3D12Resource,(void **)&self_reactive_tex))) return 0;
    D3D12_RESOURCE_DESC depth_copy = rd;
    depth_copy.Format = DXGI_FORMAT_R32_FLOAT;
    D3D12_CLEAR_VALUE cvd; memset(&cvd,0,sizeof(cvd)); cvd.Format=DXGI_FORMAT_R32_FLOAT;
    if (FAILED(ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&depth_copy,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,&cvd,&IID_ID3D12Resource,(void **)&self_depth_copy_tex))) return 0;
    ID3D12Resource_SetName(self_depth_copy_tex, L"AzimuthDLAA FM5 Self Depth Copy");
    for (int i=0;i<2;i++) {
        D3D12_RESOURCE_DESC hc=rd; hc.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        D3D12_CLEAR_VALUE cvc; memset(&cvc,0,sizeof(cvc)); cvc.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        if (FAILED(ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&hc,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,&cvc,&IID_ID3D12Resource,(void **)&self_hist_color[i]))) return 0;
        if (FAILED(ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&aux,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,&cv8,&IID_ID3D12Resource,(void **)&self_hist_class[i]))) return 0;
    }
    self_hist_index=0; self_hist_valid=0; self_hist_jx=self_hist_jy=0.0f;
    self_mv_w = w;
    self_mv_h = h;
    self_mv_history_valid = 0;
    log_msg("FM5 self-MV texture %ux%u R16G16_FLOAT", w, h);
    return 1;
}

/* Keep shader t0..t7, root-table range and shader-visible heap synchronized.
   house mask accidentally advertised only t0..t5 to D3D12, so PSO creation
   failed (E_INVALIDARG) and prevented all DLAA evaluations. */
enum { SELF_MV_SRV_COUNT = 8 };

static int ensure_self_mv_pipeline(void) {
    if (self_mv_pso && self_mv_rs && self_mv_heap && self_mv_rtv_heap) return 1;
    if (self_mv_failed || !g_device) return 0;

    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile p_compile = NULL;
    PfnD3D12SerializeRootSignature p_serialize = NULL;
    if (comp) *(FARPROC *)&p_compile = GetProcAddress(comp, "D3DCompile");
    if (d3d12) *(FARPROC *)&p_serialize = GetProcAddress(d3d12, "D3D12SerializeRootSignature");
    if (!p_compile || !p_serialize) {
        log_msg("FM5 self-MV unavailable: d3dcompiler_47/D3D12SerializeRootSignature missing");
        self_mv_failed = 1;
        return 0;
    }

    static const char vs_src[] =
        "struct O{float4 pos:SV_POSITION;};"
        "O main(uint id:SV_VertexID){float2 p=float2((id<<1)&2,id&2);"
        "O o;o.pos=float4(p*float2(2,-2)+float2(-1,1),0,1);return o;}";
    static const char ps_src[] =
        "Texture2D<float> Depth:register(t0);"
        "Texture2D<uint> ClassTex:register(t1);"
        "StructuredBuffer<float4> ObjRows:register(t2);"
        "Texture2D<float3> CurColor:register(t3);"
        "Texture2D<float3> PrevColor:register(t4);"
        "Texture2D<float> PrevClass:register(t5);Texture2D<float> MirrorImage:register(t6);Texture2D<float> MirrorHouse:register(t7);"
        "cbuffer C:register(b0){float4 rp0;float4 rp1;float4 rp2;float4 rp3;float4 jitter_px;float4 hist;float4 mode;float4 bias_policy;}"
        "struct O{float2 mv:SV_Target0;float reactive:SV_Target1;float3 hc:SV_Target2;float hcls:SV_Target3;float hdepth:SV_Target4;};"
        "float4 xm(float4 a,float4 b,float4 c,float4 d,float4 v){return float4(dot(a,v),dot(b,v),dot(c,v),dot(d,v));}"
        "bool pcar(int2 p,int2 mx){return PrevClass.Load(int3(clamp(p,int2(0,0),mx),0))>.001;}"
        "float2 objmv(uint cls,float2 cur,float d){uint b=(uint)jitter_px.w+cls*4;float4 a=ObjRows[b],c=ObjRows[b+1],z=ObjRows[b+2],e=ObjRows[b+3];"
        "float3 q=cur.x*a.xyw+cur.y*c.xyw+d*z.xyw+e.xyw;if(abs(q.z)<1e-8)return 0;float2 m=q.xy/q.z-cur;m.y=-m.y;if(hist.w>.5)m*=.5;float n=length(m);if(n>0.1)m*=0.1/n;return m;}"
        "float3 prevc(float2 p,uint w,uint h,out bool ok){float2 b=floor(p),f=p-b;int2 i=(int2)b;ok=i.x>=0&&i.y>=0&&i.x+1<(int)w&&i.y+1<(int)h;"
        "i=clamp(i,int2(0,0),int2((int)w-2,(int)h-2));float3 a=PrevColor.Load(int3(i,0)),c=PrevColor.Load(int3(i+int2(1,0),0));"
        "float3 d=PrevColor.Load(int3(i+int2(0,1),0)),e=PrevColor.Load(int3(i+int2(1,1),0));return lerp(lerp(a,c,f.x),lerp(d,e,f.x),f.y);}"
        "O main(float4 pos:SV_POSITION){O o;o.mv=0;o.reactive=0;o.hdepth=0;uint w,h;Depth.GetDimensions(w,h);uint2 id=(uint2)pos.xy;o.hc=CurColor.Load(int3(id,0));"
        "uint cls=ClassTex.Load(int3(id,0));if(cls>=17u)cls=0u;if(id.x>=w||id.y>=h){o.hcls=(float)cls/255.0;return o;}"
        /* R8 previous-class history encodes *exact* T34/T16 coverage in two
           reserved values. This reuses existing t5 + fifth MRT: no new
           descriptor ranges or feature resources can break the DLAA PSO. */
        "bool isT34=MirrorImage.Load(int3(id,0))>.5;bool isT16=MirrorHouse.Load(int3(id,0))>.5;"
        "o.hcls=(float)(isT34?254u:(isT16?253u:cls))/255.0;float rawd=Depth.Load(int3(id,0));if(rawd!=rawd||rawd<0||rawd>1)return o;float d=(mode.x>.5)?(1-rawd):rawd;o.hdepth=d;"
        "float2 uv=(float2(id)+0.5-jitter_px.xy)/float2(w,h);float2 cur2=float2(uv.x*2-1,1-uv.y*2);uint usecls=cls;float used=d;"
        "if(jitter_px.z>0.5&&(isT34||isT16)){usecls=(uint)bias_policy.y;used=d;}"
        "if(usecls==0&&jitter_px.z>0.5&&(bias_policy.w<1.5||(bias_policy.w>2.5&&bias_policy.w<3.5))){float best=d;[unroll]for(int yy=-1;yy<=1;yy++){[unroll]for(int xx=-1;xx<=1;xx++){int2 q=int2(id)+int2(xx,yy);"
        "if(q.x<0||q.y<0||q.x>=(int)w||q.y>=(int)h)continue;uint nc=ClassTex.Load(int3(q,0));if(nc>0&&nc<17){float nr=Depth.Load(int3(q,0));float nd=(mode.x>.5)?(1-nr):nr;if(nd>best+1e-5&&(bias_policy.w<.5||nc!=1)){best=nd;usecls=nc;used=nd;}}}}}"
        "if(usecls!=0){if(mode.y>.5){uint sm=asuint(mode.w);if(mode.z>.5&&jitter_px.z>0.5&&usecls<17&&((sm&(1u<<usecls))!=0))o.mv=objmv(usecls,cur2,used);else if((isT34||isT16)&&used<.895)o.mv=0;else{float4 p=xm(rp0,rp1,rp2,rp3,float4(cur2,used,1));if(abs(p.w)>1e-7){float2 n=p.xy/p.w;float2 puv=float2(n.x*.5+.5,.5-n.y*.5);o.mv=puv-uv;if(any(abs(o.mv)>4))o.mv=0;}}}else if(jitter_px.z>0.5&&usecls<17)o.mv=objmv(usecls,cur2,used);}else{float4 p=xm(rp0,rp1,rp2,rp3,float4(cur2,d,1));if(abs(p.w)>1e-7){"
        "float2 n=p.xy/p.w;float2 puv=float2(n.x*.5+.5,.5-n.y*.5);o.mv=puv-uv;if(any(abs(o.mv)>4))o.mv=0;}}"
        "float mirrorBias=0;"
        "if(hist.z>.5){float2 pp=float2(id)+o.mv*float2(w,h)+(hist.xy-jitter_px.xy);bool ok;float3 pc=prevc(pp,w,h,ok);if(!ok)o.reactive=1;else{"
        "int2 pi=clamp((int2)round(pp),int2(0,0),int2((int)w-1,(int)h-1));"
        "uint packedPrev=(uint)round(PrevClass.Load(int3(pi,0))*255);"
        "bool prevMirror=packedPrev==253u||packedPrev==254u;"
        "uint pcl=prevMirror?1u:packedPrev;"
        /* keep the correct road motion vector. When a pixel's real
           reprojection lands on the previous frame's exact T34 or T16 surface,
           issue a separate NGX current-color bias instead. The selected
           policy controls which previous mirror class is considered.
           This is GPU geometry-based, never a fixed asphalt screen region. */
        "if(bias_policy.w>9.5&&bias_policy.w<12.5&&cls==0&&!isT34&&!isT16&&prevMirror){"
        "if(packedPrev==254u)mirrorBias=(bias_policy.w>11.5)?1.0:0.70;"
        "else if(bias_policy.w>10.5)mirrorBias=(bias_policy.w>11.5)?1.0:0.70;}"
        "float3 a=log2(1+max(o.hc,0)),b=log2(1+max(pc,0)),dd=a-b;float r=max(abs(dd.x),max(abs(dd.y),abs(dd.z)));"
        "float rr=saturate((r-.10)*3.0);float lum=abs((dd.x+dd.y+dd.z)*(1.0/3.0));"
        "float l=(dd.x+dd.y+dd.z)*(1.0/3.0);float chrom=max(abs(dd.x-l),max(abs(dd.y-l),abs(dd.z-l)));"
        "float shadow=(cls==0&&pcl==0&&lum>.05&&chrom<.025)?min(.8,saturate((lum-.05)*8.0)):0;"
        "float disocc=(cls==0&&pcl!=0)?.65:0;"
        /* Mode 3: a class0 road pixel whose REPROJECTED previous-frame position
           was mirror/car class1 is newly uncovered. Such pixels need current
           color; marking only CURRENT mirror geometry (mirror mask) missed them. */
        "if(bias_policy.w>2.5&&bias_policy.w<3.5&&cls==0){"
        "if(pcl==1)disocc=1;"
        "else if(id.y>h/2&&id.y<h*98/100&&id.x>w/5&&id.x<w*4/5){"
        "int2 r0=clamp(pi+int2(-3,0),int2(0,0),int2((int)w-1,(int)h-1));"
        "int2 r1=clamp(pi+int2(3,0),int2(0,0),int2((int)w-1,(int)h-1));"
        "int2 r2=clamp(pi+int2(0,-3),int2(0,0),int2((int)w-1,(int)h-1));"
        "int2 r3=clamp(pi+int2(0,3),int2(0,0),int2((int)w-1,(int)h-1));"
        "float c0=PrevClass.Load(int3(r0,0)),c1=PrevClass.Load(int3(r1,0));"
        "float c2=PrevClass.Load(int3(r2,0)),c3=PrevClass.Load(int3(r3,0));"
        "if(min(min(abs(c0-.00392157),abs(c1-.00392157)),min(abs(c2-.00392157),abs(c3-.00392157)))<.0019)disocc=max(disocc,.9);}}"
        "float objrr=min(rr*.25,.08);float material=0;"
        "if(cls!=0&&pcl==cls&&usecls==cls){int2 ip=(int2)id;int2 lo=max(ip-int2(1,1),int2(0,0)),hi=min(ip+int2(1,1),int2((int)w-1,(int)h-1));"
        "float3 al=log2(1+max(CurColor.Load(int3(int2(lo.x,ip.y),0)),0)),ar=log2(1+max(CurColor.Load(int3(int2(hi.x,ip.y),0)),0));"
        "float3 au=log2(1+max(CurColor.Load(int3(int2(ip.x,lo.y),0)),0)),ad=log2(1+max(CurColor.Load(int3(int2(ip.x,hi.y),0)),0));"
        "float3 gl=abs(a-al),gr=abs(a-ar),gu=abs(a-au),gd=abs(a-ad);"
        "float grad=max(max(max(gl.x,gl.y),gl.z),max(max(max(gr.x,gr.y),gr.z),max(max(max(gu.x,gu.y),gu.z),max(max(gd.x,gd.y),gd.z))));"
        "float mvpx=length(o.mv*float2(w,h));float smooth=1-smoothstep(.003,.020,grad);float stable=1-smoothstep(1.5,4.0,mvpx);"
        /* when cockpit root23 transforms are live but their high-frequency
           details do not precisely match reprojected previous color, selectively
           reject history ONLY on visible class-1 edge pixels. This avoids
           broad material rejection, which was a no-op on fine dash lines. */
        "material=0;"
        "}"
        /* class0 road pixels near car contours may borrow foreground MV
           via one-pixel dilation (usecls>0), but they must NOT also inherit
           the foreground 0.08 history-bias cap. In corrected mode use the
           actual pixel stencil cls; LEGACY mode retains usecls for A/B. */
        "float objbase=objrr;bool object_bias=(bias_policy.x>.5)?(usecls!=0):(cls!=0);"
        "if(object_bias&&jitter_px.z>.5)o.reactive=max(objbase,material);else o.reactive=max(max(rr,shadow),disocc);}}"
        /* The mirror mask must NOT include the older global reactive heuristic:
           feeding that mask into NGX would alter the AA of unrelated asphalt. */
        "if(bias_policy.w>9.5&&bias_policy.w<12.5)o.reactive=mirrorBias;return o;}";

    ID3DBlob *vs = NULL, *ps = NULL, *err = NULL;
    HRESULT hr = p_compile(vs_src, sizeof(vs_src) - 1, "fm5_self_mv_vs", NULL, NULL,
                           "main", "vs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &err);
    if (FAILED(hr) || !vs) {
        const char *msg = err ? (const char *)err->lpVtbl->GetBufferPointer(err) : "no compiler message";
        log_msg("FM5 self-MV VS compile failed 0x%08lx: %.400s", hr, msg ? msg : "unknown");
        if (err) err->lpVtbl->Release(err);
        if (vs) vs->lpVtbl->Release(vs);
        self_mv_failed = 1;
        return 0;
    }
    if (err) err->lpVtbl->Release(err);
    err = NULL;
    hr = p_compile(ps_src, sizeof(ps_src) - 1, "fm5_self_mv_ps", NULL, NULL,
                   "main", "ps_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &err);
    if (FAILED(hr) || !ps) {
        const char *msg = err ? (const char *)err->lpVtbl->GetBufferPointer(err) : "no compiler message";
        log_msg("FM5 self-MV PS compile failed 0x%08lx: %.400s", hr, msg ? msg : "unknown");
        if (err) err->lpVtbl->Release(err);
        if (ps) ps->lpVtbl->Release(ps);
        vs->lpVtbl->Release(vs);
        self_mv_failed = 1;
        return 0;
    }
    if (err) err->lpVtbl->Release(err);

    D3D12_DESCRIPTOR_RANGE range;
    memset(&range, 0, sizeof(range));
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = SELF_MV_SRV_COUNT;
    range.BaseShaderRegister = 0;
    range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER roots[2];
    memset(roots, 0, sizeof(roots));
    roots[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[0].DescriptorTable.NumDescriptorRanges = 1;
    roots[0].DescriptorTable.pDescriptorRanges = &range;
    roots[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[1].Constants.ShaderRegister = 0;
    roots[1].Constants.RegisterSpace = 0;
    roots[1].Constants.Num32BitValues = 32;
    roots[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsd;
    memset(&rsd, 0, sizeof(rsd));
    rsd.NumParameters = 2;
    rsd.pParameters = roots;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob *sig = NULL, *sig_err = NULL;
    hr = p_serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sig_err);
    if (FAILED(hr) || !sig) {
        const char *msg = sig_err ? (const char *)sig_err->lpVtbl->GetBufferPointer(sig_err) : "no serializer message";
        log_msg("FM5 self-MV root signature serialize failed 0x%08lx: %.400s", hr, msg ? msg : "unknown");
        if (sig_err) sig_err->lpVtbl->Release(sig_err);
        if (sig) sig->lpVtbl->Release(sig);
        vs->lpVtbl->Release(vs);
        ps->lpVtbl->Release(ps);
        self_mv_failed = 1;
        return 0;
    }
    if (sig_err) sig_err->lpVtbl->Release(sig_err);
    hr = ID3D12Device_CreateRootSignature(g_device, 0, sig->lpVtbl->GetBufferPointer(sig),
                                         sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature,
                                         (void **)&self_mv_rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr) || !self_mv_rs) {
        log_msg("FM5 self-MV root signature creation failed 0x%08lx", hr);
        vs->lpVtbl->Release(vs);
        ps->lpVtbl->Release(ps);
        self_mv_failed = 1;
        return 0;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof(pd));
    pd.pRootSignature = self_mv_rs;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    pd.BlendState.AlphaToCoverageEnable = FALSE;
    pd.BlendState.IndependentBlendEnable = FALSE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.BlendState.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.BlendState.RenderTarget[3].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.BlendState.RenderTarget[4].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = FALSE;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 5;
    pd.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
    pd.RTVFormats[1] = DXGI_FORMAT_R8_UNORM;
    pd.RTVFormats[2] = DXGI_FORMAT_R11G11B10_FLOAT;
    pd.RTVFormats[3] = DXGI_FORMAT_R8_UNORM;
    pd.RTVFormats[4] = DXGI_FORMAT_R32_FLOAT;
    pd.SampleDesc.Count = 1;
    hr = ID3D12Device_CreateGraphicsPipelineState(g_device, &pd, &IID_ID3D12PipelineState,
                                                  (void **)&self_mv_pso);
    vs->lpVtbl->Release(vs);
    ps->lpVtbl->Release(ps);
    if (FAILED(hr) || !self_mv_pso) {
        log_msg("FM5 self-MV graphics PSO creation failed 0x%08lx", hr);
        self_mv_failed = 1;
        return 0;
    }

    log_msg("FM5 [self MV] SELF-MV PSO READY: SRV table t0..t%u, five MRTs; previous-mirror disocclusion shader valid",
            (unsigned)SELF_MV_SRV_COUNT - 1);

    D3D12_DESCRIPTOR_HEAP_DESC hd;
    memset(&hd, 0, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = SELF_MV_SRV_COUNT;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = ID3D12Device_CreateDescriptorHeap(g_device, &hd, &IID_ID3D12DescriptorHeap,
                                           (void **)&self_mv_heap);
    if (FAILED(hr) || !self_mv_heap) {
        log_msg("FM5 self-MV SRV heap creation failed 0x%08lx", hr);
        self_mv_failed = 1;
        return 0;
    }
    self_mv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_device,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (!self_obj_rows_buf) {
        D3D12_HEAP_PROPERTIES ohp;
        memset(&ohp, 0, sizeof(ohp));
        ohp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC obd;
        memset(&obd, 0, sizeof(obd));
        obd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        obd.Width = (UINT64)(SELF_OBJ_UPLOAD_SLOTS * SELF_OBJ_ROWS * 4 * sizeof(UINT));
        obd.Height = 1;
        obd.DepthOrArraySize = 1;
        obd.MipLevels = 1;
        obd.SampleDesc.Count = 1;
        obd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = ID3D12Device_CreateCommittedResource(g_device, &ohp, D3D12_HEAP_FLAG_NONE, &obd,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                                                   &IID_ID3D12Resource, (void **)&self_obj_rows_buf);
        if (FAILED(hr) || !self_obj_rows_buf) {
            log_msg("FM5 object-MV row buffer creation failed 0x%08lx", hr);
            self_mv_failed = 1;
            return 0;
        }
        D3D12_RANGE no_read = {0, 0};
        if (FAILED(ID3D12Resource_Map(self_obj_rows_buf, 0, &no_read, &self_obj_rows_mapped)) ||
            !self_obj_rows_mapped) {
            log_msg("FM5 object-MV row buffer map failed");
            self_mv_failed = 1;
            return 0;
        }
        memset(self_obj_rows_mapped, 0, (SIZE_T)obd.Width);
        D3D12_SHADER_RESOURCE_VIEW_DESC osrv;
        memset(&osrv, 0, sizeof(osrv));
        osrv.Format = DXGI_FORMAT_UNKNOWN;
        osrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        osrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        osrv.Buffer.FirstElement = 0;
        osrv.Buffer.NumElements = SELF_OBJ_UPLOAD_SLOTS * SELF_OBJ_ROWS;
        osrv.Buffer.StructureByteStride = 16;
        ID3D12Device_CreateShaderResourceView(g_device, self_obj_rows_buf, &osrv,
            cpu_handle(self_mv_heap, 2, self_mv_inc));
    }

    memset(&hd, 0, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    /* V17: five MRTs: MV, bias-current-color mask, raw-color history,
       class history, and an R32_FLOAT copy of the exact sampled depth. */
    hd.NumDescriptors = 5;
    hr = ID3D12Device_CreateDescriptorHeap(g_device, &hd, &IID_ID3D12DescriptorHeap,
                                           (void **)&self_mv_rtv_heap);
    if (FAILED(hr) || !self_mv_rtv_heap) {
        log_msg("FM5 self-MV RTV heap creation failed 0x%08lx", hr);
        self_mv_failed = 1;
        return 0;
    }
    self_mv_rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    log_msg("FM5 [depth guard] ready: [gameplay guard] gameplay fail-safe; retain camera MVs across color route switches; reset on real 2F4S camera cuts");
    return 1;
}

static DXGI_FORMAT self_depth_srv_format(ID3D12Resource *depth) {
    if (!depth) return DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DESC rd;
    depth->lpVtbl->GetDesc(depth, &rd);
    switch (rd.Format) {
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

/* FM5: 1 when ProjMtx maps far to 0 (reverse-Z), 0 when far maps to 1, -1 when it is not a plain perspective matrix.
   Checks both storage orders (w row = p[12..15] or w column = p[3],p[7],p[11],p[15]). */
static volatile LONG fm5_proj_reverse_z;
static LONG fm5_root22_bad_streak;
static int fm5_root22_untrusted;
/* FM5: called at FinalCombine before the camera classifier. When root 22 gave no camera for this resolve (or was
   found not to be a camera), store FinalCombine's ViewMtx in the scene-camera ring so the pose classifier
   (chase/cockpit/bonnet) and the self-MV pass both see a real camera. */
static void fm5_latch_final_view_camera(const ListState *s, LONG64 rs) {
    float v[16];
    if (rs <= 0 || !s) return;
    if (!fm5_root22_untrusted && scene_geometry_camera_for_resolve(rs, v, NULL, NULL)) return;
    if (!self_final_view(s, v)) return;
    float w = v[15];
    if (w < 0.5f || w > 1.5f) return;
    UINT idx = (UINT)(rs & (SCENE_GEOM_CAMERA_RING - 1));
    AcquireSRWLockExclusive(&scene_geom_camera_lock);
    scene_geom_camera[idx].resolve_hint = rs;
    scene_geom_camera[idx].present = InterlockedCompareExchange64(&present_count, 0, 0);
    scene_geom_camera[idx].cbv_gpu = (UINT64)s->cbv_root37;
    memcpy(scene_geom_camera[idx].view, v, sizeof(v));
    scene_geom_camera[idx].valid = TRUE;
    ReleaseSRWLockExclusive(&scene_geom_camera_lock);
    static LONG64 n;
    LONG64 k = ++n;
    if (k <= 3 || (k % 1800) == 0)
        log_msg("FM5 [camera] scene camera for resolve=%lld taken from FinalCombine ViewMtx (root22 %s) n=%lld",
                rs, fm5_root22_untrusted ? "untrusted" : "not latched", k);
}
static int fm5_projection_reverse_z(const float p[16]) {
    float r;
    if (fabsf(p[12]) < 1e-4f && fabsf(p[13]) < 1e-4f && fabsf(p[15]) < 1e-4f && fabsf(fabsf(p[14]) - 1.0f) < 1e-3f)
        r = p[10] / p[14];
    else if (fabsf(p[3]) < 1e-4f && fabsf(p[7]) < 1e-4f && fabsf(p[15]) < 1e-4f && fabsf(fabsf(p[11]) - 1.0f) < 1e-3f)
        r = p[10] / p[11];
    else return -1;
    if (r > -0.25f && r < 0.25f) return 1;
    if (r > 0.75f && r < 1.25f) return 0;
    return -1;
}

static int build_self_mv(ID3D12GraphicsCommandList *cl, const ListState *s, ID3D12Resource *color_input,
                         ID3D12Resource *depth_source, D3D12_RESOURCE_STATES depth_source_state,
                         LONG64 color_id, LONG64 depth_id, int depth_flip, int semantic_stale,
                         ID3D12Resource **out_motion, ID3D12Resource **out_reactive,
                         ID3D12Resource **out_depth_copy) {
    if (out_motion) *out_motion = NULL; if (out_reactive) *out_reactive = NULL; if (out_depth_copy) *out_depth_copy = NULL;
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    if (!cl || !s || !depth_source || sw <= 0 || sh <= 0 ||
        !ensure_self_mv_pipeline() || !ensure_self_mv_texture((UINT)sw, (UINT)sh)) return 0;

    float scene_view[16], proj[16], cur_vp[16], prev_vp[16], reproj[16];
    LONG64 scene_camera_present = -1;
    if (!self_final_projection(s, proj)) {
        static LONG warned_matrix;
        if (!InterlockedExchange(&warned_matrix, 1))
            log_msg("FM5 self-MV: FinalCombine ProjMtx unavailable at root37");
        self_mv_history_valid = 0;
        return 0;
    }
    /* FM5: the projection convention decides whether live scene depth must be flipped to standard Z. */
    {
        int rz = fm5_projection_reverse_z(proj);
        static int logged_rz = -2;
        if (rz != logged_rz) {
            logged_rz = rz;
            log_msg("FM5 [depth] FinalCombine ProjMtx convention: %s (m10=%.5f m11=%.5f m14=%.5f m15=%.5f)",
                    rz == 1 ? "REVERSE-Z (scene depth sent unflipped, NGX told depth is inverted)" :
                    (rz == 0 ? "STANDARD-Z (reverse-Z scene depth flipped, as in FM6)" : "UNKNOWN (FM6 behaviour kept)"),
                    proj[10], proj[11], proj[14], proj[15]);
        }
        InterlockedExchange(&fm5_proj_reverse_z, rz == 1 ? 1 : 0);
        if (rz == 1) depth_flip = 0;
    }
    /* FM5: root 22 is FM6's scene-camera CBV. If FM5 binds something else there, the FinalCombine ViewMtx
       (root 37) is used instead: never a wrong camera, at worst FM6's pre-root22 behaviour. */
    float fm5_final_view[16];
    int fm5_have_final_view = self_final_view(s, fm5_final_view);
    int fm5_have_scene_camera = scene_geometry_camera_for_resolve(color_id, scene_view, NULL, &scene_camera_present);
    if (fm5_have_scene_camera && fm5_have_final_view && !fm5_root22_untrusted) {
        float div = 0.0f;
        for (int i = 0; i < 16; ++i) { float d = fabsf(scene_view[i] - fm5_final_view[i]); if (d > div) div = d; }
        /* A real camera diverges from FinalCombine by < 0.5 even in photo mode; a non-camera matrix by far more. */
        if (div > 1.0f) {
            if (++fm5_root22_bad_streak >= 30) {
                fm5_root22_untrusted = 1;
                log_msg("FM5 [camera] root22 matrix disagrees with FinalCombine ViewMtx for 30 resolves (last div=%.3f): using FinalCombine ViewMtx from now on", div);
            }
        } else fm5_root22_bad_streak = 0;
    }
    if (!fm5_have_scene_camera || fm5_root22_untrusted) {
        if (!fm5_have_final_view) {
            static LONG warned_scene_camera;
            if (!InterlockedExchange(&warned_scene_camera, 1))
                log_msg("FM5 self-MV: no scene camera (root22) and no FinalCombine ViewMtx for resolve=%lld; DLAA skipped", color_id);
            self_mv_history_valid = 0;
            dlss_reset_history();
            return 0;
        }
        memcpy(scene_view, fm5_final_view, sizeof(scene_view));
        static LONG64 fallback_frames;
        LONG64 fb = ++fallback_frames;
        if (fb <= 3 || (fb % 1800) == 0)
            log_msg("FM5 [camera] scene camera from FinalCombine ViewMtx (root22 %s) resolve=%lld n=%lld",
                    fm5_root22_untrusted ? "untrusted" : "not latched", color_id, fb);
    }

    /* Keep an independent scene-geometry VP for testing cockpit class-1.
       It must precede the photo-camera substitution and use the same current
       projection; the previous copy is paired to the previous resolve ID. */
    float class1_current_root22_vp[16];
    self_mat4_mul(proj, scene_view, class1_current_root22_vp);

    /* photo mode is the one observed FM5 path where root22 View and
       FinalCombine View stay materially different for many frames. Gameplay,
       pre-race intros, replay and stable 4F8S front-end scenes are effectively
       identical. In photo mode the mismatch tracks the visible post-move shake.
       Use FinalCombine View only for the sustained moderate-divergence 2F4S case.
       Hysteresis prevents source flapping; extreme transition matrices are rejected. */
    float final_view[16];
    int have_final_view = self_final_view(s, final_view);
    float camera_div = 0.0f;
    if (have_final_view) {
        for (int i = 0; i < 16; ++i) {
            float d = scene_view[i] - final_view[i];
            if (d < 0.0f) d = -d;
            if (d > camera_div) camera_div = d;
        }
    }
    LONG active_family = InterlockedCompareExchange(&active_resolve_role, 0, 0);
    static LONG photo_entry_streak;
    static LONG photo_low_div_streak;
    static LONG photo_extreme_streak;
    static int photo_last_good_valid;
    static float photo_last_good_final[16];
    int want_final_view = self_final_view_camera_active;
    int use_held_final = 0;
    /* the photo camera hypothesis is not valid merely because the scene
       and FinalCombine views diverge during braking. A live, native rear
       panorama plus stable cockpit/bonnet pose is positive GAMEPLAY evidence.
       Force the already-proven scene root22 route only in that circumstance.
       Do NOT change view camera policies for chase, photo/replay/menu, or
       disable world DLAA during a driving event. */
    /* AUTO pose is identified before this dispatch, independent of the
       experimental rear NGX mode. Mode 0/1/2 must not lose cockpit masks. */
    LONG64 rear_compose_age=color_id-InterlockedCompareExchange64(&rear_scene_resolve,0,0);
    int rear_compose_gameplay_camera=InterlockedCompareExchange(&view_gameplay_enabled,0,0) &&
        (view_current()==2 || view_current()==3) &&
        active_family==ROLE_RESOLVE_2F4S;
    if(rear_compose_gameplay_camera) {
        if(want_final_view) {
            static volatile LONG64 recovered;
            LONG64 n=InterlockedIncrement64(&recovered);
            if(n<=6||(n%240)==0)
                log_msg("FM5 [rear compose] CAMERA: suppress false photo state n=%lld seq=%lld rear_age=%lld view=%s",n,color_id,rear_compose_age,view_name(view_current()));
        }
        want_final_view=0;
        InterlockedExchange(&photo_entry_streak,0);
    }
    if (want_final_view && !rear_compose_gameplay_camera) {
        if (InterlockedCompareExchange(&final_route_native_fresh_streak_2f4s, 0, 0) >= 4) {
            /* A real gameplay velocity run has resumed. Restore gameplay guard root22 promptly;
               one-frame/short photo bursts do not satisfy this. */
            want_final_view = 0;
            InterlockedExchange(&photo_low_div_streak, 0);
            InterlockedExchange(&photo_extreme_streak, 0);
        } else if (!have_final_view || active_family != ROLE_RESOLVE_2F4S) {
            LONG n = InterlockedIncrement(&photo_low_div_streak);
            if (n >= 12) want_final_view = 0;
        } else if (camera_div > 2.0f) {
            /* showed isolated huge matrix spikes inside photo mode. Do not
               flap camera source/history for those. Hold the last sane FinalCombine
               view for a few frames; only abandon it if the extreme state persists. */
            InterlockedExchange(&photo_low_div_streak, 0);
            LONG n = InterlockedIncrement(&photo_extreme_streak);
            if (photo_last_good_valid && n < 8) use_held_final = 1;
            else if (n >= 8) want_final_view = 0;
        } else {
            InterlockedExchange(&photo_extreme_streak, 0);
            /* final route reset history repeatedly during photo motion/idle.
               A short or sustained interval where root22 matches FinalCombine
               does not establish that the user left photo mode: both views are
               then equally good. Keep FINAL until positive gameplay resumes
               or a sustained invalid/family transition proves it cannot apply. */
            InterlockedExchange(&photo_low_div_streak, 0);
            if (camera_div >= 0.0020f && camera_div <= 2.0f) {
                memcpy(photo_last_good_final, final_view, sizeof(photo_last_good_final));
                photo_last_good_valid = 1;
            }
        }
    } else if(!rear_compose_gameplay_camera) {
        /* gameplay guard: gameplay guard root22 camera remains authoritative during
           normal fresh-velocity gameplay. Photo mode is entered only after a sustained
           2F4S divergence while native velocity is not currently fresh. This removes
           the one-frame acceleration/braking false-positive that later builds could
           introduce into otherwise-perfect gameplay guard gameplay. */
        int photo_candidate = have_final_view && active_family == ROLE_RESOLVE_2F4S &&
                              !InterlockedCompareExchange(&final_route_native_fresh_2f4s, 0, 0) &&
                              camera_div > 0.0060f && camera_div < 0.50f;
        if (photo_candidate) {
            LONG n = InterlockedIncrement(&photo_entry_streak);
            if (n >= 12) {
                want_final_view = 1;
                InterlockedExchange(&photo_entry_streak, 0);
                InterlockedExchange(&photo_low_div_streak, 0);
                InterlockedExchange(&photo_extreme_streak, 0);
                memcpy(photo_last_good_final, final_view, sizeof(photo_last_good_final));
                photo_last_good_valid = 1;
            }
        } else {
            InterlockedExchange(&photo_entry_streak, 0);
        }
    }
    if (want_final_view != self_final_view_camera_active) {
        self_final_view_camera_active = want_final_view;
        self_mv_history_valid = 0;
        dlss_reset_history();
        if (!want_final_view) photo_last_good_valid = 0;
        log_msg("FM5 [final route] MV camera source -> %s resolve=%lld scene_vs_final=%.8f; temporal history reset",
                want_final_view ? "FINALCOMBINE-VIEW (photo)" : "ROOT22-SCENE",
                color_id, camera_div);
    }
    if (self_final_view_camera_active) {
        if (use_held_final && photo_last_good_valid)
            memcpy(scene_view, photo_last_good_final, sizeof(scene_view));
        else if (have_final_view)
            memcpy(scene_view, final_view, sizeof(scene_view));
    }

    self_mat4_mul(proj, scene_view, cur_vp);
    if (self_mv_history_valid) memcpy(prev_vp, self_mv_prev_vp, sizeof(prev_vp));
    else {
        memcpy(prev_vp, cur_vp, sizeof(prev_vp));
        dlss_reset_history();
    }
    if (!self_build_clip_reprojection(cur_vp, prev_vp, reproj)) {
        static LONG warned_inverse;
        if (!InterlockedExchange(&warned_inverse, 1))
            log_msg("FM5 self-MV: current view-projection matrix is singular");
        self_mv_history_valid = 0;
        return 0;
    }

    /* Capture 033 cuts to a different camera in one frame. The old
       transform produced >4 UV of world motion over 44% of captured samples.
       Invalidate that frame's NGX and material histories, and use zero camera
       displacement only for the cut frame, rather than submitting huge MVs.
       The next resolve uses this shot as its ordinary previous camera. */
    if (self_mv_history_valid && active_family == ROLE_RESOLVE_2F4S &&
        !InterlockedCompareExchange(&depth_guard_no_cut, 0, 0)) {
        float max_cut_uv = 0.0f;
        if (camera_cut_probe(reproj, &max_cut_uv)) {
            self_mv_history_valid = 0;
            self_hist_valid = 0;
            mirror_invalidate(); /* mirror AA coverage must not span camera cuts */
            dlss_reset_history();
            memcpy(prev_vp, cur_vp, sizeof(prev_vp));
            memset(reproj, 0, sizeof(reproj));
            reproj[0] = reproj[5] = reproj[10] = reproj[15] = 1.0f;
            log_msg("FM5 [camera cut] CAMERA-CUT resolve=%lld peak_probe_uv=%.5f; invalidated DLSS/reactive history; zeroed cut-frame camera MV",
                    color_id, max_cut_uv);
        }
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC depth_srv;
    memset(&depth_srv, 0, sizeof(depth_srv));
    depth_srv.Format = self_depth_srv_format(depth_source);
    if (depth_srv.Format == DXGI_FORMAT_UNKNOWN) {
        static LONG warned_depth_format;
        if (!InterlockedExchange(&warned_depth_format, 1)) {
            D3D12_RESOURCE_DESC dr;
            depth_source->lpVtbl->GetDesc(depth_source, &dr);
            log_msg("FM5 self-MV: unsupported depth SRV resource format=%u", (UINT)dr.Format);
        }
        self_mv_history_valid = 0;
        return 0;
    }
    depth_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    depth_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    depth_srv.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView(g_device, depth_source, &depth_srv,
        cpu_handle(self_mv_heap, 0, self_mv_inc));

    D3D12_SHADER_RESOURCE_VIEW_DESC class_srv;
    memset(&class_srv, 0, sizeof(class_srv));
    class_srv.Format = DXGI_FORMAT_R8_UINT;
    class_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    class_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    class_srv.Texture2D.MipLevels = 1;
    ID3D12Resource *class_tex = forensic_stencil_tex;
    /* A null SRV is legal and reads as zero, so startup frames before FinalCombine
       identifies the class texture remain safe and simply use the class-0 path. */
    ID3D12Device_CreateShaderResourceView(g_device, class_tex, &class_srv,
        cpu_handle(self_mv_heap, 1, self_mv_inc));
    D3D12_SHADER_RESOURCE_VIEW_DESC cs; memset(&cs,0,sizeof(cs)); cs.Format=DXGI_FORMAT_R11G11B10_FLOAT;
    cs.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D; cs.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; cs.Texture2D.MipLevels=1;
    ID3D12Device_CreateShaderResourceView(g_device,color_input,&cs,cpu_handle(self_mv_heap,3,self_mv_inc));
    UINT prev_hist=self_hist_index^1u;
    ID3D12Device_CreateShaderResourceView(g_device,self_hist_color[prev_hist],&cs,cpu_handle(self_mv_heap,4,self_mv_inc));
    D3D12_SHADER_RESOURCE_VIEW_DESC hs; memset(&hs,0,sizeof(hs)); hs.Format=DXGI_FORMAT_R8_UNORM; hs.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    hs.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; hs.Texture2D.MipLevels=1;
    ID3D12Device_CreateShaderResourceView(g_device,self_hist_class[prev_hist],&hs,cpu_handle(self_mv_heap,5,self_mv_inc));
    /* exact mirror geometry guides are generated at the native draw sites.
       They are only sampled on the matching resolve; null SRVs read zero. */
    D3D12_SHADER_RESOURCE_VIEW_DESC ms; memset(&ms,0,sizeof(ms));
    ms.Format=DXGI_FORMAT_R8_UNORM; ms.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    ms.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; ms.Texture2D.MipLevels=1;
    ID3D12Device_CreateShaderResourceView(g_device,NULL,&ms,cpu_handle(self_mv_heap,6,self_mv_inc));
    ID3D12Device_CreateShaderResourceView(g_device,NULL,&ms,cpu_handle(self_mv_heap,7,self_mv_inc));

    UINT object_rows_valid = 0;
    UINT object_row_base = 0;
    UINT cockpit_object_mask = 0;
    int cockpit_object_active = 0;
    if (self_obj_rows_mapped && class_tex) {
        UINT slot = (UINT)((UINT64)color_id & (SELF_OBJ_UPLOAD_SLOTS - 1));
        AcquireSRWLockShared(&object_mv_lock);
        const ObjectMvSnapshot *snap = &object_mv_snapshot[slot];
        if (snap->valid && snap->resolve_id == color_id) {
            object_row_base = slot * SELF_OBJ_ROWS;
            memcpy((BYTE *)self_obj_rows_mapped + (SIZE_T)object_row_base * 16u,
                   snap->rows, sizeof(snap->rows));
            object_rows_valid = 1;
        } else if (!semantic_stale) {
            /* Opponent shake fix: when FM5's object table was not captured for this exact resolve (the capture landed
               on a neighbouring resolve id, or the velocity pass skipped a frame), every object pixel got a ZERO motion
               vector for that frame, and DLAA pulled moving opponents back for a frame. Reuse the newest table from
               the last 2 resolves instead: object motion barely changes from one frame to the next. */
            for (LONG64 back = 1; back <= 2 && !object_rows_valid; ++back) {
                UINT ps = (UINT)((UINT64)(color_id - back) & (SELF_OBJ_UPLOAD_SLOTS - 1));
                const ObjectMvSnapshot *pv = &object_mv_snapshot[ps];
                if (pv->valid && pv->resolve_id == color_id - back) {
                    object_row_base = slot * SELF_OBJ_ROWS;
                    memcpy((BYTE *)self_obj_rows_mapped + (SIZE_T)object_row_base * 16u,
                           pv->rows, sizeof(pv->rows));
                    object_rows_valid = 1;
                }
            }
            static LONG64 reused, missing;
            LONG64 n = object_rows_valid ? ++reused : ++missing;
            if (n <= 5 || (n % 300) == 0)
                log_msg("FM5 [object mv] table missing for resolve=%lld: %s (reused=%lld missing=%lld)",
                        color_id, object_rows_valid ? "reused previous table" : "NO TABLE, objects get zero MV",
                        reused, missing);
        }
        ReleaseSRWLockShared(&object_mv_lock);

        /* when GenerateVelocity/FinalCombine's semantic transform table is
           stale, replace it with transforms synthesized from the live stencil-
           writing geometry captured for this resolve. Fresh camera modes keep the
           exact FM5/V13 table untouched. */
        if (semantic_stale) {
            UINT synth_rows[SELF_OBJ_ROWS * 4];
            UINT synth_mask = build_cockpit_object_rows(color_id, cur_vp, prev_vp, synth_rows);
            /* the photo-view heuristic can select FinalCombine View
               during a stale-velocity cockpit interval even while the actual
               class-1 dashboard was drawn using root22. Compare the original
               class-1 reprojection to an isolated root22-camera pair. Only
               class 1 changes, and ONLY in the opt-in mode when two consecutive
               live root23 object matrices are confirmed and the photo view is
               the active camera. No camera choice for class 0 or other objects
               is modified. */
            if (InterlockedCompareExchange(&class1_root22_mode,0,0) &&
                self_final_view_camera_active && (synth_mask & (1u << 1)) &&
                self_mv_history_valid && class1_previous_root22_resolve == color_id - 1) {
                UINT alternative[SELF_OBJ_ROWS * 4];
                UINT alternative_mask = build_cockpit_object_rows(color_id,
                    class1_current_root22_vp, class1_previous_root22_vp, alternative);
                if (alternative_mask & (1u << 1)) {
                    memcpy(synth_rows + 16, alternative + 16, 16 * sizeof(UINT));
                    LONG64 count = InterlockedIncrement64(&class1_replacements);
                    if (count <= 3 || (count % 300) == 0)
                        log_msg("FM5 [class1] CLASS1 ROOT22 PAIR applied=%lld resolve=%lld final_camera=%d native_stale=%d", 
                                count, color_id, self_final_view_camera_active, semantic_stale);
                }
            }
            {
                /* Opponent motion: races run on this synthesized path, and our reconstruction of opponent cars
                   was wrong often enough to make them shake. Opponents take FM5's own per-class table instead
                   (captured from FinalCombine every frame; it is what FM5's own AA uses). The player's car keeps
                   our reconstruction, and in cockpit/bonnet it never takes the native table (unreliable there). */
                static UINT native_rows[SELF_OBJ_ROWS * 4];
                int native_ok = 0;
                AcquireSRWLockShared(&object_mv_lock);
                const ObjectMvSnapshot *ns = &object_mv_snapshot[slot];
                if (ns->valid && ns->resolve_id == color_id) {
                    memcpy(native_rows, ns->rows, sizeof(native_rows));
                    native_ok = 1;
                }
                ReleaseSRWLockShared(&object_mv_lock);
                static LONG64 nat_frames, nat_missing;
                if (native_ok) {
                    /* FM5 cockpit: the game's opponent table is not kept current in this view, so opponents use our own motion. */
                    if (InterlockedCompareExchange(&view_active, 0, 0) == 2) native_ok = 0;
                }
                if (native_ok) {
                    ++nat_frames;
                    LONG pc = g_player_cls;
                    int inside = InterlockedCompareExchange(&view_active, 0, 0) != 1;
                    for (UINT c = 1; c < SELF_OBJ_CLASSES; ++c) {
                        if ((LONG)c == pc && (inside || (synth_mask & (1u << c)))) continue;
                        const float *nr = (const float *)(native_rows + c * 16);
                        int nonzero = 0;
                        for (int i = 0; i < 16; ++i) if (nr[i] != 0.0f) { nonzero = 1; break; }
                        if (!nonzero) { if ((LONG)c != pc) synth_mask &= ~(1u << c); continue; } /* opponents: game table only, never our reconstruction */
                        if (!synth_mask) memset(synth_rows, 0, sizeof(synth_rows));
                        memcpy(synth_rows + c * 16, native_rows + c * 16, 16 * sizeof(UINT));
                        synth_mask |= 1u << c;
                    }
                } else {
                    LONG64 m = ++nat_missing;
                    if (m <= 5 || (m % 600) == 0)
                        log_msg("FM5 [object mv] native table NOT available for resolve=%lld (missing=%lld frames=%lld)", color_id, m, nat_frames);
                }
            }
            {
                /* Opponent shake fix: a class with pixels on screen but no transform pair this frame used to fall
                   back to static-world (camera only) motion, a one-frame jerk for any moving car. That happened
                   often at LOD distance, where cars have few draws. Hold the class's last motion for up to 3 frames. */
                static UINT held_rows[SELF_OBJ_CLASSES][16];
                static LONG64 held_rs[SELF_OBJ_CLASSES];
                static LONG64 held_uses, held_frames;
                UINT used = 0;
                for (UINT c = 1; c < SELF_OBJ_CLASSES; ++c) {
                    if (synth_mask & (1u << c)) {
                        memcpy(held_rows[c], synth_rows + c * 16, sizeof(held_rows[c]));
                        held_rs[c] = color_id;
                    } else if (held_rs[c] > 0 && color_id > held_rs[c] && color_id - held_rs[c] <= 3) {
                        if (!synth_mask) memset(synth_rows, 0, sizeof(synth_rows));
                        memcpy(synth_rows + c * 16, held_rows[c], sizeof(held_rows[c]));
                        synth_mask |= 1u << c;
                        used |= 1u << c;
                        ++held_uses;
                    }
                }
                if (used) {
                    LONG64 hf = ++held_frames;
                    if (hf <= 10 || (hf % 300) == 0)
                        log_msg("FM5 [object mv] held last motion for classes 0x%08x resolve=%lld (frames=%lld class-uses=%lld)",
                                used, color_id, hf, held_uses);
                }
            }
            if (synth_mask) {
                object_row_base = slot * SELF_OBJ_ROWS;
                memcpy((BYTE *)self_obj_rows_mapped + (SIZE_T)object_row_base * 16u,
                       synth_rows, sizeof(synth_rows));
                object_rows_valid = 1;
                cockpit_object_mask = synth_mask;
                cockpit_object_active = 1;
                LONG64 old = InterlockedCompareExchange64(&cockpit_object_last_log_resolve, 0, 0);
                if (old < 0 || color_id - old >= 300) {
                    InterlockedExchange64(&cockpit_object_last_log_resolve, color_id);
                    log_msg("FM5 [semantic] live semantic transforms active mask=0x%08x class1=%d class7=%d resolve=%lld", synth_mask, (synth_mask & (1u<<1)) ? 1 : 0, (synth_mask & (1u<<7)) ? 1 : 0, color_id);
                }
            }
        }
    }

    ID3D12Device_CreateRenderTargetView(g_device,self_mv_tex,NULL,cpu_handle(self_mv_rtv_heap,0,self_mv_rtv_inc));
    ID3D12Device_CreateRenderTargetView(g_device,self_reactive_tex,NULL,cpu_handle(self_mv_rtv_heap,1,self_mv_rtv_inc));
    ID3D12Device_CreateRenderTargetView(g_device,self_hist_color[self_hist_index],NULL,cpu_handle(self_mv_rtv_heap,2,self_mv_rtv_inc));
    ID3D12Device_CreateRenderTargetView(g_device,self_hist_class[self_hist_index],NULL,cpu_handle(self_mv_rtv_heap,3,self_mv_rtv_inc));
    ID3D12Device_CreateRenderTargetView(g_device,self_depth_copy_tex,NULL,cpu_handle(self_mv_rtv_heap,4,self_mv_rtv_inc));

    const D3D12_RESOURCE_STATES self_read_state =
        (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (depth_source_state != self_read_state)
        transition(cl, depth_source, depth_source_state, self_read_state);
    transition(cl,self_mv_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,self_reactive_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,self_hist_color[self_hist_index],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,self_hist_class[self_hist_index],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,self_depth_copy_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap *heap = self_mv_heap;
    real_SetDescriptorHeaps(cl, 1, &heap);
    real_SetGraphicsRootSignature(cl, self_mv_rs);
    real_SetGraphicsRootDescriptorTable(cl, 0, gpu_handle(self_mv_heap, 0, self_mv_inc));
    float self_consts[32];
    memset(self_consts, 0, sizeof(self_consts));
    memcpy(self_consts, reproj, sizeof(reproj));
    float render_jx = 0.0f, render_jy = 0.0f;
    dlss_debug_jitter(&render_jx, &render_jy);
    self_consts[16] = render_jx;
    self_consts[17] = render_jy;
    /* V17: semantic object path is the proven V13 UV x0.5 path; cockpit-specific
       zero-MV/current-color heuristics are removed. */
    self_consts[18] = object_rows_valid ? 1.0f : 0.0f;
    self_consts[19] = (float)object_row_base;
    self_consts[20]=self_hist_jx; self_consts[21]=self_hist_jy; self_consts[22]=(self_hist_valid && self_mv_history_valid)?1.0f:0.0f; self_consts[23]=InterlockedCompareExchange(&object_mv_uv_fix,0,0)?1.0f:0.0f;
    self_consts[24]=depth_flip?1.0f:0.0f;
    self_consts[25]=semantic_stale?1.0f:0.0f;
    self_consts[26]=cockpit_object_active?1.0f:0.0f;
    memcpy(&self_consts[27], &cockpit_object_mask, sizeof(cockpit_object_mask));
    /* 8th float4 carries history-bias policy only. No MV constants
       change. x=legacy dilated-class policy; y=opt-in cockpit detail;
       z=live gameplay guard class-1 transform confirmed for this color resolve. */
    self_consts[28] = 0.0f;
    self_consts[29] = (g_player_cls > 0) ? (float)g_player_cls : 1.0f; /* class the mirror traces belong to */
    real_SetGraphicsRoot32BitConstants(cl, 1, 32, self_consts, 0);
    real_SetPipelineState(cl, self_mv_pso);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[5]; for(int i=0;i<5;i++) rtvs[i]=cpu_handle(self_mv_rtv_heap,i,self_mv_rtv_inc);
    D3D12_VIEWPORT vp = {0, 0, (float)sw, (float)sh, 0, 1};
    D3D12_RECT sc = {0, 0, sw, sh};
    real_OMSetRenderTargets(cl, 5, rtvs, FALSE, NULL);
    real_RSSetViewports(cl, 1, &vp);
    real_RSSetScissorRects(cl, 1, &sc);
    real_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl, 3, 1, 0, 0);
    transition(cl,self_mv_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,self_reactive_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,self_hist_color[self_hist_index],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,self_hist_class[self_hist_index],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,self_depth_copy_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (depth_source_state != self_read_state)
        transition(cl, depth_source, self_read_state, depth_source_state);
    restore_game_graphics_state(cl, s);
    mv_jitter_dx=self_hist_jx-render_jx;
    mv_jitter_dy=self_hist_jy-render_jy;
    self_hist_jx=render_jx; self_hist_jy=render_jy; self_hist_valid=1; self_hist_index^=1u;

    memcpy(self_mv_prev_vp, cur_vp, sizeof(self_mv_prev_vp));
    /* Written only after the self-MV draw succeeds, same as the normal prev VP.
       A skipped resolve cannot silently impersonate a consecutive frame. */
    memcpy(class1_previous_root22_vp, class1_current_root22_vp, sizeof(class1_previous_root22_vp));
    class1_previous_root22_resolve = color_id;
    self_mv_history_valid = 1;
    self_last_color_id = color_id;
    if (out_motion) *out_motion = self_mv_tex; if (out_reactive) *out_reactive = self_reactive_tex;
    if (out_depth_copy) *out_depth_copy = self_depth_copy_tex;

    static LONG once;
    if (!InterlockedExchange(&once, 1)) {
        log_msg("FM5 HYBRID SELF-MV ACTIVE: class0=current standard-depth + scene root22 camera direct-clip; fresh semantic classes=V13 object transforms");
        log_msg("FM5 [depth] convention: live reverse-Z scene depth is converted to GenerateVelocity Z; stale semantic cockpit classes use zero-near/world-far fallback; jitter excluded from MV");
    }
    return 1;
}

  

static int capture_native_mv_target(ListState *s) {
    if (!s || !s->num_rtv) return 0;
    const ViewEntry *v = view_find(s->rtv[0].ptr);
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    if (!v || !v->resource || v->format != DXGI_FORMAT_R16G16_FLOAT || sw <= 0 || sh <= 0 ||
        v->width * 2 != (UINT)sw || v->height * 2 != (UINT)sh) {
        static LONG warned;
        if (!InterlockedExchange(&warned, 1)) {
            log_msg("FM5 native MV target mismatch; point-expansion mode skipped");
        }
        return 0;
    }
    if (native_mv_tex != v->resource) {
        native_mv_tex = v->resource;
        native_mv_w = v->width;
        native_mv_h = v->height;
        log_msg("FM5 native motion-vector target captured at %ux%u format=%d",
                native_mv_w, native_mv_h, (int)v->format);
    }
    InterlockedExchange(&native_mv_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    return 1;
}

static void note_mv_complete(ID3D12GraphicsCommandList *cl, const char *source) {
    LONG64 new_mv_seq = InterlockedIncrement64(&mv_seq);
    LONG64 ev = InterlockedIncrement64(&phase_event_seq);
    LONG64 pr = InterlockedCompareExchange64(&present_count, 0, 0);
    InterlockedExchange64(&mv_last_present, pr);
    InterlockedExchange64(&mv_last_event, ev);
    LONG tr = InterlockedCompareExchange(&phase_trace_remaining, 0, 0);
    if (tr > 0) {
        log_msg("PHASE MV event=%lld present=%lld mv_seq=%lld cl=%p source=%s",
                ev, pr, new_mv_seq, (void *)cl, source);
        InterlockedDecrement(&phase_trace_remaining);
    }
}

       

/* FM5's active gameplay resolve writes the full-resolution R11G11B10 scene colour,
   but has no DSV bound. Depth is captured separately by maybe_capture_scene_depth(). */
static BOOL note_scene_color(ListState *s) {
    if (!s || !s->num_rtv) {
        return FALSE;
    }
    const ViewEntry *c = view_find(s->rtv[0].ptr);
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    if (!c || !c->resource || c->format != DXGI_FORMAT_R11G11B10_FLOAT ||
        sw <= 0 || sh <= 0 || c->width != (UINT)sw || c->height != (UINT)sh) {
        static LONG warned;
        if (!InterlockedExchange(&warned, 1)) {
            log_msg("FM5 resolve color capture mismatch; DLAA dispatch skipped");
        }
        return FALSE;
    }
    if (c->resource != scene_color) {
        ID3D12Resource *old_color = scene_color;
        scene_color = c->resource;
        InterlockedExchange(&scene_color_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        /* A resolve-family/scene transition can swap the underlying world-color target.
           History from the previous resource is not spatially meaningful for the new one. */
        if (old_color) {
            self_mv_history_valid = 0;
            self_hist_valid = 0;
            dlss_reset_history();
        }
        log_msg("FM5 scene color captured at %ux%u format=%d resource=%p old=%p",
                c->width, c->height, (int)c->format, (void*)c->resource, (void*)old_color);
    }
    scene_color_rtv_handle = s->rtv[0];
    if (g_device) {
        if (!scene_color_own_rtv_heap) {
            D3D12_DESCRIPTOR_HEAP_DESC hd; memset(&hd, 0, sizeof(hd));
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
            if (SUCCEEDED(ID3D12Device_CreateDescriptorHeap(g_device, &hd, &IID_ID3D12DescriptorHeap,
                                                            (void **)&scene_color_own_rtv_heap)) && scene_color_own_rtv_heap)
                scene_color_own_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(scene_color_own_rtv_heap, &scene_color_own_rtv);
        }
        if (scene_color_own_rtv_heap && scene_color_own_rtv_res != scene_color) {
            D3D12_RENDER_TARGET_VIEW_DESC rd; memset(&rd, 0, sizeof(rd));
            rd.Format = c->format; rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            ID3D12Device_CreateRenderTargetView(g_device, scene_color, &rd, scene_color_own_rtv);
            scene_color_own_rtv_res = scene_color;
            log_msg("FM5 [replay] private scene color RTV created for resource=%p", (void *)scene_color);
        }
        if (scene_color_own_rtv_heap && scene_color_own_rtv_res == scene_color)
            scene_color_rtv_handle = scene_color_own_rtv;
    }
    InterlockedExchange(&scene_color_rtv_valid, 1);
    if (!scene_depth) {
        static LONG no_depth_warned;
        if (!InterlockedExchange(&no_depth_warned, 1)) {
            log_msg("FM5 resolve reached before scene depth was captured; DLAA dispatch skipped");
        }
        return FALSE;
    }
    return TRUE;
}


/* ---------------------------------------------------------------- FM5 self-MV forensics (Ctrl+Shift+Insert)
   Captures 32 consecutive pre-FinalCombine frames. Each frame stores nine 128x128
   full-resolution regions (3x3 across the view) from colour/depth/stencil/reconstructed
   MV, plus the corresponding 64x64 regions from raw GenerateVelocity and processed
   FinalCombine velocity. The latest GenerateVelocity selector, TexDims cb0 and all 26
   velocity-transform matrices from PS b1 are stored alongside the images.

   The capture is intentionally diagnostic rather than a production path. Resources are
   transitioned to COPY_SOURCE only around the copies, then restored before FinalCombine.
   A 16-slot readback ring and eight-frame lag keep CPU reads away from freshly submitted work.
*/
#define FORENSIC_CROPS 9
#define FORENSIC_N 128
#define FORENSIC_SEG_ROW 1024
#define FORENSIC_STAGE_ROOTS 32
#define FORENSIC_STAGE_CB_BYTES 8192
#define FORENSIC_STAGE_ROOT37_BYTES 8192
#define FORENSIC_STAGE_TABLE_CBVS 64
#define FORENSIC_STAGE_TABLE_CB_BYTES 8192
#define FORENSIC_STAGE_TABLE_SLOTS 64
#define FORENSIC_STAGE_DESCS (FORENSIC_STAGE_ROOTS * FORENSIC_STAGE_TABLE_SLOTS)

enum { FORENSIC_STAGE_RESOLVE = 1, FORENSIC_STAGE_FINALCOMBINE = 2, FORENSIC_STAGE_MV = 3 };

enum {
    FORENSIC_COLOR = 0,
    FORENSIC_DEPTH = 1,
    FORENSIC_STENCIL = 2,
    FORENSIC_RECON_MV = 3,
    FORENSIC_RAW_MV = 4,
    FORENSIC_PROCESSED_MV = 5,
    FORENSIC_POST_DLAA = 6,
    FORENSIC_BIAS = 7,
    FORENSIC_POST_FINAL = 8,
    FORENSIC_PRE_RESOLVE = 9
};

typedef struct {
    UINT magic;                 /* 'FTC1' = 0x31435446 */
    UINT frame;
    UINT selector;
    UINT velocity_offset;
    UINT flags;                 /* bit0 b0 valid, bit1 b1 valid */
    UINT reserved;
    LONG64 dispatch;
    LONG64 present;
    UINT b0_words[68];          /* 17 float4 ImageProcTexDimConstBuffer entries */
    UINT b1_words[SELF_OBJ_ROWS * 4]; /* FM5: 17 classes * 4 float4 rows = 1088 bytes */
} ForensicConstRecord;

typedef struct {
    UINT root;
    UINT slot;
    UINT size_bytes;
    UINT captured_bytes;
    UINT64 gpu;
    BYTE data[FORENSIC_STAGE_TABLE_CB_BYTES];
} ForensicTableCbvSnapshot;

typedef struct {
    UINT root;
    UINT slot;
    UINT kind;
    UINT view_format;
    UINT view_dimension;
    UINT resource_dimension;
    UINT resource_format;
    UINT sample_count;
    UINT mip_levels;
    UINT depth_or_array;
    UINT64 gpu_handle;
    UINT64 resource;
    UINT64 width;
    UINT height;
    UINT flags;
} ForensicDescSnapshot;

typedef struct {
    UINT magic;                 /* 'FST3' = 0x33545346 */
    UINT frame;
    UINT stage;                 /* 1 Resolve-2F4S, 2 FinalCombine */
    UINT flags;                 /* bit0 root37 was bound */
    LONG64 present;
    LONG64 resolve_seq;
    LONG64 mv_seq;
    UINT64 pso;
    UINT64 root_signature;
    UINT cbv_mask;
    UINT srv_mask;
    UINT uav_mask;
    UINT constants_mask;
    UINT tables_mask;
    UINT reserved;
    UINT64 cbv_gpu[FORENSIC_STAGE_ROOTS];
    UINT64 srv_gpu[FORENSIC_STAGE_ROOTS];
    UINT64 uav_gpu[FORENSIC_STAGE_ROOTS];
    UINT64 table_gpu[FORENSIC_STAGE_ROOTS];
    UINT cbv_bytes[FORENSIC_STAGE_ROOTS];
    UINT8 constants_count[FORENSIC_STAGE_ROOTS];
    UINT8 pad[FORENSIC_STAGE_ROOTS * 3];
    UINT constants[FORENSIC_STAGE_ROOTS][MAX_TRACKED_ROOT_CONSTANTS];
    BYTE cbv_data[FORENSIC_STAGE_ROOTS][FORENSIC_STAGE_CB_BYTES];
    UINT table_cbv_count;
    UINT desc_count;
    ForensicTableCbvSnapshot table_cbv[FORENSIC_STAGE_TABLE_CBVS];
    ForensicDescSnapshot desc[FORENSIC_STAGE_DESCS];
    UINT64 root37_gpu;
    UINT root37_bytes;
    UINT root37_reserved;
    BYTE root37_data[FORENSIC_STAGE_ROOT37_BYTES];
} ForensicStageSnapshot;


typedef struct {
    UINT selector;
    UINT velocity_offset;
    UINT flags;
    UINT b0_words[68];
    UINT b1_words[SELF_OBJ_ROWS * 4]; /* must not read past FM5's 118-row PostProcess buffer */
} ForensicLatestConstants;

static SRWLOCK forensic_const_lock = SRWLOCK_INIT;
static ForensicLatestConstants forensic_latest_constants;

#define FORENSIC_GEOM_BYTES 256

/* no keyboard interaction during driving. The diagnostic build arms
   itself, recognizes a sustained multi-class chase scene, and takes up to three
   separate 32-frame captures while the player drives normally. Timings are
   wall-clock-based; Present itself does not advance NGX or scene history. */

static UINT forensic_copy_cb_prefix(D3D12_GPU_VIRTUAL_ADDRESS gpu, BYTE *dst, UINT cap);

  

static int shader_blob_has_ascii(const BYTE *blob, SIZE_T size, const char *needle) {
    if (!blob || !size || !needle || !*needle) return 0;
    SIZE_T n = strlen(needle);
    if (n > size) return 0;
    for (SIZE_T i = 0; i + n <= size; ++i) if (!memcmp(blob + i, needle, n)) return 1;
    return 0;
}

/* defer the complete small Drivatar UI family rather than only glyphs.
   V19 identified three indexed textured-UI pixel shaders adjacent to GlyphInstanceData:
     f151c36e-5c9b0a12-65cde03e-0eb17777 (modTexture / rectangle path)
     eb18ab09-8baff95a-3c3393c3-69715836 (TexSampler / diffuseColor)
     07418a29-cc23d092-d8a98045-6a91b9e6 (TexSampler / finalCombineColor)
   These are deliberately exact FM5 shader hashes so world alpha materials are not moved.
   Indexed draws require full IA state capture; glyphs remain detected by VS semantics. */
#define UI_DEFER_CAP 64
/* Queued replays keep a private copy of the game's DSV descriptor, because the game may overwrite
   its own descriptor before our post-DLAA replay is recorded. */
static ID3D12DescriptorHeap *replay_dsv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE replay_dsv_start;
static UINT replay_dsv_inc;
static volatile LONG replay_dsv_next;
/* UI replay statistics, logged periodically to catch frames where deferred UI is lost. */
/* Diagnostic 7: replays depth-test against a private copy of scene depth taken right before them. */
static volatile LONG64 ui_stat_queued, ui_stat_overflow, ui_stat_stale_drop, ui_stat_stale_draws, ui_stat_replayed_draws;
static volatile LONG64 ui_stat_frames_with_replay, ui_stat_frames_without, ui_stat_prev_frame_draws;
static volatile LONG64 ui_stat_count_changes;
#define REPLAY_DSV_SLOTS 256
static D3D12_CPU_DESCRIPTOR_HANDLE replay_dsv_copy(D3D12_CPU_DESCRIPTOR_HANDLE src) {
    if (!g_device) return src;
    if (!replay_dsv_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd; memset(&hd, 0, sizeof(hd));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = REPLAY_DSV_SLOTS;
        ID3D12DescriptorHeap *h = NULL;
        if (FAILED(ID3D12Device_CreateDescriptorHeap(g_device, &hd, &IID_ID3D12DescriptorHeap, (void **)&h)) || !h) return src;
        h->lpVtbl->GetCPUDescriptorHandleForHeapStart(h, &replay_dsv_start);
        replay_dsv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        replay_dsv_heap = h;
    }
    LONG slot = (InterlockedIncrement(&replay_dsv_next) - 1) % REPLAY_DSV_SLOTS;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = replay_dsv_start;
    dst.ptr += (SIZE_T)slot * replay_dsv_inc;
    ID3D12Device_CopyDescriptorsSimple(g_device, 1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return dst;
}
typedef struct {
    ListState state;
    BOOL indexed;
    UINT count, instances;
    UINT start_vertex, start_instance;
    UINT start_index;
    INT base_vertex;
    LONG64 expected_resolve;
    D3D12_RESOURCE_STATES dsv_state;
    ID3D12Resource *dsv_res; /* depth resource at queue time (descriptor may be reused by the game) */
} DeferredUiDraw;
static DeferredUiDraw deferred_ui[UI_DEFER_CAP];
static UINT deferred_ui_count;
static LONG64 deferred_ui_resolve = -1;
static SRWLOCK deferred_ui_lock = SRWLOCK_INIT;

static int ui_hash_eq(const DWORD h[4], DWORD a, DWORD b, DWORD c, DWORD d) {
    return h && h[0] == a && h[1] == b && h[2] == c && h[3] == d;
}

static int ui_is_exact_glyph_pso(const ListState *s, int indexed) {
    if (!s || indexed || !s->pso || !is_scene_render_target(s)) return 0;
    ScanPsoMapEntry *m = scan_find_pso(s->pso);
    if (!m || !m->blend_enable || !m->depth_enable ||
        m->rtv0_format != (UINT)DXGI_FORMAT_R11G11B10_FLOAT ||
        m->src_blend != (UINT)D3D12_BLEND_ONE ||
        m->dst_blend != (UINT)D3D12_BLEND_INV_SRC_ALPHA ||
        !m->vs_copy || !m->vs_size) return 0;
    /* FM5: the VS has no "GlyphInstanceData" string; non-indexed premultiplied (ONE/INV_SRC_ALPHA) draws with a
       procedural (SV_VertexID) vertex shader are the text quads (name tags). */
    return shader_blob_has_ascii(m->vs_copy, m->vs_size, "GlyphInstanceData") &&
           shader_blob_has_ascii(m->vs_copy, m->vs_size, "SV_VertexID");
}

static int ui_is_exact_avatar_family_pso(const ListState *s, int indexed) {
    if (!s || !indexed || !s->pso || !is_scene_render_target(s)) return 0;
    ScanPsoMapEntry *m = scan_find_pso(s->pso);
    if (!m || !m->blend_enable || !m->depth_enable ||
        m->rtv0_format != (UINT)DXGI_FORMAT_R11G11B10_FLOAT ||
        m->src_blend != (UINT)D3D12_BLEND_ONE ||
        m->dst_blend != (UINT)D3D12_BLEND_INV_SRC_ALPHA) return 0;
    /* FM5 name tags (found with the shader picker): text PS 29186960 / VS 8454b382, frame PS 8bfcb2c0 and bb9503ac / VS 53fd45a6. */
    if (ui_hash_eq(m->hash, 0x29186960, 0xa6d5c1af, 0x8c5c245c, 0x944995db) ||
        ui_hash_eq(m->hash, 0x8bfcb2c0, 0x66080ec6, 0x2dbd17a6, 0xb2fbf95f) ||
        (m->hash[0] == 0xbb9503ac && m->hash[1] == 0x3e9dabd0 && m->vs_hash[0] == 0x53fd45a6)) return 1;
    return ui_hash_eq(m->hash, 0xf151c36e, 0x5c9b0a12, 0x65cde03e, 0x0eb17777) ||
           ui_hash_eq(m->hash, 0xeb18ab09, 0x8baff95a, 0x3c3393c3, 0x69715836) ||
           ui_hash_eq(m->hash, 0x07418a29, 0xcc23d092, 0xd8a98045, 0x6a91b9e6);
}

/* Cockpit mirror glass restore (Ctrl+Shift+F6): the glass goes through the 4K world DLAA with camera motion
   vectors and blurs in motion. 1 = put the raw (rear-NGX-resolved) glass back over the DLAA output, bicubic
   resampled at the world jitter (default, tested best); 0 = off. */
static volatile LONG mirror_unjit=1;
static float mirror_frame_jx,mirror_frame_jy; /* world jitter of the frame being resolved, latched before dlss_run */
static void mirror_unjit_offset(float *jx,float *jy){
    *jx=*jy=0.0f;
    if(InterlockedCompareExchange(&mirror_unjit,0,0)<=0)return;
    *jx=mirror_frame_jx;*jy=mirror_frame_jy; /* tested: +x,+y is the steady sign */
}
/* Diagnostic (Ctrl+Shift+F3): 0 = defer all UI (normal), 1 = avatars/images native, 2 = glyphs native, 3 = nothing deferred, 4 = auto (default: M/L = 5, others = 0), 5 = glyph text via black/white layers, avatars native */
static volatile LONG ui_defer_mode=4;

/* ---------------------------------------------------------------- UI text layer (M/L)
   The deferred text replay reads game buffers that may have changed by the time it runs (names deform or change
   colour). Instead the glyph draw is executed immediately, with the game's own data, but into two private render
   targets: one cleared to black and one to white. With the game's blend (src + dst*(1-a)) these give
   C = premultiplied text colour and W = C + (1-a), so (W-C) is the exact transmittance. After DLAA the text is
   composited as scene = scene*(W-C) + C, i.e. exactly what a deferred replay would have produced. */
static ID3D12Resource *ul_tex[2];
static ID3D12DescriptorHeap *ul_rtv_heap,*ul_srv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE ul_rtv[2];
static ID3D12RootSignature *ul_rs;
static ID3D12PipelineState *ul_mul_pso,*ul_add_pso;
static UINT ul_w,ul_h;
static volatile LONG ul_fail;
static volatile LONG64 ul_clear_resolve=-1,ul_valid_resolve=-1,ul_draws,ul_composites;
static int ul_init(UINT w,UINT h){
    if(ul_mul_pso&&ul_add_pso&&ul_tex[0]&&ul_tex[1]&&ul_w==w&&ul_h==h)return 1;
    if(InterlockedCompareExchange(&ul_fail,0,0)||!g_device)return 0;
    if(ul_mul_pso&&(ul_w!=w||ul_h!=h))return 0;
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *vb=NULL,*mb=NULL,*ab=NULL,*e=NULL,*sig=NULL,*se=NULL;
    HRESULT hr=E_FAIL;
    if(!compile||!serialize)goto fail;
    static const char vs[]="float4 main(uint i:SV_VertexID):SV_POSITION{float2 p=float2((i<<1)&2,i&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char mul_ps[]=
        "Texture2D<float3> C : register(t0);\n"
        "Texture2D<float3> W : register(t1);\n"
        "float4 main(float4 pos:SV_POSITION):SV_TARGET{int3 q=int3(int2(pos.xy),0);return float4(max(W.Load(q)-C.Load(q),0),1);}\n";
    static const char add_ps[]=
        "Texture2D<float3> C : register(t0);\n"
        "Texture2D<float3> W : register(t1);\n"
        "float4 main(float4 pos:SV_POSITION):SV_TARGET{int3 q=int3(int2(pos.xy),0);return float4(C.Load(q),0);}\n";
    hr=compile(vs,sizeof(vs)-1,"ul_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&vb,&e);
    if(FAILED(hr)||!vb)goto fail;
    if(e){e->lpVtbl->Release(e);e=NULL;}
    hr=compile(mul_ps,sizeof(mul_ps)-1,"ul_mul",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&mb,&e);
    if(FAILED(hr)||!mb){if(e)log_msg("FM5 [UI layer] SHADER ERROR: %s",(const char*)e->lpVtbl->GetBufferPointer(e));goto fail;}
    if(e){e->lpVtbl->Release(e);e=NULL;}
    hr=compile(add_ps,sizeof(add_ps)-1,"ul_add",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&ab,&e);
    if(FAILED(hr)||!ab){if(e)log_msg("FM5 [UI layer] SHADER ERROR: %s",(const char*)e->lpVtbl->GetBufferPointer(e));goto fail;}
    if(e){e->lpVtbl->Release(e);e=NULL;}
    D3D12_DESCRIPTOR_RANGE range;memset(&range,0,sizeof(range));
    range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=2;
    D3D12_ROOT_PARAMETER rp;memset(&rp,0,sizeof(rp));
    rp.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp.DescriptorTable.NumDescriptorRanges=1;rp.DescriptorTable.pDescriptorRanges=&range;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));rd.NumParameters=1;rd.pParameters=&rp;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&se);
    if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),sig->lpVtbl->GetBufferSize(sig),
        &IID_ID3D12RootSignature,(void**)&ul_rs);
    if(FAILED(hr)||!ul_rs)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.pRootSignature=ul_rs;
    pd.VS.pShaderBytecode=vb->lpVtbl->GetBufferPointer(vb);pd.VS.BytecodeLength=vb->lpVtbl->GetBufferSize(vb);
    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;
    D3D12_RENDER_TARGET_BLEND_DESC *bd=&pd.BlendState.RenderTarget[0];
    bd->BlendEnable=TRUE;bd->BlendOp=D3D12_BLEND_OP_ADD;bd->BlendOpAlpha=D3D12_BLEND_OP_ADD;
    bd->SrcBlendAlpha=D3D12_BLEND_ZERO;bd->DestBlendAlpha=D3D12_BLEND_ONE;
    bd->RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    /* pass 1: scene *= (W-C) */
    bd->SrcBlend=D3D12_BLEND_ZERO;bd->DestBlend=D3D12_BLEND_SRC_COLOR;
    pd.PS.pShaderBytecode=mb->lpVtbl->GetBufferPointer(mb);pd.PS.BytecodeLength=mb->lpVtbl->GetBufferSize(mb);
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&ul_mul_pso);
    if(FAILED(hr)||!ul_mul_pso)goto fail;
    /* pass 2: scene += C */
    bd->SrcBlend=D3D12_BLEND_ONE;bd->DestBlend=D3D12_BLEND_ONE;
    pd.PS.pShaderBytecode=ab->lpVtbl->GetBufferPointer(ab);pd.PS.BytecodeLength=ab->lpVtbl->GetBufferSize(ab);
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&ul_add_pso);
    if(FAILED(hr)||!ul_add_pso)goto fail;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=2;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&ul_rtv_heap);
    if(FAILED(hr)||!ul_rtv_heap)goto fail;
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&ul_srv_heap);
    if(FAILED(hr)||!ul_srv_heap)goto fail;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td;memset(&td,0,sizeof(td));td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width=w;td.Height=h;td.DepthOrArraySize=1;td.MipLevels=1;td.SampleDesc.Count=1;
    td.Format=DXGI_FORMAT_R11G11B10_FLOAT;td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    UINT rinc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    UINT sinc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    static const float clr[2][4]={{0,0,0,0},{1,1,1,1}};
    for(UINT i=0;i<2;++i){
        D3D12_CLEAR_VALUE cv;memset(&cv,0,sizeof(cv));cv.Format=DXGI_FORMAT_R11G11B10_FLOAT;memcpy(cv.Color,clr[i],sizeof(cv.Color));
        hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,
            D3D12_RESOURCE_STATE_RENDER_TARGET,&cv,&IID_ID3D12Resource,(void**)&ul_tex[i]);
        if(FAILED(hr)||!ul_tex[i])goto fail;
        ul_rtv[i]=cpu_handle(ul_rtv_heap,i,rinc);
        ID3D12Device_CreateRenderTargetView(g_device,ul_tex[i],NULL,ul_rtv[i]);
        D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
        v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;v.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        ID3D12Device_CreateShaderResourceView(g_device,ul_tex[i],&v,cpu_handle(ul_srv_heap,i,sinc));
    }
    ul_w=w;ul_h=h;
    if(e)e->lpVtbl->Release(e);if(sig)sig->lpVtbl->Release(sig);if(se)se->lpVtbl->Release(se);
    if(vb)vb->lpVtbl->Release(vb);if(mb)mb->lpVtbl->Release(mb);if(ab)ab->lpVtbl->Release(ab);if(cm)FreeLibrary(cm);
    log_msg("FM5 [UI layer] READY %ux%u: glyph text is drawn into black/white layers and composited after DLAA",w,h);
    return 1;
fail:
    InterlockedExchange(&ul_fail,1);
    log_msg("FM5 [UI layer] INIT FAILED hr=0x%08lx; text uses native/deferred path",(unsigned long)hr);
    if(e)e->lpVtbl->Release(e);if(sig)sig->lpVtbl->Release(sig);if(se)se->lpVtbl->Release(se);
    if(vb)vb->lpVtbl->Release(vb);if(mb)mb->lpVtbl->Release(mb);if(ab)ab->lpVtbl->Release(ab);if(cm)FreeLibrary(cm);
    return 0;
}
static int ui_mode_effective(void){
    LONG m=InterlockedCompareExchange(&ui_defer_mode,0,0);
    if(m==4)m=dlss_m_policy()?5:0;
    return (int)m;
}
/* returns 1 when the glyph draw was consumed (executed into the layers); 0 = draw natively / defer as before */
static int ui_layer_draw(ID3D12GraphicsCommandList *cl,const ListState *s,UINT vc,UINT ic,UINT sv,UINT si){
    if(ui_mode_effective()!=5||!s||!cl||!dlss_enabled()||!s->has_dsv||!s->num_vp||!scene_color)return 0;
    if(!InterlockedCompareExchange(&scene_color_rtv_valid,0,0))return 0;
    if(!ui_is_exact_glyph_pso(s,0))return 0;
    D3D12_RESOURCE_DESC sd;scene_color->lpVtbl->GetDesc(scene_color,&sd);
    if(sd.SampleDesc.Count!=1||sd.Format!=DXGI_FORMAT_R11G11B10_FLOAT)return 0;
    if(!ul_init((UINT)sd.Width,sd.Height))return 0;
    LONG64 expected=InterlockedCompareExchange64(&resolve_seq,0,0)+1;
    if(InterlockedCompareExchange64(&ul_clear_resolve,0,0)!=expected){
        static const float black[4]={0,0,0,0},white[4]={1,1,1,1};
        cl->lpVtbl->ClearRenderTargetView(cl,ul_rtv[0],black,0,NULL);
        cl->lpVtbl->ClearRenderTargetView(cl,ul_rtv[1],white,0,NULL);
        InterlockedExchange64(&ul_clear_resolve,expected);
    }
    for(UINT i=0;i<2;++i){
        real_OMSetRenderTargets(cl,1,&ul_rtv[i],FALSE,&s->dsv);
        real_RSSetViewports(cl,s->num_vp,s->vp);
        if(s->num_sc)real_RSSetScissorRects(cl,s->num_sc,s->sc);
        real_DrawInstanced(cl,vc,ic,sv,si);
    }
    restore_game_graphics_state(cl,s);
    InterlockedExchange64(&ul_valid_resolve,expected);
    LONG64 n=InterlockedIncrement64(&ul_draws);
    if(n<=3||(n%3000)==0)log_msg("FM5 [UI layer] glyph draw n=%lld resolve=%lld",n,expected);
    return 1;
}
static void ui_layer_composite(ID3D12GraphicsCommandList *cl,const ListState *final_state){
    if(!cl||!scene_color||!ul_srv_heap||!ul_mul_pso||!ul_add_pso)return;
    LONG64 rseq=InterlockedCompareExchange64(&resolve_seq,0,0);
    if(InterlockedCompareExchange64(&ul_valid_resolve,0,0)!=rseq)return;
    InterlockedExchange64(&ul_valid_resolve,-1);
    if(!InterlockedCompareExchange(&scene_color_rtv_valid,0,0))return;
    D3D12_RESOURCE_STATES color_before=(D3D12_RESOURCE_STATES)InterlockedCompareExchange(&scene_color_state,0,0);
    if(color_before!=D3D12_RESOURCE_STATE_RENDER_TARGET)transition(cl,scene_color,color_before,D3D12_RESOURCE_STATE_RENDER_TARGET);
    for(UINT i=0;i<2;++i)transition(cl,ul_tex[i],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    UINT sinc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    real_SetDescriptorHeaps(cl,1,&ul_srv_heap);
    real_SetGraphicsRootSignature(cl,ul_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(ul_srv_heap,0,sinc));
    real_OMSetRenderTargets(cl,1,&scene_color_rtv_handle,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)ul_w,(float)ul_h,0,1};
    D3D12_RECT sc={0,0,(LONG)ul_w,(LONG)ul_h};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_SetPipelineState(cl,ul_mul_pso);
    real_DrawInstanced(cl,3,1,0,0);
    real_SetPipelineState(cl,ul_add_pso);
    real_DrawInstanced(cl,3,1,0,0);
    for(UINT i=0;i<2;++i)transition(cl,ul_tex[i],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    if(color_before!=D3D12_RESOURCE_STATE_RENDER_TARGET)transition(cl,scene_color,D3D12_RESOURCE_STATE_RENDER_TARGET,color_before);
    InterlockedExchange(&scene_color_state,(LONG)color_before);
    if(final_state){
        restore_game_graphics_state(cl,final_state);
        if(final_state->stencil_ref_valid)real_OMSetStencilRef(cl,final_state->stencil_ref);
    }
    LONG64 n=InterlockedIncrement64(&ul_composites);
    if(n<=3||(n%3000)==0)log_msg("FM5 [UI layer] composite n=%lld resolve=%lld",n,rseq);
}
static int ui_should_defer(const ListState *s, int indexed) {
    LONG m=InterlockedCompareExchange(&ui_defer_mode,0,0);
    if(m==4)m=dlss_m_policy()?5:0; /* auto: M/L use the text layer (their deferred replay blinks/deforms), others defer everything */
    if(m==3)return 0;
    if(m==5)return ui_is_exact_avatar_family_pso(s, indexed); /* M: glyphs use the text layer, name tags are still deferred */
    if(m!=2&&ui_is_exact_glyph_pso(s, indexed))return 1;
    if(m!=1&&ui_is_exact_avatar_family_pso(s, indexed))return 1;
    return 0;
}

static int defer_ui_draw(const ListState *s, BOOL indexed, UINT count, UINT instances,
                         UINT start_vertex, UINT start_index, INT base_vertex, UINT start_instance) {
    if (!s || !dlss_enabled() || !InterlockedCompareExchange(&scene_color_rtv_valid, 0, 0)) return 0;
    LONG64 expected = InterlockedCompareExchange64(&resolve_seq, 0, 0) + 1;
    int queued = 0;
    AcquireSRWLockExclusive(&deferred_ui_lock);
    if (deferred_ui_resolve != expected) {
        deferred_ui_resolve = expected;
        deferred_ui_count = 0;
    }
    if (deferred_ui_count >= UI_DEFER_CAP) InterlockedIncrement64(&ui_stat_overflow);
    if (deferred_ui_count < UI_DEFER_CAP) {
        InterlockedIncrement64(&ui_stat_queued);
        DeferredUiDraw *d = &deferred_ui[deferred_ui_count++];
        memset(d, 0, sizeof(*d));
        d->state = *s;
        d->indexed = indexed;
        d->count = count; d->instances = instances;
        d->start_vertex = start_vertex; d->start_index = start_index;
        d->base_vertex = base_vertex; d->start_instance = start_instance;
        d->expected_resolve = expected;
        d->dsv_state = (D3D12_RESOURCE_STATES)InterlockedCompareExchange(&scene_depth_state, 0, 0);
        if (s->has_dsv) {
            const ViewEntry *qv = view_find(s->dsv.ptr);
            d->dsv_res = qv ? qv->resource : NULL;
            d->state.dsv = replay_dsv_copy(s->dsv);
        }
        queued = 1;
    }
    ReleaseSRWLockExclusive(&deferred_ui_lock);
    if (queued) {
        static LONG logged_glyph, logged_avatar;
        ScanPsoMapEntry *m = scan_find_pso(s->pso);
        if (m && !indexed && !InterlockedExchange(&logged_glyph, 1))
            log_msg("FM5 [UI defer] glyph defer active PS=%08lx-%08lx-%08lx-%08lx", m->hash[0], m->hash[1], m->hash[2], m->hash[3]);
        if (m && indexed && !InterlockedExchange(&logged_avatar, 1))
            log_msg("FM5 [UI defer] avatar/UI-image defer active PS=%08lx-%08lx-%08lx-%08lx", m->hash[0], m->hash[1], m->hash[2], m->hash[3]);
    }
    return queued;
}

static void replay_deferred_ui(ID3D12GraphicsCommandList *cl, const ListState *final_state) {
    if (!cl || !scene_color || !InterlockedCompareExchange(&scene_color_rtv_valid, 0, 0)) return;
    LONG64 rseq = InterlockedCompareExchange64(&resolve_seq, 0, 0);
    DeferredUiDraw local[UI_DEFER_CAP];
    UINT n = 0;
    AcquireSRWLockExclusive(&deferred_ui_lock);
    if (deferred_ui_resolve == rseq && deferred_ui_count) {
        n = deferred_ui_count;
        if (n > UI_DEFER_CAP) n = UI_DEFER_CAP;
        memcpy(local, deferred_ui, n * sizeof(local[0]));
        deferred_ui_count = 0;
        deferred_ui_resolve = -1;
    } else if (deferred_ui_resolve >= 0 && deferred_ui_resolve < rseq) {
        InterlockedIncrement64(&ui_stat_stale_drop);
        InterlockedAdd64(&ui_stat_stale_draws, (LONG64)deferred_ui_count);
        deferred_ui_count = 0;
        deferred_ui_resolve = -1;
    }
    ReleaseSRWLockExclusive(&deferred_ui_lock);
    {
        LONG64 frames = InterlockedIncrement64(&ui_stat_frames_with_replay); /* counts every final-combine frame */
        if (!n) InterlockedIncrement64(&ui_stat_frames_without);
        InterlockedAdd64(&ui_stat_replayed_draws, (LONG64)n);
        if ((LONG64)n != InterlockedExchange64(&ui_stat_prev_frame_draws, (LONG64)n)) InterlockedIncrement64(&ui_stat_count_changes);
        if ((frames % 240) == 0)
            log_msg("FM5 [UI defer] STATS frames=%lld queued=%lld replayed=%lld frames_without_ui=%lld stale_drops=%lld stale_draws=%lld overflow=%lld count_changes=%lld preset=%s",
                    frames, ui_stat_queued, ui_stat_replayed_draws, ui_stat_frames_without, ui_stat_stale_drop,
                    ui_stat_stale_draws, ui_stat_overflow, ui_stat_count_changes, dlss_preset_name());
    }
    if (!n) return;

    D3D12_RESOURCE_STATES color_before = (D3D12_RESOURCE_STATES)InterlockedCompareExchange(&scene_color_state, 0, 0);
    if (color_before != D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl, scene_color, color_before, D3D12_RESOURCE_STATE_RENDER_TARGET);

    D3D12_RESOURCE_STATES scene_depth_before = (D3D12_RESOURCE_STATES)InterlockedCompareExchange(&scene_depth_state, 0, 0);
    D3D12_RESOURCE_STATES scene_depth_now = scene_depth_before;
    UINT replayed = 0, indexed_replayed = 0;
    for (UINT i = 0; i < n; ++i) {
        DeferredUiDraw *d = &local[i];
        if (d->state.has_dsv && d->dsv_res == scene_depth && scene_depth_now != d->dsv_state) {
            transition(cl, scene_depth, scene_depth_now, d->dsv_state);
            scene_depth_now = d->dsv_state;
        }
        restore_game_graphics_bindings_only(cl, &d->state);
        if (d->state.num_vp) real_RSSetViewports(cl, d->state.num_vp, d->state.vp);
        if (d->state.num_sc) real_RSSetScissorRects(cl, d->state.num_sc, d->state.sc);
        /* The draw's own stencil reference: without this the replay used whatever reference happened to be current
           (shadow replay, DLAA passes), which differs between presets. */
        if (d->state.stencil_ref_valid) real_OMSetStencilRef(cl, d->state.stencil_ref);
        real_OMSetRenderTargets(cl, 1, &scene_color_rtv_handle, FALSE,
                                d->state.has_dsv ? &d->state.dsv : NULL);
        if (d->indexed) {
            real_DrawIndexedInstanced(cl, d->count, d->instances, d->start_index, d->base_vertex, d->start_instance);
            ++indexed_replayed;
        } else {
            real_DrawInstanced(cl, d->count, d->instances, d->start_vertex, d->start_instance);
        }
        ++replayed;
    }
    if (scene_depth && scene_depth_now != scene_depth_before)
        transition(cl, scene_depth, scene_depth_now, scene_depth_before);
    if (color_before != D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl, scene_color, D3D12_RESOURCE_STATE_RENDER_TARGET, color_before);
    InterlockedExchange(&scene_color_state, (LONG)color_before);
    InterlockedExchange(&scene_depth_state, (LONG)scene_depth_before);
    if (final_state) {
        restore_game_graphics_state(cl, final_state);
        if (final_state->stencil_ref_valid) real_OMSetStencilRef(cl, final_state->stencil_ref);
    }

    static LONG64 replay_seq;
    LONG64 k = InterlockedIncrement64(&replay_seq);
    if (k <= 8 || (k % 300) == 0)
        log_msg("FM5 [UI defer] replayed %u deferred UI draw(s), %u indexed, after DLAA resolve=%lld", replayed, indexed_replayed, rseq);
}

 

static void forensic_snapshot_mv_constants(const ListState *s) {
    if (!s) return;
    ForensicLatestConstants t;
    memset(&t, 0, sizeof(t));
    if ((s->constants_mask & (1u << 19)) && s->constants_count[19] >= 1) {
        t.selector = s->constants[19][0];
        t.velocity_offset = (t.selector >> 4) & 15u;
        InterlockedExchange(&object_velocity_offset, (LONG)t.velocity_offset);
    }
    if ((s->cbv_mask & (1u << 29)) && read_cb_range_bytes(s->cbv[29], 0, t.b0_words, sizeof(t.b0_words))) {
        t.flags |= 1u;
    }
    if (s->cbv_root37_valid) {
        UINT64 off = (UINT64)(FM5_POST_VELOCITY_ROW + t.velocity_offset) * 16ull;
        if (read_cb_range_bytes(s->cbv_root37, off, t.b1_words, sizeof(t.b1_words))) t.flags |= 2u;
    }
    AcquireSRWLockExclusive(&forensic_const_lock);
    forensic_latest_constants = t;
    ReleaseSRWLockExclusive(&forensic_const_lock);

    /* Production semantic object-MV snapshot. b1_words already begins at
       Post[27 + velocityOffset], so rows 0..3 are class 0 and cls*4 indexes
       exactly the per-class transform used by FM5 GenerateVelocity. */
    if (t.flags & 2u) {
        LONG64 rid = InterlockedCompareExchange64(&resolve_seq, 0, 0);
        UINT slot = (UINT)((UINT64)rid & (SELF_OBJ_UPLOAD_SLOTS - 1));
        AcquireSRWLockExclusive(&object_mv_lock);
        object_mv_snapshot[slot].resolve_id = rid;
        object_mv_snapshot[slot].valid = 1;
        memcpy(object_mv_snapshot[slot].rows, t.b1_words, sizeof(object_mv_snapshot[slot].rows));
        ReleaseSRWLockExclusive(&object_mv_lock);
    }
}

/* FinalCombine binds the same Post[] semantic transform block as GenerateVelocity.
   Capture_023 showed the transform bytes are identical while the native velocity pass is
   present. Refresh from the current FinalCombine draw so opponent/object classes stay
   current when GenerateVelocity stops issuing. Cockpit class 1 is handled per-pixel by the
   capture-derived depth band, independent of native-pass cadence. */
static void refresh_object_mv_from_finalcombine(const ListState *s) {
    if (!s || !s->cbv_root37_valid || !s->cbv_root37) return;
    UINT rows[SELF_OBJ_ROWS * 4];
    UINT off = (UINT)InterlockedCompareExchange(&object_velocity_offset, 0, 0);
    UINT64 byte_off = (UINT64)(FM5_POST_VELOCITY_ROW + off) * 16ull;
    if (!read_cb_range_bytes(s->cbv_root37, byte_off, rows, sizeof(rows))) return;
    LONG64 rid = InterlockedCompareExchange64(&resolve_seq, 0, 0);
    if (rid <= 0) return;
    UINT slot = (UINT)((UINT64)rid & (SELF_OBJ_UPLOAD_SLOTS - 1));
    AcquireSRWLockExclusive(&object_mv_lock);
    object_mv_snapshot[slot].resolve_id = rid;
    object_mv_snapshot[slot].valid = 1;
    memcpy(object_mv_snapshot[slot].rows, rows, sizeof(rows));
    ReleaseSRWLockExclusive(&object_mv_lock);
}

static UINT forensic_copy_cb_prefix(D3D12_GPU_VIRTUAL_ADDRESS gpu, BYTE *dst, UINT cap) {
    BufferMeta b;
    if (!gpu || !dst || !cap || !buffer_meta_for_gpu(gpu, &b)) return 0;
    UINT64 base_off = gpu - b.gpu;
    UINT64 avail = b.size > base_off ? b.size - base_off : 0;
    if (!avail || (b.heap_type != D3D12_HEAP_TYPE_UPLOAD && b.heap_type != D3D12_HEAP_TYPE_READBACK) || !b.mapped) return 0;
    UINT n = (UINT)(avail < cap ? avail : cap);
    memcpy(dst, (const BYTE *)b.mapped + base_off, n);
    return n;
}

              

static volatile LONG64 valid_depth_seq=-1;
/* B1: must be visible in run_dlss_pre_final, below. */
static volatile LONG mirror_mask_select=5; /* default T34+T16; 0 T34, 1 T16, 2 T40, 3 both housings, 4 all 3, 5 image+T16 */
/* Current-frame mirror coverage hints are also read by cockpit logging. */
static volatile LONG64 tag_mask_hint=-1,tag_mask_draws;
static volatile LONG64 mirror_mask_hint=-1;
static int cockpit_rear_mode(void);
/* private triplet pipeline defined near the mirror-layer renderers. */
static int world_prepare(ID3D12GraphicsCommandList *,const ListState *,ID3D12Resource *,ID3D12Resource *,ID3D12Resource *,LONG64);
static void world_copy_to_scene(ID3D12GraphicsCommandList *,ID3D12Resource *,D3D12_RESOURCE_STATES);
static int car_pass_run(ID3D12GraphicsCommandList *,const ListState *,ID3D12Resource *,D3D12_RESOURCE_STATES,int,UINT,int);

static void world_recover_native(ID3D12GraphicsCommandList *,ID3D12Resource *,D3D12_RESOURCE_STATES,ID3D12Resource *);
static int fringe_restore(ID3D12GraphicsCommandList *,const ListState *,ID3D12Resource *,D3D12_RESOURCE_STATES,UINT);
static int mirror_restore(ID3D12GraphicsCommandList *,const ListState *,ID3D12Resource *,D3D12_RESOURCE_STATES,UINT,LONG64);
static int housing_init_restore(void);
static void mirror_invalidate(void);
static void view_start_prewarm(UINT w,UINT h);
static volatile LONG view_prewarm_state; /* 0 idle, 1 core worker, 2 core ready, 3 core failed */
static volatile LONG view_advanced_state; /* 0 idle, 1 advanced compiling, 2 full AA ready, 3 advanced failed */
static ID3D12Resource *world_color, *world_motion, *world_depth;
/* The original rear startup is completely untouched: view mirror PSOs only
   initialize after the user explicitly opts in during gameplay. Toggling off
   restores rear's initial no-split mirror state without restarting the game. */
/* mirror view: policy changes are applied ONLY on the rendering thread. The
   expensive GPU PSOs/textures are constructed on a low-priority worker after
   native gameplay MVs appear. No PSO creation may occur in a hotkey handler. */
static void view_activate_and_route(LONG64 rs,LONG64 mv){
    static LONG applied_fringe=7;
    LONG target=0;
    /* Race start fix: a race that begins in bonnet/helmet view (forced, or carried over from the previous race) never
       went through a view change, so the mirror split kept stale state from the menus/previous race and the mirror
       stayed without DLAA until the camera was cycled. Entering gameplay (scene resolves switch to 2F4S from the
       front-end/intro family) now replays what a camera cycle does: view unknown -> detected view, split re-armed. */
    {
        static LONG last_role=-1;
        LONG role=InterlockedCompareExchange(&active_resolve_role,0,0);
        if(role==ROLE_RESOLVE_2F4S&&last_role!=-1&&last_role!=ROLE_RESOLVE_2F4S){
            InterlockedExchange(&view_active,0);
            if(InterlockedExchange(&view_gameplay_enabled,0)){
                InterlockedExchange(&world_mode,0);
                InterlockedExchange(&mirror_aa_mode,0);
                dlss_housing_reset();mirror_invalidate();dlss_reset_history();
            }
            log_msg("FM5 [mirror view] GAMEPLAY ENTRY rs=%lld role %ld -> %ld: view and mirror split re-armed",
                    rs,(long)last_role,(long)role);
        }
        last_role=role;
    }
    if(!target){
        /* Classify the actual camera-to-car pose. Neither a cockpit-material
           PSO nor T16 draw counts distinguish cockpit/bonnet reliably in logs. */
        LONG observed=camdetect_detect_camera_view(rs);
        {
            /* ~1.5 s of gameplay with the camera known but no car near it = bonnet/helmet view. Replays and
               cinematic cameras (far from the car) are excluded by the gameplay checks. */
            static LONG no_car_run;
            int gameplay=InterlockedCompareExchange(&final_route_final,0,0)==0&&!self_final_view_camera_active;
            if(observed==CAMDETECT_NO_CAR&&gameplay){
                if(++no_car_run>=90){
                    observed=3;
                    if(no_car_run==90)
                        log_msg("FM5 [camera detect] NO CAR NEAR CAMERA for 90 gameplay resolves rs=%lld: BONNET/helmet view",rs);
                }else observed=0;
            }else{
                if(observed!=CAMDETECT_NO_CAR)no_car_run=0;
                if(observed==CAMDETECT_NO_CAR)observed=0;
            }
        }
        if(observed>=1&&observed<=3){
            LONG prior=InterlockedCompareExchange(&camdetect_candidate_view,0,0);
            LONG count=observed==prior?InterlockedIncrement(&camdetect_candidate_streak):1;
            if(observed!=prior){InterlockedExchange(&camdetect_candidate_view,observed);
                               InterlockedExchange(&camdetect_candidate_streak,1);}
            if(count>=5)InterlockedExchange(&view_auto,observed);
        }
        target=InterlockedCompareExchange(&view_auto,0,0);
    }
    LONG oldView=InterlockedExchange(&view_active,target);
    if(oldView!=target){
        InterlockedExchange64(&view_transition_resolve,rs);
        InterlockedExchange(&mirror_mask_select,target==1?5:0);
        dlss_housing_reset();dlss_reset_history();mirror_invalidate();
        log_msg("FM5 [mirror view] VIEW resolve=%lld %s -> %s: T16=%s T34=ISOLATED",
           rs,view_name(oldView),view_name(target),
           target==1?"SEPARATE":"WORLD");
    }
    /* M chase is a TRUE bypass: do not write mirror masks or run the housing
       island. In cockpit/bonnet M still separates T34 from the world feature. */
    int wantSplit=FM5_MIRROR_SPLIT &&
                  !(chase_bypass_policy() && target==1);
    if(!wantSplit){
        if(InterlockedExchange(&view_gameplay_enabled,0)){
            InterlockedExchange(&world_mode,0);
            InterlockedExchange(&mirror_aa_mode,0);
                dlss_housing_reset();mirror_invalidate();dlss_reset_history();
            log_msg("FM5 [mirror view] MIRROR BYPASS rs=%lld preset=%s view=%s (world NGX retained)",
                    rs,dlss_preset_name(),view_name(target));
        }
        return;
    }
    /* Prewarm normally waits for native gameplay MVs, but FM5 does not issue GenerateVelocity in cockpit/bonnet,
       so a session whose first race starts in those views never got its mirror split. A detected cockpit/bonnet
       pose (2F4S gameplay only) is just as good evidence of gameplay. */
    if(mv<4&&target!=2&&target!=3) return;
    LONG prewarm=InterlockedCompareExchange(&view_prewarm_state,0,0);
    if(prewarm==0){
        view_start_prewarm(self_mv_w,self_mv_h);
        return;
    }
    if(prewarm!=2){
        /* Defer the split while initialization is ongoing; keep world K or M
           running normally, and never block game command-list recording. */
        return;
    }
    if(InterlockedCompareExchange(&view_gameplay_enabled,1,0)==0){
        InterlockedExchange(&world_mode,3);
        /* core restore: no advanced shader call on the render thread. */
        InterlockedExchange(&mirror_aa_mode,0);
        log_msg("FM5 [mirror view] MIRROR READY rs=%lld preset=%s view=%s prewarmed=1 T34=current_frame_separate",
                rs,dlss_preset_name(),view_name(target));
    }
    /* Native T34 NGX owns interior mirror AA when enabled. Avoid applying
       mirror view's second spatial blur on top; an NGX failure restores the mirror view AA
       fallback automatically on the next gameplay resolve. */
    /* Do not remove mirror view AA merely because the rear worker initialized: the
       old rear never submitted an NGX frame. Keep real current-frame AA until
       a completed private rear result is actually composited at least once. */
    LONG advanced=InterlockedCompareExchange(&view_advanced_state,0,0);
    LONG desiredAA=0; /* safe matched restore even while shaders compile */
    if(advanced==2){
        if(target==1)desiredAA=10; /* chase independent T16, T34 raw */
    }
    if(InterlockedCompareExchange(&mirror_aa_mode,0,0)!=desiredAA){
        InterlockedExchange(&mirror_aa_mode,desiredAA);
        dlss_housing_reset();mirror_invalidate();
    }
    LONG edge=7;
    if(applied_fringe!=edge){
        applied_fringe=edge;
        dlss_reset_history();dlss_housing_reset();mirror_invalidate();
        log_msg("FM5 [mirror view] EDGE ACTIVE rs=%lld policy=%ld",rs,edge);
    }
}

static void run_dlss_pre_final(ID3D12GraphicsCommandList *cl, ListState *s) {
    LONG64 seq = InterlockedCompareExchange64(&mv_seq, 0, 0);
    LONG64 rseq = InterlockedCompareExchange64(&resolve_seq, 0, 0);
    static LONG64 seen_mv_seq;
    static LONG64 seen_resolve_seq;
    static volatile LONG64 dispatch_seq;
    static LONG unknown_depth_warned;

    UINT final_color_candidates = 0;
    LONG resolve_role_now = InterlockedCompareExchange(&active_resolve_role, 0, 0);
    /* FinalCombine is the authority for the visible world-render color in both
       resolve families. Pre-race 2F4S intros can bind a different 4K R11G11B10
       texture than the cached resolve RTV, just like the 4F8S front-end did. */
    ID3D12Resource *final_color = find_finalcombine_color(s, &final_color_candidates);
    ID3D12Resource *color_input = scene_color;
    /* 2F4S routing is finalized after current MV age and semantic hints are known.
       Front-end 4F8S remains FinalCombine-authoritative. */
    if (resolve_role_now == ROLE_RESOLVE_4F8S && final_color) color_input = final_color;
    ID3D12Resource *depth_input = mv_depth_tex ? mv_depth_tex : scene_depth;
    if (!dlss_enabled()) {
        self_mv_history_valid = 0;
        return;
    }
    fm5_latch_final_view_camera(s, rseq);
    view_activate_and_route(rseq,seq);
    /* Self-generated MVs bootstrap before FM5 ever issues GenerateVelocity
       (menus, showroom/front-end and pre-race intros). */
    if (!color_input || !depth_input || rseq == 0) {
        return;
    }

    /* FinalCombine consumes txWorldRender + txVelocity. It is therefore a stronger frame
       boundary than Azimuth Present: by the time we enter this draw, the scene resolve
       and the game's velocity processing have both completed. Evaluate at most once per
       new gameplay resolve, using the last raw-MV replay produced before FinalCombine. */
    if (rseq == seen_resolve_seq) {
        return;
    }
    seen_resolve_seq = rseq;

    int native_pass_new = (seq != seen_mv_seq);
    if (native_pass_new) seen_mv_seq = seq;

    if (!InterlockedCompareExchange(&scene_depth_convention_known, 0, 0)) {
        if (!InterlockedExchange(&unknown_depth_warned, 1)) {
            log_msg("FM5 DLAA waiting for a clear value from the captured scene depth");
        }
        dlss_end_frame(0);
        return;
    }
    InterlockedExchange(&unknown_depth_warned, 0);

    LONG64 now_present = InterlockedCompareExchange64(&present_count, 0, 0);
    LONG64 depth_present = InterlockedCompareExchange64(&scene_depth_last_present, 0, 0);
    LONG64 last_mv_present = InterlockedCompareExchange64(&mv_last_present, 0, 0);
    LONG64 last_mv_event = InterlockedCompareExchange64(&mv_last_event, 0, 0);
    LONG64 last_resolve_present = InterlockedCompareExchange64(&resolve_last_present, 0, 0);
    LONG64 last_resolve_event = InterlockedCompareExchange64(&resolve_last_event, 0, 0);
    LONG64 mv_present_age = last_mv_present >= 0 ? now_present - last_mv_present : -1;
    LONG64 resolve_present_age = last_resolve_present >= 0 ? now_present - last_resolve_present : -1;
    LONG64 depth_present_age = depth_present >= 0 ? now_present - depth_present : -1;
    LONG64 mv_event_age = (last_mv_event >= 0 && last_resolve_event >= 0) ? last_resolve_event - last_mv_event : -1;

    /* producer-routed 2F4S selection with gameplay guard as the fail-safe.
       Important invariants:
       - fresh native velocity is POSITIVE gameplay evidence only; stale MV never means cinematic;
       - class-7/opponents are irrelevant, so solo races/time trials work;
       - a learned producer signature remains gameplay-authoritative through long cockpit MV gaps;
       - an alternate FinalCombine resource with a known stale writer is never sent to DLAA;
       - before gameplay is learned, no-MV 2F4S keeps pre-race coverage. */
    int final_route = 0;
    const char *route_reason = "scene-default";
    ColorWriter fcw; memset(&fcw, 0, sizeof(fcw));
    int have_fcw = final_color && colorwriter_get_color_writer(final_color, &fcw);
    int final_writer_current = have_fcw && fcw.resolve == rseq;
    /* Positive evidence means a GenerateVelocity pass actually advanced for this
       resolve, not merely that an old pass is still only 1-2 Presents old. */
    int native_fresh = native_pass_new && mv_present_age >= 0 && mv_present_age <= 2;
    int native_fresh_2f4s = resolve_role_now == ROLE_RESOLVE_2F4S && native_fresh;
    InterlockedExchange(&final_route_native_fresh_2f4s, native_fresh_2f4s ? 1 : 0);
    if (native_fresh_2f4s) InterlockedIncrement(&final_route_native_fresh_streak_2f4s);
    else InterlockedExchange(&final_route_native_fresh_streak_2f4s, 0);

    LONG64 sem_hint = InterlockedCompareExchange64(&colorwriter_semantic_hint, 0, 0);
    UINT sem_mask = (sem_hint == rseq) ? (UINT)InterlockedCompareExchange(&colorwriter_semantic_mask, 0, 0) : 0u;

    if (resolve_role_now == ROLE_RESOLVE_2F4S) {
        static LONG64 last_writer_log = -100000;
        static ID3D12Resource *last_writer_color;
        static DWORD last_writer_ps[4];
        int changed = (final_color != last_writer_color) ||
                      (have_fcw && !hash_eq4(fcw.ps, last_writer_ps));
        if (changed || rseq - last_writer_log >= 240) {
            last_writer_log = rseq;
            last_writer_color = final_color;
            if (have_fcw) memcpy(last_writer_ps, fcw.ps, sizeof(last_writer_ps));
            else memset(last_writer_ps, 0, sizeof(last_writer_ps));
            log_msg("FM5 [final route] COLOR-PRODUCER resolve=%lld final=%p scene=%p candidates=%u writer=%s current=%d PS=%08lx-%08lx-%08lx-%08lx role=%u writer_resolve=%lld",
                    rseq, (void *)final_color, (void *)scene_color, final_color_candidates,
                    have_fcw ? "KNOWN" : "UNKNOWN", final_writer_current,
                    fcw.ps[0], fcw.ps[1], fcw.ps[2], fcw.ps[3], fcw.role, fcw.resolve);
        }

        /* Learn only from a stable producer observed during fresh normal-race velocity.
           There is no opponent/class requirement. Once learned, later MV staleness does
           not change routing, which is essential for cockpit and solo events. */
        if (native_fresh && !self_final_view_camera_active && have_fcw && final_writer_current)
            final_route_learn_gameplay_writer(&fcw, rseq, sem_mask, final_color, scene_color);
        else if (!native_fresh) {
            InterlockedExchange(&final_route_learn_streak, 0);
            InterlockedExchange(&final_route_learn_valid, 0);
        }

        LONG learned_count = InterlockedCompareExchange(&final_route_gameplay_writer_count, 0, 0);
        if (!native_fresh && learned_count == 0 && have_fcw && final_writer_current)
            final_route_learn_startup_cinematic_writer(&fcw, rseq);
        else if (learned_count > 0) {
            InterlockedExchange(&final_route_cine_learn_streak, 0);
            InterlockedExchange(&final_route_cine_learn_valid, 0);
        }

        int learned_match = have_fcw && final_route_gameplay_writer_match(fcw.ps);
        int cinematic_match = have_fcw && final_route_cinematic_writer_match(fcw.ps);

        if (final_color && final_color != scene_color) {
            if (native_fresh) {
                /* Immediate gameplay protection, even before the signature reaches its
                   four-frame learning threshold. */
                color_input = scene_color;
                route_reason = "fresh-native-gameplay";
            } else if (learned_match) {
                color_input = scene_color;
                route_reason = "learned-gameplay-producer";
            } else if (have_fcw && !final_writer_current) {
                /* Never temporalize an alternate resource proven to have been written
                   before this resolve. This is a frame-provenance rule, not scene guessing. */
                color_input = scene_color;
                route_reason = "stale-final-writer";
            } else if (learned_count > 0) {
                if (cinematic_match && final_writer_current) {
                    color_input = final_color;
                    final_route = 1;
                    route_reason = "learned-cinematic-producer";
                } else {
                    /* Once gameplay exists, every unknown producer is treated as gameplay
                       until proven otherwise. This is deliberately asymmetric: losing AA in
                       an unclassified replay camera is preferable to regressing 24B gameplay. */
                    color_input = scene_color;
                    route_reason = have_fcw ? "unknown-producer-after-gameplay" : "unknown-after-gameplay";
                }
            } else {
                /* Startup/pre-race path: no gameplay signature exists yet, and the exact
                   FinalCombine-bound resource is the only path that previously made
                   those 2F4S cinematics visible to DLAA. Stable current producers are
                   remembered as startup-cinematic signatures for post-race/replay reuse. */
                color_input = final_color;
                final_route = 1;
                route_reason = cinematic_match ? "startup-cinematic-producer" : "startup-final";
            }
        } else {
            color_input = scene_color;
            route_reason = "same-resource";
        }
    } else {
        InterlockedExchange(&final_route_native_fresh_2f4s, 0);
        InterlockedExchange(&final_route_native_fresh_streak_2f4s, 0);
    }

    /* manual AB is never automatic gameplay classification. In particular
       AUTO keeps the final route/gameplay guard safe choice and cannot be changed by MV stalls,
       allocations or class-7 appearance. FINAL override requires an alternate
       FinalCombine color whose writer is proven current on this resolve. */
    if (resolve_role_now == ROLE_RESOLVE_2F4S) {
        LONG override = InterlockedCompareExchange(&final_route_color_override, 0, 0);
        if (override == 2) {
            color_input = scene_color;
            final_route = 0;
            route_reason = "manual-scene";
        } else if (override == 1) {
            if (final_color && final_color != scene_color && final_writer_current) {
                color_input = final_color;
                final_route = 1;
                route_reason = "manual-current-final";
            } else {
                color_input = scene_color;
                final_route = 0;
                route_reason = final_color == scene_color ? "manual-final-equals-scene" :
                               "manual-final-unavailable-or-stale";
            }
        }
        if (InterlockedCompareExchange(&final_route_trace_budget, 0, 0) > 0) {
            log_msg("FM5 [final route] TRACE present=%lld resolve=%lld mv_seq=%lld mv_age=%lld native_new=%d mode=%ld source=%s choice=%p scene=%p final=%p final_current=%d writer=%08lx-%08lx-%08lx-%08lx gameplay=%ld cinematic=%ld",
                    now_present, rseq, seq, mv_present_age, native_fresh, override, route_reason,
                    (void *)color_input, (void *)scene_color, (void *)final_color, final_writer_current,
                    fcw.ps[0], fcw.ps[1], fcw.ps[2], fcw.ps[3],
                    InterlockedCompareExchange(&final_route_gameplay_writer_count, 0, 0),
                    InterlockedCompareExchange(&final_route_cinematic_writer_count, 0, 0));
            InterlockedDecrement(&final_route_trace_budget);
        }
    }

    /* Only 2F4S can switch between the gameplay guard scene resource and a proven alternate
       FinalCombine resource. Reset all temporal state exactly once on a real switch. */
    static ID3D12Resource *final_route_prev_2f4s_color_input;
    if (resolve_role_now == ROLE_RESOLVE_2F4S) {
        if (color_input && final_route_prev_2f4s_color_input && color_input != final_route_prev_2f4s_color_input) {
            /* Color history is invalid across source transitions,
               but the physical camera has NOT jumped. Do not destroy the
               previous-camera matrix: capture 034 proves that doing so emits
               0px world MVs while scenery moves 6-16px, for two frames per
               temporary FinalCombine dropout. Keep real self-MV; reset NGX
               and material/reactive color history only. */
            self_hist_valid = 0;
            dlss_reset_history();
            log_msg("FM5 [camera cut] DLAA color route switch %p -> %p family=%s final_route=%d reason=%s resolve=%lld; NGX/reactive reset, camera motion retained",
                    (void *)final_route_prev_2f4s_color_input, (void *)color_input,
                    role_name(resolve_role_now), final_route, route_reason, rseq);
        }
        if (color_input) final_route_prev_2f4s_color_input = color_input;
    } else {
        final_route_prev_2f4s_color_input = NULL;
    }
    LONG route_now = final_route ? 1 : 0;
    if (resolve_role_now == ROLE_RESOLVE_2F4S && InterlockedExchange(&final_route_final, route_now) != route_now) {
        log_msg("FM5 [final route] 2F4S route -> %s reason=%s resolve=%lld color=%p final=%p scene=%p writer=%s current=%d PS=%08lx-%08lx-%08lx-%08lx gameplay=%ld cinematic=%ld",
                route_now ? "CINEMATIC/REPLAY-FINAL" : "[gameplay guard]-GAMEPLAY-SCENE", route_reason,
                rseq, (void *)color_input, (void *)final_color, (void *)scene_color,
                have_fcw ? "KNOWN" : "UNKNOWN", final_writer_current,
                fcw.ps[0], fcw.ps[1], fcw.ps[2], fcw.ps[3],
                InterlockedCompareExchange(&final_route_gameplay_writer_count, 0, 0),
                InterlockedCompareExchange(&final_route_cinematic_writer_count, 0, 0));
    }

    /* V17: GenerateVelocity can disappear for long cockpit stretches. Its t0 depth
       resource then remains allocated but stale, while the full-resolution scene DSV
       continues to update every resolve. Hybrid self-MV must use the same current depth
       that is passed to DLAA; otherwise both reprojection and NGX see old geometry. */
    static LONG hybrid_scene_depth_active;
    static LONG hybrid_depth_fresh_streak;
    static LONG hybrid_depth_source_logged = -1;
    {
        int mv_depth_fresh = mv_depth_tex && mv_present_age >= 0 && mv_present_age <= 2;
        int scene_depth_fresh = scene_depth && depth_present_age >= 0 && depth_present_age <= 2;
        /* opt-in A/B: force the existing gameplay guard handoff into the live-scene
           branch while in RESOLVE-2F4S. The self-MV depth conversion, object
           semantics and DLSS depth source remain identical to the proven
           live-scene fallback; disable after replay tests. This intentionally
           requires a fresh full-resolution scene depth, rather than ever
           reusing stale GenerateVelocity depth. */
        if (resolve_role_now == ROLE_RESOLVE_2F4S &&
            InterlockedCompareExchange(&depth_guard_force_scene, 0, 0))
            mv_depth_fresh = 0;
        LONG active = InterlockedCompareExchange(&hybrid_scene_depth_active, 0, 0);
        if (!active && !mv_depth_fresh && scene_depth_fresh) {
            InterlockedExchange(&hybrid_scene_depth_active, 1);
            InterlockedExchange(&hybrid_depth_fresh_streak, 0);
            active = 1;
            /* deliberately restores the exact gameplay guard/depth gameplay handoff.
               semantic bootstrap is retained only because it permits scenes before the
               first GenerateVelocity pass; once sources hand off, history behavior is
               the known-good 24B behavior. */
            self_mv_history_valid = 0;
            dlss_reset_history();
            log_msg("FM5 [final route/gameplay guard] depth source -> LIVE SCENE DEPTH (GenerateVelocity depth stale mv_age=%lld scene_depth_age=%lld)",
                    mv_present_age, depth_present_age);
        } else if (active) {
            if (mv_depth_fresh) {
                LONG streak = InterlockedIncrement(&hybrid_depth_fresh_streak);
                if (streak >= 8) {
                    InterlockedExchange(&hybrid_scene_depth_active, 0);
                    InterlockedExchange(&hybrid_depth_fresh_streak, 0);
                    active = 0;
                    self_mv_history_valid = 0;
                    dlss_reset_history();
                    log_msg("FM5 [final route/gameplay guard] depth source -> GenerateVelocity t0 (fresh for 8 resolves)");
                }
            } else {
                InterlockedExchange(&hybrid_depth_fresh_streak, 0);
            }
        }
        active = InterlockedCompareExchange(&hybrid_scene_depth_active, 0, 0);
        if (active) {
            if (!scene_depth_fresh) {
                self_mv_history_valid = 0;
                dlss_end_frame(0);
                return;
            }
            depth_input = scene_depth;
        } else {
            if (!mv_depth_fresh) {
                /* At startup there may be no valid fallback yet. Do not feed stale depth. */
                self_mv_history_valid = 0;
                dlss_end_frame(0);
                return;
            }
            depth_input = mv_depth_tex;
        }
        LONG src = active ? 1 : 0;
        if (InterlockedExchange(&hybrid_depth_source_logged, src) != src) {
            log_msg("FM5 [depth] hybrid depth active=%s resource=%p mv_age=%lld scene_depth_age=%lld converted_to_standard_z=%d",
                    src ? "SCENE" : "GENERATEVELOCITY", (void *)depth_input,
                    mv_present_age, depth_present_age, src ? 1 : 0);
        }
    }

    ListState saved = *s;
    LONG color_state = color_input == scene_color ? scene_color_state :
        (LONG)(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    LONG depth_state = depth_input == scene_depth ? scene_depth_state : mv_depth_state;
    /* The depth sent to NGX is always standard D3D Z (near smaller, far larger).
       Raw scene depth is reverse-Z and is converted by build_self_mv. */
    int depth_inverted = 0;
    AcquireSRWLockExclusive(&mv_lock);

    LONG64 dispatch = InterlockedIncrement64(&dispatch_seq);
    if (dispatch <= 12 || (dispatch % 300) == 0) {
        log_msg("FM5 DLAA attempt=%lld phase=pre-final present=%lld resolve_seq=%lld mv_seq=%lld resolve_age=%lld mv_age=%lld depth_age=%lld event_gap=%lld color_state=0x%lx depth_state=0x%lx mv=%ux%u native_mv=%ux%u native_state=0x%lx fallback=%d depth_inverted=%d jitter_mode=%d jitter_coverage=%ld mv_mode=%d input_mode=%d color=%p depth=%p depth_src=%s final_candidates=%u mv_jittered=%d preset=%s(%d)",
                dispatch, now_present, rseq, seq, resolve_present_age, mv_present_age,
                depth_present_age, mv_event_age, color_state, depth_state, mv_w, mv_h,
                native_mv_w, native_mv_h, InterlockedCompareExchange(&native_mv_state, 0, 0), 0,
                depth_inverted, 0, InterlockedCompareExchange(&jitter_coverage_mode, 0, 0),
                4, 0, (void *)color_input, (void *)depth_input,
                depth_input == scene_depth ? "SCENE" : "MV-T0", final_color_candidates,
                0, dlss_preset_name(), dlss_preset_value());
    }

    ID3D12Resource *motion_input = mv_tex;
    ID3D12Resource *dlss_depth_input = depth_input;
    D3D12_RESOURCE_STATES dlss_depth_state = (D3D12_RESOURCE_STATES)depth_state;
    {
        ID3D12Resource *self_motion = NULL; ID3D12Resource *self_reactive = NULL;
        ID3D12Resource *self_depth_copy = NULL; self_last_reactive = NULL;
        LONG64 self_depth_id = (depth_input == scene_depth) ? rseq : seq;
        int self_depth_flip = (depth_input == scene_depth) ? 1 : 0;
        /* Keep semantic/object reconstruction on the same stable side of the
           hysteresis as depth. This prevents replay/photo cars from alternating
           between FM5's intermittent table and the live root23 transforms.
           seq==0 is the front-end/bootstrap case where GenerateVelocity has never run. */
        int semantic_stale = InterlockedCompareExchange(&hybrid_scene_depth_active, 0, 0) ||
                             seq == 0 || mv_present_age < 0;
        {
            /* Shake diagnostic: a flip between the native object table and the synthesized one changes every
               opponent's motion vectors for that frame. */
            static int last_stale = -1; static LONG64 flips;
            if (last_stale >= 0 && semantic_stale != last_stale) {
                LONG64 f = ++flips;
                if (f <= 20 || (f % 100) == 0)
                    log_msg("FM5 [object mv] object table source %s at resolve=%lld (flips=%lld)",
                            semantic_stale ? "-> SYNTHESIZED (stale)" : "-> NATIVE", rseq, f);
            }
            last_stale = semantic_stale;
        }
        if (build_self_mv(cl, s, color_input, depth_input, (D3D12_RESOURCE_STATES)depth_state,
                          rseq, self_depth_id, self_depth_flip, semantic_stale,
                          &self_motion, &self_reactive, &self_depth_copy) && self_motion) {
            motion_input = self_motion; self_last_reactive = self_reactive;
            if (depth_input == scene_depth && self_depth_copy) {
                dlss_depth_input = self_depth_copy;
                dlss_depth_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                /* FM5: unflipped reverse-Z depth copy (see fm5_projection_reverse_z) */
                if (InterlockedCompareExchange(&fm5_proj_reverse_z, 0, 0)) depth_inverted = 1;
            }
        } else {
            self_mv_history_valid = 0;
            static LONG warned_self_skip;
            if (!InterlockedExchange(&warned_self_skip, 1))
                log_msg("FM5 HYBRID SELF-MV unavailable at FinalCombine; DLAA skipped rather than using the native velocity texture");
            ReleaseSRWLockExclusive(&mv_lock);
            dlss_end_frame(0);
            return;
        }
    }
    InterlockedExchange64(&valid_depth_seq,
        (dlss_depth_input==self_depth_copy_tex && depth_input==scene_depth &&
         self_depth_copy_tex && self_last_color_id==rseq) ? rseq : -1);
    /* Build independent world scene/velocity/depth, leaving original color untouched.
       If any identity/PSO validation fails, original DLAA runs unchanged. */
    int g12mode=cockpit_rear_mode();
    int world_live=world_prepare(cl,s,color_input,motion_input,dlss_depth_input,rseq);
    LONG world_eval_mode=world_live?InterlockedCompareExchange(&world_mode,0,0):0;
    dlss_housing_reset();
    dlss_frame_jitter(&mirror_frame_jx,&mirror_frame_jy);
    int car_res=0;
    /* Car pass: gameplay only. Menus, ForzaVista (4F8S resolve family), pre-/post-race intros and replays (cinematic
       final route, or a final-view camera) keep the normal DLAA path. */
    int gameplay_now=InterlockedCompareExchange(&active_resolve_role,0,0)==ROLE_RESOLVE_2F4S &&
        !self_final_view_camera_active &&
        (InterlockedCompareExchange(&final_route_final,0,0)==0||(InterlockedCompareExchange(&car_scope,0,0)&2));
    {
        static LONG last_gate=-1;
        LONG gate=gameplay_now&&view_chase()&&car_pass_wanted();
        if(gate!=last_gate){
            last_gate=gate;
            log_msg("FM5 [car pass] GATE %s scope=%ld (role=%ld final_cam=%d cinematic_route=%ld view=%s preset=%s)",gate?"OPEN":"CLOSED",(long)InterlockedCompareExchange(&car_scope,0,0),
                (long)InterlockedCompareExchange(&active_resolve_role,0,0),self_final_view_camera_active,
                (long)InterlockedCompareExchange(&final_route_final,0,0),view_name(view_current()),dlss_preset_name());
        }
    }
    if(gameplay_now&&view_chase()&&car_pass_wanted())
        car_res=car_pass_run(cl,s,world_live?world_color:color_input,
            world_live?D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE:(D3D12_RESOURCE_STATES)color_state,
            world_live,self_hist_index^1u,depth_inverted);
    int ok = car_res ? (car_res>0) : dlss_run(cl, world_live ? world_color : color_input,
                      world_live ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : (D3D12_RESOURCE_STATES)color_state,
                      world_live ? world_depth : dlss_depth_input,
                      world_live ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : dlss_depth_state,
                      world_live ? world_motion : motion_input,
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                      NULL,
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                      NULL, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      NULL, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, depth_inverted);
    /* NGX's output remains in a private texture until evaluation succeeded. */
    if(world_live&&ok)
        world_copy_to_scene(cl,color_input,(D3D12_RESOURCE_STATES)color_state);
    if(world_live){
        if(ok&&world_eval_mode>=3){
            /* Maskless committed controls avoid all post-commit mirror restores.
               Default non-experimental modes retain the original mirror restore path. */
            ID3D12Resource *raw=self_hist_color[self_hist_index^1u];
            UINT rawidx=self_hist_index^1u;
            int restored=g12mode?1:
                mirror_restore(cl,s,color_input,(D3D12_RESOURCE_STATES)color_state,rawidx,rseq);
            /* Cockpit: the mirror glass went through the 4K world DLAA with camera motion vectors, but the
               reflection moves differently, so it blurs in motion. Put the raw (rear-NGX-resolved, un-jittered)
               glass back over the DLAA output. F6 0 = off (old behaviour). */
            if(g12mode&&InterlockedCompareExchange(&mirror_unjit,0,0)&&
               InterlockedCompareExchange64(&mirror_mask_hint,0,0)==rseq){
                fringe_restore(cl,s,color_input,(D3D12_RESOURCE_STATES)color_state,rawidx);
            }
            if(!(raw&&restored)){
                world_recover_native(cl,color_input,(D3D12_RESOURCE_STATES)color_state,raw);
                dlss_reset_history();
            }
            if(g12mode){
                static volatile LONG64 cockpit_eval_frames[199];
                LONG64 n=InterlockedIncrement64(&cockpit_eval_frames[g12mode]);
                if(n<=8||(n%180)==0){
                    log_msg("FM5 [compare] COMPARE n=%lld rs=%lld mode=%d ngx=%d color_seq=%lld mask_seq=%lld tag_seq=%lld private_mv=%p private_depth=%p raw=%p raw_fresh=%d onepass=%d",
                        n,rseq,g12mode,ok,self_last_color_id,
                        InterlockedCompareExchange64(&mirror_mask_hint,0,0),
                        InterlockedCompareExchange64(&tag_mask_hint,0,0),
                        (void*)world_motion,(void*)world_depth,(void*)raw,
                        self_last_color_id==rseq,0);
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&mv_lock);
    if (color_input == scene_color) InterlockedExchange(&scene_color_state, color_state);
    if (depth_input == scene_depth) InterlockedExchange(&scene_depth_state, depth_state);
    else InterlockedExchange(&mv_depth_state, depth_state);
    *s = saved;
    restore_after_dlss(cl, s);
    dlss_end_frame(ok ? 1 : 0);
}

/* Preserve the exact native projected-shadow shader and blend state,
   but replay its draw onto the already-DLAA-resolved world color. No PSO edits,
   no shadow opacity reduction, no changes to the NGX motion-vector field.
   The mechanism matches the existing tested deferred-UI replay approach.
   Store game state only; the command list's real original methods do the draw.
   If no safe replay queue exists, allow the native draw instead. */
#define SHADOW_MAX 32 /* retain more same-frame native decals before fallback */
typedef struct ShadowDraw {
    ListState state;
    UINT count, instances, start_index, start_instance;
    INT base_vertex;
    D3D12_RESOURCE_STATES dsv_state;
    ID3D12Resource *dsv_res;
} ShadowDraw;
static ShadowDraw shadow_draws[SHADOW_MAX];
static UINT shadow_count;
static LONG64 shadow_resolve = -1;
static SRWLOCK shadow_lock = SRWLOCK_INIT;
static volatile LONG64 shadow_queued, shadow_replayed;
static volatile LONG64 shadow_fallback, shadow_dropped;
static volatile LONG64 shadow_fallback_other_depth, shadow_fallback_full, shadow_fallback_not_ready;

/* Car shadow in the car pass (every preset that uses the car pass, i.e. all except M/L; chase view).
   In gameplay the projected car shadow is drawn natively into the scene colour (the deferral above is gated off),
   so it went through the WORLD feature while the car went through the CAR feature, leaving a contrasty seam
   between the car and its shadow. Right after each native shadow draw the same draw is repeated into two private
   targets, one cleared white and one cleared black; any pixel the shadow darkens differs from 1 (white) or 0
   (black), which gives a shadow mask whatever the blend mode. The car pass then sends the shadow to the car feature
   too, and the composite crossfades by shadow strength, so the transparent border of the shadow decal stays in the
   world feature and never forms an edge. The world input is unchanged (real road and shadow). If the deferred
   route is ever active, or the shadow PSO writes stencil, nothing is captured and the release behaviour applies. */
#define CS_BLEND_LO 0.10f /* shadow strength where the car feature starts to show */
#define CS_BLEND_HI 0.70f /* ... and where it fully replaces the world feature */
static ID3D12Resource *cs_tex[2];          /* [0] shadow drawn on white, [1] shadow drawn on black */
static ID3D12DescriptorHeap *cs_rtv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE cs_rtv[2];
static volatile LONG64 cs_cap_rs=-1;       /* resolve the captured shadows belong to */
static volatile LONG64 cs_cap_count, cs_cap_skip_stencil;
static _Thread_local int cs_native_pending; /* set by shadow_skip_draw when it lets a shadow draw go native */

/* Defer shadows only during active preset-K gameplay; all other scenes use native draws. */
/* Self-healing guard: if deferred shadows are ever LOST (queued but not replayed in their own resolve, e.g. in
   pre-race intros that take a different route), fall back to native shadows for a growing back-off period, then
   try again. This replaces the old "learned gameplay producer" requirement, which never triggered any more. */
static volatile LONG64 shadow_block_until=-1;
static LONG64 shadow_backoff=600;
static void shadow_note_loss(const char *where){
    LONG64 now=InterlockedCompareExchange64(&present_count,0,0);
    InterlockedExchange64(&shadow_block_until,now+shadow_backoff);
    log_msg("FM5 [shadow] DEFERRED SHADOWS LOST (%s): native shadows for %lld presents",where,(long long)shadow_backoff);
    if(shadow_backoff<7200)shadow_backoff*=2;
}
static int shadow_race_allowed(void) {
    LONG64 now=InterlockedCompareExchange64(&present_count,0,0);
    LONG64 last=InterlockedCompareExchange64(&mv_last_present,0,0);
    LONG64 age=(last>=0 && now>=last)?now-last:-1;
    if(InterlockedCompareExchange64(&present_count,0,0)<InterlockedCompareExchange64(&shadow_block_until,0,0)) return 0;
    if(!dlss_enabled() || dlss_m_policy() ||
       InterlockedCompareExchange(&view_gameplay_enabled,0,0)==0 ||
       InterlockedCompareExchange(&active_resolve_role,0,0)!=ROLE_RESOLVE_2F4S ||
       self_final_view_camera_active ||
       InterlockedCompareExchange(&final_route_final,0,0)!=0)
        return 0;
    /* A learned gameplay colour producer is no longer required: in current sessions it is never learned (the final
       colour writer is not current-frame), which kept shadows permanently native. Gameplay view, the 2F4S
       resolve role and a non-cinematic final route are enough. */
    /* Native GenerateVelocity can disappear for long cockpit stretches. A
       bounded grace period protects that known case, but post-race images
       eventually return to their unmodified native shadow path. */
    return age>=0 && age<=1200;
}

static int shadow_queue(const ListState *s, UINT count, UINT instances,
                             UINT start_index, INT base_vertex, UINT start_instance) {
    if (!s || !scene_color || !dlss_enabled() ||
        !InterlockedCompareExchange(&scene_color_rtv_valid,0,0) ||
        !s->has_dsv || !s->stencil_ref_valid || s->stencil_ref != 128) {
        InterlockedIncrement64(&shadow_fallback_not_ready);
        return 0;
    }
    /* No saved command state may cross a resolve family or camera boundary. */
    const ViewEntry *dv=view_find(s->dsv.ptr);
    if (!dv || !dv->resource || dv->width!=(UINT)InterlockedCompareExchange(&scan_swap_w,0,0) ||
        dv->height!=(UINT)InterlockedCompareExchange(&scan_swap_h,0,0) ||
        dv->resource!=scene_depth) {
        InterlockedIncrement64(&shadow_fallback_other_depth);
        return 0;
    }
    LONG64 want=InterlockedCompareExchange64(&resolve_seq,0,0)+1;
    int queued=0;
    AcquireSRWLockExclusive(&shadow_lock);
    if(shadow_resolve!=want){
        if(shadow_count){InterlockedExchange64(&shadow_dropped,
                              InterlockedCompareExchange64(&shadow_dropped,0,0)+(LONG64)shadow_count);
            shadow_note_loss("queued batch never replayed");}
        shadow_resolve=want;
        shadow_count=0;
    }
    if(shadow_count<SHADOW_MAX){
        ShadowDraw *d=&shadow_draws[shadow_count++];
        d->state=*s;
        d->count=count;d->instances=instances;
        d->start_index=start_index;d->base_vertex=base_vertex;
        d->start_instance=start_instance;
        d->dsv_state=(D3D12_RESOURCE_STATES)InterlockedCompareExchange(&scene_depth_state,0,0);
        d->dsv_res=dv->resource;
        d->state.dsv=replay_dsv_copy(s->dsv);
        queued=1;
    }
    ReleaseSRWLockExclusive(&shadow_lock);
    if(!queued)InterlockedIncrement64(&shadow_fallback_full);
    if(queued){
        LONG64 q=InterlockedIncrement64(&shadow_queued);
        if(q<=3||(q%300)==0)log_msg("FM5 [shadow] SHADOW QUEUED n=%lld for_resolve=%lld pso=%p dsv=%p",
                                  q,want,(void*)s->pso,(void*)dv->resource);
    }
    return queued;
}

static void shadow_replay(ID3D12GraphicsCommandList *cl,const ListState *final_state){
    if(!cl||!final_state)return;
    ShadowDraw local[SHADOW_MAX];
    UINT count=0;int stale_loss=0;
    LONG64 rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    AcquireSRWLockExclusive(&shadow_lock);
    if(shadow_resolve==rs&&shadow_count){
        count=shadow_count;
        memcpy(local,shadow_draws,count*sizeof(local[0]));
        shadow_count=0;shadow_resolve=-1;
    }else if(shadow_resolve>=0&&shadow_resolve<rs){
        if(shadow_count)stale_loss=1;
        shadow_count=0;shadow_resolve=-1;
    }
    ReleaseSRWLockExclusive(&shadow_lock);
    if(stale_loss)shadow_note_loss("stale batch at FinalCombine");
    if(!count)return;
    if(!scene_color||!InterlockedCompareExchange(&scene_color_rtv_valid,0,0)){
        InterlockedExchange64(&shadow_dropped,
            InterlockedCompareExchange64(&shadow_dropped,0,0)+(LONG64)count);
        log_msg("FM5 [shadow] SHADOW REPLAY dropped=%u: no scene color RTV",count);
        return;
    }
    D3D12_RESOURCE_STATES color_before=(D3D12_RESOURCE_STATES)InterlockedCompareExchange(&scene_color_state,0,0);
    D3D12_RESOURCE_STATES depth_before=(D3D12_RESOURCE_STATES)InterlockedCompareExchange(&scene_depth_state,0,0);
    D3D12_RESOURCE_STATES depth_now=depth_before;
    if(color_before!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene_color,color_before,D3D12_RESOURCE_STATE_RENDER_TARGET);
    for(UINT i=0;i<count;++i){
        ShadowDraw *d=&local[i];
        if(!d->state.has_dsv||d->dsv_res!=scene_depth){
            InterlockedIncrement64(&shadow_dropped);continue;
        }
        if(depth_now!=d->dsv_state){
            transition(cl,scene_depth,depth_now,d->dsv_state);
            depth_now=d->dsv_state;
        }
        restore_game_graphics_bindings_only(cl,&d->state);
        if(d->state.num_vp)real_RSSetViewports(cl,d->state.num_vp,d->state.vp);
        if(d->state.num_sc)real_RSSetScissorRects(cl,d->state.num_sc,d->state.sc);
        real_OMSetStencilRef(cl,d->state.stencil_ref);
        real_OMSetRenderTargets(cl,1,&scene_color_rtv_handle,FALSE,&d->state.dsv);
        real_DrawIndexedInstanced(cl,d->count,d->instances,d->start_index,d->base_vertex,d->start_instance);
        LONG64 n=InterlockedIncrement64(&shadow_replayed);
        if(n<=3||(n%300)==0)
            log_msg("FM5 [shadow] SHADOW REPLAYED n=%lld resolve=%lld native_shader=1 post_DLAA=1",n,rs);
    }
    if(scene_depth&&depth_now!=depth_before)
        transition(cl,scene_depth,depth_now,depth_before);
    if(color_before!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene_color,D3D12_RESOURCE_STATE_RENDER_TARGET,color_before);
    InterlockedExchange(&scene_color_state,(LONG)color_before);
    InterlockedExchange(&scene_depth_state,(LONG)depth_before);
    restore_game_graphics_state(cl,final_state);
    if(final_state->stencil_ref_valid)real_OMSetStencilRef(cl,final_state->stencil_ref);
}

/* Car shadow capture (see cs_tex). A repeated draw would be stencil-rejected if the shadow PSO wrote stencil. */
static int cs_stencil_untouched(ID3D12PipelineState *pso){
    ScanPsoMapEntry *m=scan_find_pso(pso);
    if(!m)return 0;
    if(!m->stencil_enable||m->stencil_write_mask==0)return 1;
    const UINT K=(UINT)D3D12_STENCIL_OP_KEEP;
    return m->front_stencil_pass==K&&m->front_stencil_fail==K&&m->front_stencil_depth_fail==K&&
           m->back_stencil_pass==K&&m->back_stencil_fail==K&&m->back_stencil_depth_fail==K;
}
/* Called right after the game's own shadow draw, with the command list still holding the game's state for that
   draw (PSO, root bindings, IA, viewport, stencil ref). Only the render target is swapped, then restored. */
static void car_shadow_capture(ID3D12GraphicsCommandList *cl,const ListState *s,UINT count,UINT instances,
                               UINT start_index,INT base_vertex,UINT start_instance){
    if(!cl||!s||!cs_tex[0]||!cs_tex[1]||!dlss_enabled()||!car_pass_wanted()||!view_chase())return;
    if(!cs_stencil_untouched(s->pso)){
        LONG64 n=InterlockedIncrement64(&cs_cap_skip_stencil);
        if(n<=3||(n%600)==0)log_msg("FM5 [car shadow] CAPTURE SKIP n=%lld: shadow PSO writes stencil",n);
        return;
    }
    LONG64 want=InterlockedCompareExchange64(&resolve_seq,0,0)+1; /* same convention as shadow_queue */
    int fresh=InterlockedExchange64(&cs_cap_rs,want)!=want;
    for(UINT t=0;t<2;++t)transition(cl,cs_tex[t],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    if(fresh){
        static const float white[4]={1,1,1,1},black[4]={0,0,0,0};
        cl->lpVtbl->ClearRenderTargetView(cl,cs_rtv[0],white,0,NULL);
        cl->lpVtbl->ClearRenderTargetView(cl,cs_rtv[1],black,0,NULL);
    }
    for(UINT t=0;t<2;++t){
        real_OMSetRenderTargets(cl,1,&cs_rtv[t],FALSE,s->has_dsv?&s->dsv:NULL);
        real_DrawIndexedInstanced(cl,count,instances,start_index,base_vertex,start_instance);
    }
    for(UINT t=0;t<2;++t)transition(cl,cs_tex[t],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    real_OMSetRenderTargets(cl,s->num_rtv,s->num_rtv?s->rtv:NULL,s->rtv_single,s->has_dsv?&s->dsv:NULL);
    LONG64 n=InterlockedIncrement64(&cs_cap_count);
    if(n<=3||(n%3000)==0)log_msg("FM5 [car shadow] CAPTURE n=%lld for_resolve=%lld fresh=%d",n,want,fresh);
}

/* ---------------------------------------------------------------- mirror/reflection source provenance
   Passive and bounded (no extra D3D12 draw, barrier, or texture modification).
   A rear-view mirror may contain an independently rendered RTT or a sampled
   cubemap/material. Neither can be identified correctly from a screen-space
   road rectangle. We observe both the offscreen RTV producers and sampled
   SRVs on the actual class-1 car geometry while 2F4S gameplay is fresh.
   A candidate is NOT automatically a mirror. Deliberately do not skip it.
   Files are under fm5_mirror_trace; auto completes after 900 scene resolves.
*/

typedef struct MaskMaterial {
    ID3D12PipelineState *pso;
    LONG sample_mask;
    LONG64 first_resolve;
    UINT64 draws;
} MaskMaterial;
typedef struct MaskProducer {
    ID3D12Resource *res;
    ID3D12PipelineState *pso;
    LONG64 last_resolve;
    LONG64 last_present;
    UINT w, h;
    UINT64 draws;
} MaskProducer;

      

/* Mirror trace IDs (exact material PS+VS pairs). */

 
 

/* exact mirror-mask rasterization at the ORIGINAL draw site.
   Never defer or skip opaque geometry. Preserve the original VS/root/IA and
   draw to a private R8 RT against the just-updated scene depth (EQUAL, no writes).
   Tests T34 (mirror picture) and LARGE-Q1 members T16/T40 (housing candidates).
   Every experimental mode defaults OFF; shadow DEFER is independent. */
typedef struct {
    ID3D12PipelineState *original, *variant, *depth_variant, *housing_quarter_variant;
    UINT trace;
} MaskPso;
#define MIRROR_MASK_MAX_PSO 128
static MaskPso mirror_mask_psos[MIRROR_MASK_MAX_PSO];
static SRWLOCK mirror_mask_pso_lock=SRWLOCK_INIT;
static volatile LONG mirror_mask_pso_count;
/* current-frame 4x subpixel housing coverage, NOT DLAA history. */
static ID3D12Resource *housing_house_native,*housing_house_coverage;
static ID3D12DescriptorHeap *housing_mask_rtvs,*housing_srv_heaps[2];
static D3D12_CPU_DESCRIPTOR_HANDLE housing_native_rtv,housing_coverage_rtv;
static ID3D12RootSignature *housing_restore_rs;
static ID3D12PipelineState *housing_restore_pso;
static volatile LONG housing_failed;
static volatile LONG64 housing_mask_seq=-1,housing_native_draws,housing_supersample_draws,housing_restore_count;
static UINT housing_w,housing_h,housing_srv_inc;
static BYTE *housing_quarter_ps;
static SIZE_T housing_quarter_ps_len;
static int housing_alloc_masks(UINT w,UINT h);
static void housing_rasterize(ID3D12GraphicsCommandList *cl,const ListState *s,
                           ID3D12PipelineState *ordinary,ID3D12PipelineState *quarter,
                           UINT count,UINT inst,UINT start,INT base,UINT startinst,UINT w,UINT h);
static int housing_restore(ID3D12GraphicsCommandList *cl,const ListState *s,
                        ID3D12Resource *scene,D3D12_RESOURCE_STATES state,UINT rawidx,LONG64 seq);
static int housing_is_mirror_draw(const ListState *s){
    if(!s||!s->pso||!s->has_dsv||!s->num_rtv||
       !s->stencil_ref_valid||s->stencil_ref!=1||
       InterlockedCompareExchange(&active_resolve_role,0,0)!=ROLE_RESOLVE_2F4S||
       !InterlockedCompareExchange(&final_route_native_fresh_2f4s,0,0)||
       self_final_view_camera_active)return 0;
    const ViewEntry *rt=view_find(s->rtv[0].ptr);
    LONG w=InterlockedCompareExchange(&scan_swap_w,0,0);
    LONG h=InterlockedCompareExchange(&scan_swap_h,0,0);
    if(!rt||w<=0||h<=0||rt->width!=(UINT)w||rt->height!=(UINT)h||
       rt->format!=DXGI_FORMAT_R11G11B10_FLOAT)return 0;
    int yes=0;
    AcquireSRWLockShared(&mirror_mask_pso_lock);
    LONG n=InterlockedCompareExchange(&mirror_mask_pso_count,0,0);
    for(LONG i=0;i<n;++i){
        if(mirror_mask_psos[i].original==s->pso){
            yes=mirror_mask_psos[i].trace==16||mirror_mask_psos[i].trace==34;
            break;
        }
    }
    ReleaseSRWLockShared(&mirror_mask_pso_lock);
    return yes;
}
static int housing_quarter_shader(void){
    if(housing_quarter_ps)return 1;
    HMODULE h=LoadLibraryW(L"d3dcompiler_47.dll");
    PfnD3DCompile comp=NULL;
    if(h)*(FARPROC*)&comp=GetProcAddress(h,"D3DCompile");
    if(!comp){if(h)FreeLibrary(h);return 0;}
    static const char shader[]="float4 main():SV_TARGET{return float4(0.25,0.25,0.25,0.25);}";
    ID3DBlob *b=NULL,*e=NULL;
    HRESULT hr=comp(shader,sizeof(shader)-1,"housing_quarter",NULL,NULL,"main","ps_5_1",
                    D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&b,&e);
    if(SUCCEEDED(hr)&&b){
       SIZE_T z=b->lpVtbl->GetBufferSize(b);
       BYTE *v=(BYTE*)malloc(z);
       if(v){memcpy(v,b->lpVtbl->GetBufferPointer(b),z);housing_quarter_ps=v;housing_quarter_ps_len=z;}
    }
    if(e)e->lpVtbl->Release(e);
    if(b)b->lpVtbl->Release(b);
    if(h)FreeLibrary(h);
    return housing_quarter_ps!=NULL;
}

static BYTE *mirror_mask_ps_bytecode;
static SIZE_T mirror_mask_ps_size;
/* independent hardware D32 mirror depth. Proven R8 coverage stays as-is.
   Native mirror draws and native depth are never modified by this experiment. */
static volatile LONG tag_mask_texture_failed,tag_mask_pso_count;
static ID3D12Resource *tag_mask_tex; /* R32_TYPELESS, D32_FLOAT DSV / R32_FLOAT SRV */
static ID3D12DescriptorHeap *tag_mask_dsv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE tag_mask_dsv;
/* tag_mask_hint declared above the DLAA dispatcher. */
static volatile LONG mirror_mask_ps_failed;
static volatile LONG mirror_mask_target_failed;
static ID3D12Resource *mirror_mask_tex;
static ID3D12DescriptorHeap *mirror_mask_rtv_heap,*mirror_mask_comp_srv_heap;
static UINT mirror_mask_w,mirror_mask_h,mirror_mask_srv_inc;
static D3D12_CPU_DESCRIPTOR_HANDLE mirror_mask_rtv,mirror_mask_comp_rtv;
/* mirror_mask_hint declared above the DLAA dispatcher. */
static volatile LONG64 mirror_mask_draws;
/* source-verified T34 coverage recovery in non-chase views only.
   GenerateVelocity need not run each 2F4S frame. The mirror color and
   depth are still the actual current native geometry, never stale masks. */
static volatile LONG64 rear_recovered_t34_draws, rear_recovered_world_frames;
static volatile LONG64 rear_cockpit_mask_misses, rear_consumer_probes;
/* cockpit-only isolation experiments. Non-cockpit paths stay identical. */
static int cockpit_rear_mode(void){
    LONG m=InterlockedCompareExchange(&rear_mode,0,0);
    int selected = (m==178 || m==208);
    return (selected && view_current()==2 && dlss_enabled()) ? (int)m : 0;
}
static ID3D12Resource *rear_native_resource(void); /* in rear_mirror.inc */
static int rear_mask_recovery(void){
    LONG view=InterlockedCompareExchange(&view_active,0,0);
    return view>=2 && view<=3 && dlss_enabled() &&
           InterlockedCompareExchange(&view_gameplay_enabled,0,0)!=0 &&
           InterlockedCompareExchange(&active_resolve_role,0,0)==ROLE_RESOLVE_2F4S &&
           !self_final_view_camera_active;
}

static ID3D12RootSignature *mirror_mask_comp_rs;
static ID3D12PipelineState *mirror_mask_comp_pso;
static volatile LONG mirror_mask_comp_failed;
 
static int mirror_mask_selected(UINT tr,LONG sel){
    if(sel==0)return tr==34;
    if(sel==1)return tr==16;
    if(sel==2)return tr==40;
    if(sel==3)return tr==16||tr==40;
    if(sel==5)return tr==34||tr==16;
    return tr==34||tr==16||tr==40;
}
/* separate, explicitly opt-in T16 housing temporal AA. T34 is NOT
   reprojected using the vehicle camera: a separately rendered reflection must
   eventually have its own camera and velocity history. */

static int mirror_mask_compile_ps(void){
    if(mirror_mask_ps_bytecode)return 1;
    if(InterlockedCompareExchange(&mirror_mask_ps_failed,0,0))return 0;
    HMODULE h=LoadLibraryW(L"d3dcompiler_47.dll");
    PfnD3DCompile f=NULL;
    if(h)*(FARPROC*)&f=GetProcAddress(h,"D3DCompile");
    if(!f){InterlockedExchange(&mirror_mask_ps_failed,1);log_msg("FM5 [mirror mask] mask compiler missing");return 0;}
    /* Restore exact mask heap coverage PS: DXGI_FORMAT_R8_UNORM verified on Azimuth. */
    static const char code[]="float4 main():SV_TARGET{return float4(1,1,1,1);}";
    ID3DBlob *blob=NULL,*err=NULL;
    HRESULT hr=f(code,sizeof(code)-1,"mirror_mask_ps",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob,&err);
    if(SUCCEEDED(hr)&&blob){
        SIZE_T n=blob->lpVtbl->GetBufferSize(blob);
        BYTE *copy=(BYTE*)malloc(n);
        if(copy){memcpy(copy,blob->lpVtbl->GetBufferPointer(blob),n);mirror_mask_ps_bytecode=copy;mirror_mask_ps_size=n;}
    }
    if(!mirror_mask_ps_bytecode){
        InterlockedExchange(&mirror_mask_ps_failed,1);
        log_msg("FM5 [mirror mask] mask PS compile FAILED hr=0x%08lx %.180s",(unsigned long)hr,
            err?(const char*)err->lpVtbl->GetBufferPointer(err):"no diagnostics");
    }
    if(err)err->lpVtbl->Release(err);
    if(blob)blob->lpVtbl->Release(blob);
    FreeLibrary(h);
    return mirror_mask_ps_bytecode!=NULL;
}
/* No SV_POSITION pixel-shader tag is necessary. Hardware raster depth will be
   stored in a separate D32 surface using the original VS and proven R8 PS. */
static void mirror_mask_record_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d,ID3D12PipelineState *original){
    if(!d||!original||!d->PS.pShaderBytecode||!d->VS.pShaderBytecode||
       d->PS.BytecodeLength<20||d->VS.BytecodeLength<20||
       memcmp(d->PS.pShaderBytecode,"DXBC",4)||memcmp(d->VS.pShaderBytecode,"DXBC",4))return;
    DWORD ph[4],vh[4];
    memcpy(ph,(const BYTE*)d->PS.pShaderBytecode+4,16);
    memcpy(vh,(const BYTE*)d->VS.pShaderBytecode+4,16);
    UINT trace=UINT_MAX;
    if(ph[0]==0x954cb526U&&ph[1]==0xce4ae4b2U&&vh[0]==0x0de42121U&&vh[1]==0xfea9c7ddU)trace=34;
    if(ph[0]==0x419a39cdU&&ph[1]==0x54058e6eU&&vh[0]==0xfc67f198U&&vh[1]==0x6c8032f7U)trace=16;
    /* FM5 rear-view mirrors (found with the shader picker): PS 6ab8cfec, VS 037f3ae7. Same material draws the panorama and the 4K mirrors. */
    if(ph[0]==0x6ab8cfecU&&ph[1]==0x41e3552cU&&vh[0]==0x037f3ae7U&&vh[1]==0x9a1dc752U)trace=34;
    if(ph[0]==0xbcc0612bU&&ph[1]==0xcfe96495U&&vh[0]==0x1749e88eU&&vh[1]==0x0461f908U)trace=40;
    if(trace==UINT_MAX||!g_device)return;
    if(d->SampleDesc.Count!=1||d->NumRenderTargets!=1||
       d->RTVFormats[0]!=DXGI_FORMAT_R11G11B10_FLOAT||!d->DepthStencilState.DepthEnable||
       d->DSVFormat==DXGI_FORMAT_UNKNOWN||!mirror_mask_compile_ps()){
        log_msg("FM5 [mirror mask] PSO ineligible trace=%u samples=%u rts=%u fmt=%u depth=%d dsv=%u",trace,
            d->SampleDesc.Count,d->NumRenderTargets,(unsigned)d->RTVFormats[0],
            d->DepthStencilState.DepthEnable,(unsigned)d->DSVFormat);
        return;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC m=*d;
    m.PS.pShaderBytecode=mirror_mask_ps_bytecode;
    m.PS.BytecodeLength=mirror_mask_ps_size;
    m.NumRenderTargets=1;
    for(UINT i=0;i<8;++i)m.RTVFormats[i]=DXGI_FORMAT_UNKNOWN;
    m.RTVFormats[0]=DXGI_FORMAT_R8_UNORM;
    memset(&m.BlendState,0,sizeof(m.BlendState));
    m.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    m.DepthStencilState.DepthEnable=TRUE;
    m.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;
    /* Depth is already written by the native draw. For depth-read-only materials,
       preserve their native comparison because EQUAL could mark nothing. */
    m.DepthStencilState.DepthFunc=(d->DepthStencilState.DepthWriteMask==D3D12_DEPTH_WRITE_MASK_ZERO)?
        d->DepthStencilState.DepthFunc:D3D12_COMPARISON_FUNC_EQUAL;
    m.DepthStencilState.StencilWriteMask=0;
    m.DepthStencilState.FrontFace.StencilFailOp=D3D12_STENCIL_OP_KEEP;
    m.DepthStencilState.FrontFace.StencilDepthFailOp=D3D12_STENCIL_OP_KEEP;
    m.DepthStencilState.FrontFace.StencilPassOp=D3D12_STENCIL_OP_KEEP;
    m.DepthStencilState.BackFace.StencilFailOp=D3D12_STENCIL_OP_KEEP;
    m.DepthStencilState.BackFace.StencilDepthFailOp=D3D12_STENCIL_OP_KEEP;
    m.DepthStencilState.BackFace.StencilPassOp=D3D12_STENCIL_OP_KEEP;
    m.CachedPSO.pCachedBlob=NULL;
    m.CachedPSO.CachedBlobSizeInBytes=0;
    ID3D12PipelineState *variant=NULL;
    HRESULT hr=real_CreateGraphicsPipelineState(g_device,&m,&IID_ID3D12PipelineState,(void**)&variant);
    if(FAILED(hr)||!variant){
        log_msg("FM5 [mirror mask] MASK PSO FAIL trace=%u hr=0x%08lx",trace,(unsigned long)hr);
        return;
    }
    /* hardware mirror-depth PSO: rasterize the SAME native geometry into
       a private D32 target. Color writes reuse the proven R8 PS/RT; the device
       writes SV_Position.z into depth without custom pixel-shader inputs.
       No scene depth/stencil writes, no post-NGX opaque replay. */
    ID3D12PipelineState *tag_variant=NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC tm=m;
    tm.DSVFormat=DXGI_FORMAT_D32_FLOAT;
    tm.DepthStencilState.StencilEnable=FALSE;
    tm.DepthStencilState.DepthEnable=TRUE;
    tm.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;
    tm.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_GREATER_EQUAL; /* reversed Z */
    HRESULT th=real_CreateGraphicsPipelineState(g_device,&tm,&IID_ID3D12PipelineState,(void**)&tag_variant);
    if(FAILED(th)||!tag_variant){
        log_msg("FM5 PRIVATE D32 PSO FAIL trace=%u hr=0x%08lx; R8 split remains active",trace,(unsigned long)th);
    }else{
        InterlockedIncrement(&tag_mask_pso_count);
        log_msg("FM5 PRIVATE D32 PSO READY trace=%u depth_write=1 reverseZ=1 scene_unchanged=1",trace);
    }
    ID3D12PipelineState *quarter_variant=NULL;
    if(trace==16 && housing_quarter_shader()){
        D3D12_GRAPHICS_PIPELINE_STATE_DESC qm=m;
        qm.PS.pShaderBytecode=housing_quarter_ps;
        qm.PS.BytecodeLength=housing_quarter_ps_len;
        /* Four offset draws add their 1/4 coverage into R8. No depth test:
           the post compositor requires adjacent *visible* native housing. */
        qm.DepthStencilState.DepthEnable=FALSE;
        qm.DepthStencilState.StencilEnable=FALSE;
        qm.BlendState.RenderTarget[0].BlendEnable=TRUE;
        qm.BlendState.RenderTarget[0].SrcBlend=D3D12_BLEND_ONE;
        qm.BlendState.RenderTarget[0].DestBlend=D3D12_BLEND_ONE;
        qm.BlendState.RenderTarget[0].BlendOp=D3D12_BLEND_OP_ADD;
        qm.BlendState.RenderTarget[0].SrcBlendAlpha=D3D12_BLEND_ONE;
        qm.BlendState.RenderTarget[0].DestBlendAlpha=D3D12_BLEND_ONE;
        qm.BlendState.RenderTarget[0].BlendOpAlpha=D3D12_BLEND_OP_ADD;
        HRESULT qhr=real_CreateGraphicsPipelineState(g_device,&qm,&IID_ID3D12PipelineState,
                                                      (void**)&quarter_variant);
        if(FAILED(qhr)||!quarter_variant)
            log_msg("FM5 [housing] quarter-coverage PSO unavailable hr=0x%08lx",(unsigned long)qhr);
    }
    AcquireSRWLockExclusive(&mirror_mask_pso_lock);
    LONG n=InterlockedCompareExchange(&mirror_mask_pso_count,0,0);
    if(n<MIRROR_MASK_MAX_PSO){
        mirror_mask_psos[n].original=original;
        mirror_mask_psos[n].variant=variant;
        mirror_mask_psos[n].depth_variant=tag_variant;
        mirror_mask_psos[n].housing_quarter_variant=quarter_variant;
        mirror_mask_psos[n].trace=trace;
        quarter_variant=NULL;
        tag_variant=NULL;
        InterlockedExchange(&mirror_mask_pso_count,n+1);
        variant=NULL;
    }
    ReleaseSRWLockExclusive(&mirror_mask_pso_lock);
    if(tag_variant)ID3D12PipelineState_Release(tag_variant);
    if(quarter_variant)ID3D12PipelineState_Release(quarter_variant);
    if(variant){ID3D12PipelineState_Release(variant);log_msg("FM5 [mirror mask] PSO TABLE FULL");}
    else log_msg("FM5 [mirror mask] MASK PSO READY trace=%u depth_func=%d write=%d stencil=%d mask_depth_func=%d stencil_write=0",trace,
        (int)d->DepthStencilState.DepthFunc,(int)d->DepthStencilState.DepthWriteMask,
        (int)d->DepthStencilState.StencilEnable,(int)m.DepthStencilState.DepthFunc);
}
static int mirror_mask_create_texture(UINT w,UINT h){
    if(mirror_mask_tex)return mirror_mask_w==w&&mirror_mask_h==h;
    if(!g_device||InterlockedCompareExchange(&mirror_mask_target_failed,0,0))return 0;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d;memset(&d,0,sizeof(d));
    d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;d.Width=w;d.Height=h;
    d.DepthOrArraySize=1;d.MipLevels=1;d.Format=DXGI_FORMAT_R8_UNORM;
    d.SampleDesc.Count=1;d.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear;memset(&clear,0,sizeof(clear));clear.Format=d.Format;
    HRESULT hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&d,
        D3D12_RESOURCE_STATE_RENDER_TARGET,&clear,&IID_ID3D12Resource,(void**)&mirror_mask_tex);
    if(FAILED(hr)||!mirror_mask_tex)goto fail;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=2;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&mirror_mask_rtv_heap);
    if(FAILED(hr)||!mirror_mask_rtv_heap)goto fail;
    UINT ri=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    mirror_mask_rtv=cpu_handle(mirror_mask_rtv_heap,0,ri);
    mirror_mask_comp_rtv=cpu_handle(mirror_mask_rtv_heap,1,ri);
    ID3D12Device_CreateRenderTargetView(g_device,mirror_mask_tex,NULL,mirror_mask_rtv);
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=4;
    hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&mirror_mask_comp_srv_heap);
    if(FAILED(hr)||!mirror_mask_comp_srv_heap)goto fail;
    mirror_mask_srv_inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv;memset(&srv,0,sizeof(srv));
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;srv.Texture2D.MipLevels=1;
    srv.Format=DXGI_FORMAT_R8_UNORM;
    ID3D12Device_CreateShaderResourceView(g_device,mirror_mask_tex,&srv,cpu_handle(mirror_mask_comp_srv_heap,1,mirror_mask_srv_inc));
    mirror_mask_w=w;mirror_mask_h=h;
    ID3D12Resource_SetName(mirror_mask_tex,L"Azimuth DLAA [mask heap] Mirror Coverage R8");
    log_msg("FM5 [mirror]-U1 PROVEN R8 MASK TARGET %ux%u created",w,h);
    return 1;
fail:
    InterlockedExchange(&mirror_mask_target_failed,1);
    log_msg("FM5 [mirror mask] MASK TARGET FAIL hr=0x%08lx",(unsigned long)hr);
    return 0;
}
static int tag_mask_make_tex(UINT w,UINT h){
    if(tag_mask_tex)return 1;
    if(InterlockedCompareExchange(&tag_mask_texture_failed,0,0)||!g_device)return 0;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d;memset(&d,0,sizeof(d));
    d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;d.Width=w;d.Height=h;
    d.DepthOrArraySize=1;d.MipLevels=1;d.Format=DXGI_FORMAT_R32_TYPELESS;
    d.SampleDesc.Count=1;d.Flags=D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear;memset(&clear,0,sizeof(clear));
    clear.Format=DXGI_FORMAT_D32_FLOAT;clear.DepthStencil.Depth=0.0f;
    HRESULT hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&d,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,&clear,&IID_ID3D12Resource,(void**)&tag_mask_tex);
    if(FAILED(hr)||!tag_mask_tex)goto fail;
    D3D12_DESCRIPTOR_HEAP_DESC dh;memset(&dh,0,sizeof(dh));
    dh.Type=D3D12_DESCRIPTOR_HEAP_TYPE_DSV;dh.NumDescriptors=1;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&dh,&IID_ID3D12DescriptorHeap,(void**)&tag_mask_dsv_heap);
    if(FAILED(hr)||!tag_mask_dsv_heap)goto fail;
    tag_mask_dsv=cpu_handle(tag_mask_dsv_heap,0,
        ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_DSV));
    D3D12_DEPTH_STENCIL_VIEW_DESC v;memset(&v,0,sizeof(v));
    v.Format=DXGI_FORMAT_D32_FLOAT;v.ViewDimension=D3D12_DSV_DIMENSION_TEXTURE2D;
    real_CreateDepthStencilView(g_device,tag_mask_tex,&v,tag_mask_dsv);
    ID3D12Resource_SetName(tag_mask_tex,L"Azimuth DLAA Private Mirror Hardware Depth");
    log_msg("FM5 PRIVATE MIRROR D32 READY %ux%u (R8 original retained)",w,h);
    return 1;
fail:
    InterlockedExchange(&tag_mask_texture_failed,1);
    log_msg("FM5 PRIVATE MIRROR D32 FAIL hr=0x%08lx; R8 split preserved",(unsigned long)hr);
    if(tag_mask_tex){ID3D12Resource_Release(tag_mask_tex);tag_mask_tex=NULL;}
    if(tag_mask_dsv_heap){ID3D12DescriptorHeap_Release(tag_mask_dsv_heap);tag_mask_dsv_heap=NULL;}
    return 0;
}
 


static void mirror_mask_rasterize(ID3D12GraphicsCommandList *cl,const ListState *s,
                               UINT index_count,UINT inst,UINT start,INT base,UINT start_inst){
    if(!cl||!s||!s->pso||!s->has_dsv||!s->num_rtv||
       InterlockedCompareExchange(&world_mode,0,0)==0||
       InterlockedCompareExchange(&active_resolve_role,0,0)!=ROLE_RESOLVE_2F4S||
       (!InterlockedCompareExchange(&final_route_native_fresh_2f4s,0,0) && !rear_mask_recovery())||
       self_final_view_camera_active||
       !dlss_enabled())return;
    const ViewEntry *r=view_find(s->rtv[0].ptr);
    LONG w=InterlockedCompareExchange(&scan_swap_w,0,0),h=InterlockedCompareExchange(&scan_swap_h,0,0);
    if(!r||w<=0||h<=0||r->width!=(UINT)w||r->height!=(UINT)h||
       r->format!=DXGI_FORMAT_R11G11B10_FLOAT)return;
    UINT trace=UINT_MAX;
    ID3D12PipelineState *variant=NULL,*tag_variant=NULL,*quarter_variant=NULL;
    AcquireSRWLockShared(&mirror_mask_pso_lock);
    LONG n=InterlockedCompareExchange(&mirror_mask_pso_count,0,0);
    for(LONG i=0;i<n;++i)if(mirror_mask_psos[i].original==s->pso){
        variant=mirror_mask_psos[i].variant;
        tag_variant=mirror_mask_psos[i].depth_variant;
        quarter_variant=mirror_mask_psos[i].housing_quarter_variant;
        trace=mirror_mask_psos[i].trace;break;
    }
    ReleaseSRWLockShared(&mirror_mask_pso_lock);
    /* FM6's housing/glass draws carry stencil ref 1; FM5's mirror rectangle (trace 34) is drawn with ref 0. */
    if(trace!=34&&(!s->stencil_ref_valid||s->stencil_ref!=1))return;
    if(trace==34 && view_current()!=1){
        LONG64 n=InterlockedIncrement64(&rear_consumer_probes);
        if(n<=8||(n%600)==0){
            ID3D12Resource *native_rear=rear_native_resource();
            unsigned found_root=UINT_MAX,found_slot=UINT_MAX;
            /* Verify whether the on-screen T34 material consumes the SAME
               3072 panorama we feed to independent NGX. No descriptor
               changes, and no assumptions that an absent t4 is proof. */
            for(unsigned j=0;j<2;++j){
                unsigned root=j?1:17;
                for(unsigned slot=0;slot<24;++slot){
                    DescMeta m;
                    if(table_srv_meta(s,root,slot,&m)&&m.resource==native_rear&&native_rear){
                        found_root=root;found_slot=slot;break;
                    }
                }
                if(found_root!=UINT_MAX)break;
            }
            DescMeta t4;memset(&t4,0,sizeof(t4));
            int have_t4=table_srv_meta(s,17,4,&t4)&&t4.resource;
            log_msg("FM5 [rear] T34 CONSUMER probe=%lld rs=%lld view=%s native_rear=%p matched_root=%d slot=%d root17_t4=%p t4_wh=%llux%u (unmatched means scan inconclusive)",
                n,InterlockedCompareExchange64(&resolve_seq,0,0)+1,
                view_name(view_current()),(void*)native_rear,
                found_root==UINT_MAX?-1:(int)found_root,
                found_slot==UINT_MAX?-1:(int)found_slot,
                have_t4?(void*)t4.resource:NULL,
                have_t4?(unsigned long long)t4.resource_desc.Width:0ull,
                have_t4?(unsigned)t4.resource_desc.Height:0u);
        }
    }
    /* Preset M already avoids chase mirror ghosting; don't pay for private masks. */
    if(InterlockedCompareExchange(&view_gameplay_enabled,0,0) && !view_mirror_isolated())return;
    /* collect 4K draw evidence, never from the offscreen panorama. */
    if(variant && trace==16){
        LONG64 want=InterlockedCompareExchange64(&resolve_seq,0,0)+1;
        LONG64 old=InterlockedExchange64(&view_t16_last,want);
        if(old!=want)InterlockedExchange(&view_t16_streak,
           old==want-1?InterlockedCompareExchange(&view_t16_streak,0,0)+1:1);
    }else if(variant && trace==34){
        LONG64 want=InterlockedCompareExchange64(&resolve_seq,0,0)+1;
        LONG64 old=InterlockedExchange64(&view_t34_last,want);
        if(old!=want)InterlockedExchange(&view_t34_streak,
           old==want-1?InterlockedCompareExchange(&view_t34_streak,0,0)+1:1);
    }
    /* leave native game draws and camera classification intact, but skip
       private mask/depth duplicate draws in the indicated controls. */
    int g14mask=cockpit_rear_mode();
    /* refresh the T34/T16 coverage only for specific comparison modes.
       Keep the known-good 134, 139, 144, 162-equivalent 169 maskless.
       These draws target a PRIVATE mask and restore the game's original state. */
    /* Cockpit glass restore (Ctrl+Shift+F6 != 0): record the T34 glass mask even in the maskless cockpit modes. */
    if(g14mask&&(trace!=34||!InterlockedCompareExchange(&mirror_unjit,0,0)))return;
    /* T16 housing belongs to world DLAA in cockpit, is absent in bonnet.
       A stale mask on a transition must not reintroduce the housing overlay. */
    if(trace==16 && !view_chase() && InterlockedCompareExchange(&world_mode,0,0)==3)return;
    /* is independent of the old split selector: always record exact T34/T16
       geometry for native DLSS semantics while the feature is enabled. */
    if(!InterlockedCompareExchange(&world_mode,0,0))return;
    /* diagnostic: capture ONLY T34 in the private world-exclusion mask.
       The rigid T16 housing is kept in K's real scene colour/depth/MVs and
       receives NGX's native temporal AA. T34 reflection remains isolated.
       Do not change the native T16 draw; do not affect house mask's independent mask.
       Existing fringe GAP3/GAP6 edge gating is applied to T34 as usual.
       This is opt-in because T16 may reintroduce uncovered-road trails. */
    if(!variant||!mirror_mask_selected(trace,InterlockedCompareExchange(&mirror_mask_select,0,0))||
       !mirror_mask_create_texture((UINT)w,(UINT)h))return;
    /* Allocate optional target before stable source heaps are ever built. */
    if(!tag_mask_tex&&!InterlockedCompareExchange(&tag_mask_texture_failed,0,0))
        tag_mask_make_tex((UINT)w,(UINT)h);
    LONG clip=1;
    LONG64 hint=InterlockedCompareExchange64(&resolve_seq,0,0)+1;
    if(InterlockedCompareExchange64(&mirror_mask_hint,0,0)!=hint){
        const FLOAT zero[4]={0,0,0,0};
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl,mirror_mask_rtv,zero,0,NULL);
        InterlockedExchange64(&mirror_mask_hint,hint);
    }
    real_SetPipelineState(cl,variant);
    real_OMSetRenderTargets(cl,1,&mirror_mask_rtv,FALSE,&s->dsv);
    real_DrawIndexedInstanced(cl,index_count,inst,start,base,start_inst);
    if(clip && tag_variant && tag_mask_tex){
        if(InterlockedCompareExchange64(&tag_mask_hint,0,0)!=hint){
            /* Clear to far plane in reversed Z, accumulating nearest mirror depth. */
            real_ClearDepthStencilView(cl,tag_mask_dsv,D3D12_CLEAR_FLAG_DEPTH,0.0f,0,0,NULL);
            InterlockedExchange64(&tag_mask_hint,hint);
        }
        real_SetPipelineState(cl,tag_variant);
        real_OMSetRenderTargets(cl,1,&mirror_mask_rtv,FALSE,&tag_mask_dsv);
        real_DrawIndexedInstanced(cl,index_count,inst,start,base,start_inst);
        LONG64 depthn=InterlockedIncrement64(&tag_mask_draws);
        if(depthn<=5||(depthn%600)==0)
            log_msg("FM5 PRIVATE DEPTH DRAW n=%lld trace=%u seq=%lld",depthn,trace,hint);
    }
    LONG hm=InterlockedCompareExchange(&mirror_aa_mode,0,0);
    if(trace==16 && (hm==8||hm==9||hm==10) &&
       InterlockedCompareExchange(&world_mode,0,0)==3 && variant &&
       (hm!=8||quarter_variant))
        housing_rasterize(cl,s,variant,hm==8?quarter_variant:NULL,
                       index_count,inst,start,base,start_inst,(UINT)w,(UINT)h);
    real_SetPipelineState(cl,s->pso);
    real_OMSetRenderTargets(cl,s->num_rtv,s->rtv,s->rtv_single,&s->dsv);
    if(trace==34 && rear_mask_recovery() &&
       !InterlockedCompareExchange(&final_route_native_fresh_2f4s,0,0)){
        LONG64 recovered=InterlockedIncrement64(&rear_recovered_t34_draws);
        if(recovered<=6||(recovered%300)==0)
            log_msg("FM5 [rear] COCKPIT T34 MASK recovered=%lld target_resolve=%lld stencil=%u (native MV stale, real geometry/depth)",
                recovered,hint,s->stencil_ref);
    }
    LONG64 hit=InterlockedIncrement64(&mirror_mask_draws);
    if(hit<=9||(hit%500)==0)
        log_msg("FM5 [mirror mask] MASK DRAW n=%lld trace=%u indices=%u frame=%lld mode=%ld select=%ld",
            hit,trace,index_count,hint,(LONG)0,InterlockedCompareExchange(&mirror_mask_select,0,0));
}
static int mirror_mask_make_comp_pso(void){
    if(mirror_mask_comp_pso)return 1;
    if(InterlockedCompareExchange(&mirror_mask_comp_failed,0,0)||!g_device)return 0;
    HMODULE c=LoadLibraryW(L"d3dcompiler_47.dll"),m=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(c)*(FARPROC*)&compile=GetProcAddress(c,"D3DCompile");
    if(m)*(FARPROC*)&serialize=GetProcAddress(m,"D3D12SerializeRootSignature");
    if(!compile||!serialize){InterlockedExchange(&mirror_mask_comp_failed,1);log_msg("FM5 [mirror mask] comp shader tools unavailable");return 0;}
    static const char vs[]="struct O{float4 p:SV_POSITION;};O main(uint i:SV_VertexID){float2 v=float2((i<<1)&2,i&2);O o;o.p=float4(v*float2(2,-2)+float2(-1,1),0,1);return o;}";
    static const char ps[]=
        "Texture2D<float3> Raw:register(t0);Texture2D<float> Mask:register(t1);"
        "cbuffer C:register(b0){float4 cfg;}"
        "float4 main(float4 p:SV_POSITION):SV_TARGET{"
        "int2 q=int2(p.xy);uint uw,uh;Mask.GetDimensions(uw,uh);int w=(int)uw,h=(int)uh;"
        "if(any(q<0)||q.x>=w||q.y>=h)return 0;"
        "float cover=Mask.Load(int3(q,0));float alpha=cover;"
        "if(cfg.x>2.5){"
        "int stride=cfg.x>3.5?12:4;"
        "[unroll]for(int i=1;i<=3;i++){"
        "int d=stride*i/3;float k=1.0-(float)i/4.0;"
        "int2 a=clamp(q+int2(d,0),int2(0,0),int2(w-1,h-1));"
        "int2 b=clamp(q-int2(d,0),int2(0,0),int2(w-1,h-1));"
        "int2 c=clamp(q+int2(0,d),int2(0,0),int2(w-1,h-1));"
        "int2 e=clamp(q-int2(0,d),int2(0,0),int2(w-1,h-1));"
        "float s=max(max(Mask.Load(int3(a,0)),Mask.Load(int3(b,0))),max(Mask.Load(int3(c,0)),Mask.Load(int3(e,0))));"
        "alpha=max(alpha,s*k);"
        "}"
        "}"
        "if(alpha<=0)return float4(0,0,0,0);"
        "if(cfg.x<1.5)return float4(0,1,0,alpha*0.85);"
        "return float4(Raw.Load(int3(q,0)),saturate(alpha));"
        "}";
    ID3DBlob *v=NULL,*p=NULL,*err=NULL,*sig=NULL,*rs_err=NULL;
    HRESULT hr=compile(vs,sizeof(vs)-1,"mirror_mask_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&v,&err);
    if(FAILED(hr)||!v)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(ps,sizeof(ps)-1,"mirror_mask_ps",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&p,&err);
    if(FAILED(hr)||!p)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    D3D12_DESCRIPTOR_RANGE range;memset(&range,0,sizeof(range));
    range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=4;
    D3D12_ROOT_PARAMETER roots[2];memset(roots,0,sizeof(roots));
    roots[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[0].DescriptorTable.NumDescriptorRanges=1;
    roots[0].DescriptorTable.pDescriptorRanges=&range;
    roots[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[1].Constants.ShaderRegister=0;roots[1].Constants.Num32BitValues=4;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));
    rd.NumParameters=2;rd.pParameters=roots;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&rs_err);
    if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),
        sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&mirror_mask_comp_rs);
    if(FAILED(hr)||!mirror_mask_comp_rs)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;memset(&d,0,sizeof(d));
    d.pRootSignature=mirror_mask_comp_rs;
    d.VS.pShaderBytecode=v->lpVtbl->GetBufferPointer(v);d.VS.BytecodeLength=v->lpVtbl->GetBufferSize(v);
    d.PS.pShaderBytecode=p->lpVtbl->GetBufferPointer(p);d.PS.BytecodeLength=p->lpVtbl->GetBufferSize(p);
    d.SampleMask=UINT_MAX;d.SampleDesc.Count=1;
    d.BlendState.RenderTarget[0].BlendEnable=TRUE;
    d.BlendState.RenderTarget[0].SrcBlend=D3D12_BLEND_SRC_ALPHA;
    d.BlendState.RenderTarget[0].DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
    d.BlendState.RenderTarget[0].BlendOp=D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].SrcBlendAlpha=D3D12_BLEND_ONE;
    d.BlendState.RenderTarget[0].DestBlendAlpha=D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].BlendOpAlpha=D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    d.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable=TRUE;
    d.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;d.NumRenderTargets=1;
    hr=ID3D12Device_CreateGraphicsPipelineState(g_device,&d,&IID_ID3D12PipelineState,(void**)&mirror_mask_comp_pso);
    if(FAILED(hr)||!mirror_mask_comp_pso)goto fail;
    if(sig)sig->lpVtbl->Release(sig);if(rs_err)rs_err->lpVtbl->Release(rs_err);
    if(v)v->lpVtbl->Release(v);if(p)p->lpVtbl->Release(p);
    FreeLibrary(c);
    log_msg("FM5 [mirror mask] geometry mask composite PSO ready");
    return 1;
fail:
    log_msg("FM5 [mirror mask] comp PSO FAIL hr=0x%08lx %.160s",(unsigned long)hr,
        err?(const char*)err->lpVtbl->GetBufferPointer(err):"no compiler diagnostics");
    InterlockedExchange(&mirror_mask_comp_failed,1);
    if(err)err->lpVtbl->Release(err);if(rs_err)rs_err->lpVtbl->Release(rs_err);
    if(sig)sig->lpVtbl->Release(sig);if(v)v->lpVtbl->Release(v);if(p)p->lpVtbl->Release(p);
    if(c)FreeLibrary(c);
    return 0;
}

/* separate the opaque mirror image from NGX's temporal INPUT.

   Why this is structurally different from mirror mask/P/Q/R:
    - mirror mask/P changed pixels or history hints only at existing mirror geometry.
    - painting a road-shaped raw-color patch after NGX left visible seams.
    - this path captures the actual scene from BEFORE the mirror drawing pass, so
      NGX never accumulates the moving picture/housing into background history.
      We restore the current mirror picture from build_self_mv's raw capture after
      NGX using the same geometry-exact 8-bit coverage as mirror mask.
   No guessed texture sources, no opaque replay, and no hard-coded rectangles.

   Limitations: snapshots are full-resolution and may cost GPU bandwidth. The
   depth buffer continues to describe native mirrors, so this is experimental.
   Identity and resolve guards fail closed to unchanged native rendering.
   mask heap FIX: the mirror target is scene_render_color while NGX reads scene_color;
   never require these distinct resources to be pointer-equal. */
static ID3D12Resource *mask_background;
/* The mask source is the native full-resolution SCENE RTV. NGX reads the
   output of a separate 2F4S RESOLVE RTV. A same-resource guard made the
   feature a permanent no-op. Pair them via the native render->resolve event. */
static volatile LONG64 mask_heap_heaps_made;
static ID3D12DescriptorHeap *mask_heap_source_heaps[3];
static ID3D12Resource *mask_heap_source[3];
static ID3D12Resource *mask_heap_mask[3];
static ID3D12Resource *tag_mask_heap_depth[3];
static ID3D12Resource *tag_mask_heap[3];
static volatile LONG mask_heap_descriptor_fault;
/* occlusion-aware exact-mirror history split with an optional local
   mirror-edge spatial AA. Legacy mask heap remains mode 0 for true A/B. */
/* Tag mask state defined before the mask code so tag rasterization can see it. */
/* valid_depth_seq declared before run_dlss_pre_final. */
static ID3D12PipelineState *tag_mask_comp_pso;
static volatile LONG tag_mask_comp_failed;

static ID3D12DescriptorHeap *mask_heap_for(ID3D12Resource *source){
    if(!g_device||!source||!mirror_mask_tex||
       InterlockedCompareExchange(&mask_heap_descriptor_fault,0,0))return NULL;
    int slot=-1;
    if(source==mask_background)slot=0;
    else if(source==self_hist_color[0])slot=1;
    else if(source==self_hist_color[1])slot=2;
    if(slot<0)return NULL;
    if(mask_heap_source_heaps[slot]){
        /* A changed source or mask means the old in-flight heap cannot be
           rewritten. Fail safely, without releasing it during GPU work. */
        if(mask_heap_source[slot]!=source||mask_heap_mask[slot]!=mirror_mask_tex||
           tag_mask_heap_depth[slot]!=self_depth_copy_tex||
           tag_mask_heap[slot]!=tag_mask_tex){
            InterlockedExchange(&mask_heap_descriptor_fault,1);
            log_msg("FM5 [mask heap] DESCRIPTOR SOURCE CHANGED: split disabled (slot=%d)",slot);
            return NULL;
        }
        return mask_heap_source_heaps[slot];
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors=4;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    HRESULT hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&heap);
    if(FAILED(hr)||!heap){
        InterlockedExchange(&mask_heap_descriptor_fault,1);
        log_msg("FM5 [mask heap] SRV HEAP FAILED slot=%d hr=0x%08lx",slot,(unsigned long)hr);
        return NULL;
    }
    UINT inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv;memset(&sv,0,sizeof(sv));
    sv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels=1;sv.Format=DXGI_FORMAT_R11G11B10_FLOAT;
    ID3D12Device_CreateShaderResourceView(g_device,source,&sv,cpu_handle(heap,0,inc));
    sv.Format=DXGI_FORMAT_R8_UNORM;
    ID3D12Device_CreateShaderResourceView(g_device,mirror_mask_tex,&sv,cpu_handle(heap,1,inc));
    sv.Format=DXGI_FORMAT_R32_FLOAT;
    /* self_depth_copy_tex is freshly reconstructed from the final scene DSV
       by build_self_mv. Native scene uses reversed Z; this copy uses standard Z. */
    ID3D12Device_CreateShaderResourceView(g_device,self_depth_copy_tex,&sv,cpu_handle(heap,2,inc));
    /* Private hardware depth resides at t3; t1 retains proven R8 coverage. */
    sv.Format=DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateShaderResourceView(g_device,tag_mask_tex,&sv,cpu_handle(heap,3,inc));
    tag_mask_heap_depth[slot]=self_depth_copy_tex;
    tag_mask_heap[slot]=tag_mask_tex;
    mask_heap_source[slot]=source;
    mask_heap_mask[slot]=mirror_mask_tex;
    mask_heap_source_heaps[slot]=heap;
    InterlockedIncrement64(&mask_heap_heaps_made);
    log_msg("FM5 [mask heap] STATIC SRV HEAP READY slot=%d source=%p mask=%p heap=%p",slot,
        (void*)source,(void*)mirror_mask_tex,(void*)heap);
    return heap;
}

/* private mirror depth compared to final scene depth on BOTH sides
   of NGX, preventing occluded housing surfaces from ever becoming black. */
static int tag_mask_make_comp_pso(void){
    if(tag_mask_comp_pso)return 1;
    if(InterlockedCompareExchange(&tag_mask_comp_failed,0,0)||!g_device||!mirror_mask_make_comp_pso())return 0;
    HMODULE mod=LoadLibraryW(L"d3dcompiler_47.dll");
    PfnD3DCompile compile=NULL;
    if(mod)*(FARPROC*)&compile=GetProcAddress(mod,"D3DCompile");
    if(!compile){InterlockedExchange(&tag_mask_comp_failed,1);if(mod)FreeLibrary(mod);return 0;}
    static const char vs[]=
        "float4 main(uint i:SV_VertexID):SV_POSITION{float2 q=float2((i<<1)&2,i&2);"
        "return float4(q*float2(2,-2)+float2(-1,1),0,1);}";
    static const char ps[]=
        "Texture2D<float3> Src:register(t0);"
        "Texture2D<float> Mask:register(t1);Texture2D<float> FinalZ:register(t2);"
        "Texture2D<float> Tagged:register(t3);"
        "cbuffer C:register(b0){float4 cfg;}"
        "float valid(int2 q,int2 wh){"
        "if(any(q<0)||any(q>=wh))return 0;"
        "if(Mask.Load(int3(q,0))<.5)return 0;"
        "float z=Tagged.Load(int3(q,0));if(z<=0.0)return 0;"
        "float finalz=1.0-FinalZ.Load(int3(q,0));"
        "if(abs(z-finalz)>cfg.y)return 0;return 1;}"
        "float4 main(float4 p:SV_POSITION):SV_TARGET{"
        "int2 q=int2(p.xy);uint uw,uh;Tagged.GetDimensions(uw,uh);int2 wh=int2(uw,uh);"
        "if(cfg.w>.5 && cfg.x>.5){"
        "if(Mask.Load(int3(q,0))<.5)return float4(0,0,0,0);"
        "float a=Tagged.Load(int3(q,0));float b=1.0-FinalZ.Load(int3(q,0));"
        "return (a>0 && abs(a-b)<=cfg.y)?float4(0,1,0,.78):float4(1,0,0,.78);"
        "}"
        "if(valid(q,wh)<.5)return float4(0,0,0,0);"
        "float3 c=Src.Load(int3(q,0));"
        "if(cfg.x>.5 && cfg.z>.01){"
        "int2 L=q+int2(-1,0),R=q+int2(1,0),U=q+int2(0,-1),D=q+int2(0,1);"
        "float vl=valid(L,wh),vr=valid(R,wh),vu=valid(U,wh),vd=valid(D,wh);"
        "float edge=4-vl-vr-vu-vd;"
        "if(edge>.5){"
        "float3 acc=c*3;float weight=3;"
        "if(vl>.5){acc+=Src.Load(int3(L,0));weight+=1;}"
        "if(vr>.5){acc+=Src.Load(int3(R,0));weight+=1;}"
        "if(vu>.5){acc+=Src.Load(int3(U,0));weight+=1;}"
        "if(vd>.5){acc+=Src.Load(int3(D,0));weight+=1;}"
        "c=lerp(c,acc/weight,cfg.z);"
        "}}"
        "return float4(c,1);}";
    ID3DBlob *bv=NULL,*bp=NULL,*err=NULL;
    HRESULT hr=compile(vs,sizeof(vs)-1,"tag_mask_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&bv,&err);
    if(FAILED(hr)||!bv)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(ps,sizeof(ps)-1,"tag_mask_ps",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&bp,&err);
    if(FAILED(hr)||!bp)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;memset(&d,0,sizeof(d));
    d.pRootSignature=mirror_mask_comp_rs;
    d.VS.pShaderBytecode=bv->lpVtbl->GetBufferPointer(bv);d.VS.BytecodeLength=bv->lpVtbl->GetBufferSize(bv);
    d.PS.pShaderBytecode=bp->lpVtbl->GetBufferPointer(bp);d.PS.BytecodeLength=bp->lpVtbl->GetBufferSize(bp);
    d.SampleMask=UINT_MAX;d.SampleDesc.Count=1;
    d.BlendState.RenderTarget[0].BlendEnable=TRUE;
    d.BlendState.RenderTarget[0].SrcBlend=D3D12_BLEND_SRC_ALPHA;
    d.BlendState.RenderTarget[0].DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
    d.BlendState.RenderTarget[0].BlendOp=D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].SrcBlendAlpha=D3D12_BLEND_ONE;
    d.BlendState.RenderTarget[0].DestBlendAlpha=D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].BlendOpAlpha=D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    d.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable=TRUE;
    d.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;d.NumRenderTargets=1;
    hr=real_CreateGraphicsPipelineState(g_device,&d,&IID_ID3D12PipelineState,(void**)&tag_mask_comp_pso);
    if(FAILED(hr)||!tag_mask_comp_pso)goto fail;
    log_msg("FM5 [tag mask] VISIBLE-DEPTH COMPOSITOR READY (native mirror depth vs final scene depth; edge AA optional)");
    if(bv)bv->lpVtbl->Release(bv);if(bp)bp->lpVtbl->Release(bp);
    if(err)err->lpVtbl->Release(err);if(mod)FreeLibrary(mod);
    return 1;
fail:
    InterlockedExchange(&tag_mask_comp_failed,1);
    log_msg("FM5 [tag mask] COMPOSITOR COMPILE/PSO FAIL hr=0x%08lx %.160s",(unsigned long)hr,
        err?(const char*)err->lpVtbl->GetBufferPointer(err):"no compiler diagnostics");
    if(bv)bv->lpVtbl->Release(bv);if(bp)bp->lpVtbl->Release(bp);
    if(err)err->lpVtbl->Release(err);if(mod)FreeLibrary(mod);
    return 0;
}

  

  

     

/* FM5 world: private, coherent world-layer input for the main DLAA eval.
 * mask heap proved that reflection must NOT be accumulated in world history,
 * while testing showed a final-depth visibility test is required. This does
 * NOT put black holes in the game's original color or modify good road pixels.
 * It generates a separate (color, motion, standard depth) triplet only where
 * exact final-visible T34/T16 geometry covers the world. Raw mirror output is
 * composed after DLAA with the proven private hardware depth test.
 * The behind-mirror fill is an ESTIMATE from nearby world-class pixels,
 * NOT actual hidden geometry. Runtime PREVIEW validates that assumption. */
static ID3D12DescriptorHeap *world_rtvs_heap, *world_srvs_heaps[2];
static D3D12_CPU_DESCRIPTOR_HANDLE world_rtvs[3];
static ID3D12RootSignature *world_rs;
static ID3D12PipelineState *world_pso, *fringe_restore_pso;
static ID3D12Resource *world_fixed[2][6];
static UINT world_w,world_h,world_srv_inc;
static volatile LONG world_failed;
static volatile LONG64 world_draws, world_skips, world_copies, world_recoveries;

/* same final-depth-checked coverage logic in both NGX input and raw
   mirror restore. The ring is optional and uses the actual object-class stencil
   plus measured final depth, NOT a hard-coded screen rectangle. Only a thin
   material seam near validated T34/T16 geometry may be added. */
/* Catmull-Rom resample of the raw (world-jittered) mirror pixels at q+j, so the softness does not change
   with the jitter phase (plain bilinear alternated between sharp and smooth). Needs Raw (t0). */
#define RAW_BICUBIC_HLSL \
    "float3 RawBC(int2 q,float2 j,int2 wh){\n" \
    " float2 sp=float2(q)+j;int2 b=int2(floor(sp));float2 f=sp-float2(b);\n" \
    " float2 w0=f*(-0.5+f*(1.0-0.5*f));float2 w1=1.0+f*f*(-2.5+1.5*f);\n" \
    " float2 w2=f*(0.5+f*(2.0-1.5*f));float2 w3=f*f*(-0.5+0.5*f);\n" \
    " float wx[4]={w0.x,w1.x,w2.x,w3.x};float wy[4]={w0.y,w1.y,w2.y,w3.y};\n" \
    " float3 acc=0;int2 mx=wh-1;\n" \
    " [unroll]for(int yy=0;yy<4;++yy){[unroll]for(int xx=0;xx<4;++xx){\n" \
    "   int2 t=clamp(b+int2(xx-1,yy-1),int2(0,0),mx);acc+=Raw.Load(int3(t,0))*(wx[xx]*wy[yy]);}}\n" \
    " return max(acc,0.0);}\n"
#define FRINGE_SHADER_COVERAGE \
    "float fringe_coverage(int2 q,int2 wh) {\n" \
    " if(any(q<0)||any(q>=wh))return 0;\n" \
    " float rz=1.0-SceneZ.Load(int3(q,0));\n" \
    " int g12profile=(int)round(cfg.z);\n" \
    " float g12mask=Mask.Load(int3(q,0));\n" \
    " if(g12profile==2)return g12mask>=0.5?1.0:0.0; // mask only, no temporal/depth gate\n" \
    " if(g12profile==3){float dz=MirrorZ.Load(int3(q,0));return g12mask>=0.5&&dz>0.0&&abs(dz-rz)<=0.000035?1.0:0.0;}\n" \
    " int edgeProfile=(int)round(cfg.y);\n" \
    " bool strict=(edgeProfile==6||edgeProfile==7);\n" \
    " float tolerance=strict?0.000035:0.00045;\n" \
    " float centerMask=Mask.Load(int3(q,0));\n" \
    " if(centerMask>=0.5) {\n" \
    "  float z=MirrorZ.Load(int3(q,0));\n" \
    "  if(strict && rz>z+0.000025)return 0; // nearer foreground car\n" \
    "  return (z>0.0 && abs(z-rz)<=tolerance)?1.0:0.0;\n" \
    " }\n" \
    " if(edgeProfile==6)return 0; // exact silhouette only\n" \
    " int policy=edgeProfile==7?1:edgeProfile;if(policy<=0)return 0;\n" \
    " // T16/T34 are stencil-ref 1 car/mirror draws. No road or sky extension.\n" \
    " int semantic=(int)round(SceneClass.Load(int3(q,0))*255.0);\n" \
    " if(semantic!=1 || rz<=0.0)return 0;\n" \
    " int radius=(policy==1)?3:((policy==2)?6:((policy==3)?2:((policy==4)?4:7)));\n" \
    " static const int2 dirs[8]={int2(-1,0),int2(1,0),int2(0,-1),int2(0,1),\n" \
    "  int2(-1,-1),int2(1,1),int2(-1,1),int2(1,-1)};\n" \
    " uint seen=0;\n" \
    " [loop]for(int step=1;step<=radius;++step) {\n" \
    "  [unroll]for(int d=0;d<8;++d){\n" \
    "   int2 p=q+dirs[d]*step; if(any(p<0)||any(p>=wh))continue;\n" \
    "   if(Mask.Load(int3(p,0))<0.5)continue;\n" \
    "   float tag=MirrorZ.Load(int3(p,0));\n" \
    "   if(tag<=0.0)continue;\n" \
    "   float nrev=1.0-SceneZ.Load(int3(p,0));\n" \
    "   if(strict && nrev>tag+0.000025)continue; // foreground occluder\n" \
    "   if(abs(tag-nrev)>tolerance)continue; // valid neighbor depth\n" \
    "   if(abs(tag-rz)>(strict?0.000045:0.00050+0.00005*step))continue;\n" \
    "   if(policy>=3)return 2.0; // depth/semantic checked narrow fringe\n" \
    "   seen|=(1u<<d);\n" \
    "  }\n" \
    " }\n" \
    " // GAP modes only bridge material seams with mirror geometry on both sides.\n" \
    " if(((seen&1u)!=0&&(seen&2u)!=0)||((seen&4u)!=0&&(seen&8u)!=0)||\n" \
    "    ((seen&16u)!=0&&(seen&32u)!=0)||((seen&64u)!=0&&(seen&128u)!=0))return 2.0;\n" \
    " return 0.0;\n" \
    "}\n"

static int world_alloc(UINT w, UINT h){
    if(InterlockedCompareExchange(&world_failed,0,0))return 0;
    if(world_color&&world_motion&&world_depth)return world_w==w&&world_h==h;
    if(!g_device||!w||!h)return 0;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=3;
    HRESULT hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&world_rtvs_heap);
    if(FAILED(hr)||!world_rtvs_heap)goto fail;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc;memset(&desc,0,sizeof(desc));
    desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=w;desc.Height=h;
    desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;
    desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource **resources[3]={&world_color,&world_motion,&world_depth};
    DXGI_FORMAT formats[3]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT};
    UINT rinc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for(UINT i=0;i<3;++i){
        desc.Format=formats[i];
        hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,NULL,&IID_ID3D12Resource,(void**)resources[i]);
        if(FAILED(hr)||!*resources[i])goto fail;
        world_rtvs[i]=cpu_handle(world_rtvs_heap,i,rinc);
        ID3D12Device_CreateRenderTargetView(g_device,*resources[i],NULL,world_rtvs[i]);
    }
    ID3D12Resource_SetName(world_color,L"Azimuth [world] Isolated World NGX Color");
    ID3D12Resource_SetName(world_motion,L"Azimuth [world] Isolated World NGX Motion");
    ID3D12Resource_SetName(world_depth,L"Azimuth [world] Isolated World NGX Depth");
    world_w=w;world_h=h;
    log_msg("FM5 [world] WORLD TRIPLET READY %ux%u R11G11B10/R16G16/R32",w,h);
    return 1;
fail:
    InterlockedExchange(&world_failed,1);
    log_msg("FM5 [world] WORLD TRIPLET ALLOC FAIL hr=0x%08lx; normal DLAA retained",(unsigned long)hr);
    return 0;
}
static int world_pso_ready(void){
    if(world_pso&&fringe_restore_pso&&world_rs)return 1;
    if(InterlockedCompareExchange(&world_failed,0,0)||!g_device)return 0;
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    if(!compile||!serialize){InterlockedExchange(&world_failed,1);if(cm)FreeLibrary(cm);return 0;}
    static const char vs[]="float4 main(uint i:SV_VertexID):SV_POSITION{float2 p=float2((i<<1)&2,i&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char ps[]=
        "// FM5 [world]: a private world-only DLAA input, never presented directly in normal mode.\n"
        "// This does NOT edit the game's native scene or raw mirror layer.\n"
        "Texture2D<float3> Raw : register(t0);\n"
        "Texture2D<float> Mask : register(t1);\n"
        "Texture2D<float> SceneZ : register(t2); // NGX standard depth\n"
        "Texture2D<float2> SceneMV : register(t3); // current -> previous, normalized UV\n"
        "Texture2D<float> MirrorZ : register(t4); // private D32 reverse Z\n"
        "Texture2D<float> SceneClass : register(t5); // class0 = world, other = objects\n"
        "cbuffer Params : register(b0) { float4 cfg; } // x: preview diagnostic\n"
        FRINGE_SHADER_COVERAGE
        "struct Out { float3 color : SV_Target0; float2 motion : SV_Target1; float depth : SV_Target2; };\n"
        "Out main(float4 pos : SV_POSITION) {\n"
        "    int2 q = int2(pos.xy);\n"
        "    uint W,H; Raw.GetDimensions(W,H);\n"
        "    int2 wh = int2(W,H);\n"
        "    Out o;\n"
        "    o.color=Raw.Load(int3(q,0));\n"
        "    o.motion=SceneMV.Load(int3(q,0));\n"
        "    o.depth=SceneZ.Load(int3(q,0));\n"
        "    if(any(q<0) || any(q>=wh))return o;\n"
        "if(cfg.x>1.5)return o; // [cockpit] maskless private input remains unchanged\n"
        "    float cover=fringe_coverage(q,wh);\n"
        "    if(cover<=0.5)return o;\n"
        "// [fringe] extends only confirmed narrow object-depth material seams.\n"
        "    float3 accColor=0;\n"
        "    float2 accMV=0;\n"
        "    float accDepth=0;\n"
        "    float total=0;\n"
        "    static const int2 directions[8]={int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),\n"
        "                                      int2(1,1),int2(-1,1),int2(1,-1),int2(-1,-1)};\n"
        "    // Search visible world around the exact geometry in eight directions.\n"
        "    // This fill exists ONLY behind a mirror and is not a visible road replacement.\n"
        "    [unroll] for(int k=0;k<8;k++) {\n"
        "        [loop] for(int j=0;j<10;j++) {\n"
        "            int distance=1<<j;\n"
        "            int2 s=q+directions[k]*distance;\n"
        "            if(any(s<0)||any(s>=wh))break;\n"
        "            if(Mask.Load(int3(s,0))>=0.5)continue;\n"
        "            if((int)round(SceneClass.Load(int3(s,0))*255.0)!=0)continue;\n"
        "            // Reject any supposed world sample adjacent to mirror coverage.\n"
        "            // This avoids using the unmasked glass/trim strip as backplate.\n"
        "            bool nearMirror=false;\n"
        "            [unroll]for(int nearId=0;nearId<8;nearId++){\n"
        "              int2 sn=s+directions[nearId]*3;\n"
        "              if(all(sn>=0)&&all(sn<wh)&&Mask.Load(int3(sn,0))>=0.5)nearMirror=true;\n"
        "            }\n"
        "            if(nearMirror)continue;\n"
        "            float z=SceneZ.Load(int3(s,0));\n"
        "            // Mirrored foreground is normally much nearer than ground/world.\n"
        "            if(z<=o.depth+0.00005 || z>1.0 || z<0.0)continue;\n"
        "            float weight=rsqrt(1.0+float(distance*distance)*dot(float2(directions[k]),float2(directions[k])));\n"
        "            accColor+=Raw.Load(int3(s,0))*weight;\n"
        "            accMV+=SceneMV.Load(int3(s,0))*weight;\n"
        "            accDepth+=z*weight;\n"
        "            total+=weight;\n"
        "            break;\n"
        "        }\n"
        "    }\n"
        "    if(total>0.00001) {\n"
        "        o.color=accColor/total;\n"
        "        o.motion=accMV/total;\n"
        "        o.depth=accDepth/total;\n"
        "    }\n"
        "    // Diagnostic: green = world samples found, red = no suitable background.\n"
        "    // Non-preview mode never draws these colors to the game.\n"
        "    if(cfg.x>0.5 && cfg.x<1.5) o.color=(total<=0.00001)?float3(0.85,0.01,0.02):\n"
        "       ((cover>1.5)?float3(0.02,0.60,0.85):float3(0.02,0.65,0.04));\n"
        "    return o;\n"
        "}\n";
    static const char restore_ps[]=
        "Texture2D<float3> Raw : register(t0);\n"
        "Texture2D<float> Mask : register(t1);\n"
        "Texture2D<float> SceneZ : register(t2);\n"
        "Texture2D<float2> SceneMV : register(t3);\n"
        "Texture2D<float> MirrorZ : register(t4);\n"
        "Texture2D<float> SceneClass : register(t5);\n"
        "cbuffer Params : register(b0) { float4 cfg; float4 jit; }\n"
        FRINGE_SHADER_COVERAGE
        RAW_BICUBIC_HLSL
        "float4 main(float4 p:SV_POSITION):SV_TARGET {\n"
        " int2 q=int2(p.xy);uint w,h;Raw.GetDimensions(w,h);\n"
        " float cover=fringe_coverage(q,int2(w,h));\n"
        " if(cover<0.5)return float4(0,0,0,0);\n"
        " if(abs(jit.x)+abs(jit.y)<1e-6)return float4(Raw.Load(int3(q,0)),1);\n"
        " return float4(RawBC(q,jit.xy,int2(w,h)),1);\n"
        "}\n";
    ID3DBlob *v=NULL,*p=NULL,*rp=NULL,*e=NULL,*sig=NULL,*se=NULL;
    HRESULT hr=compile(vs,sizeof(vs)-1,"world_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&v,&e);
    if(FAILED(hr)||!v)goto fail;
    if(e){e->lpVtbl->Release(e);e=NULL;}
    hr=compile(ps,sizeof(ps)-1,"world_ps",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&p,&e);
    if(FAILED(hr)||!p)goto fail;
    if(e){e->lpVtbl->Release(e);e=NULL;}
    D3D12_DESCRIPTOR_RANGE range;memset(&range,0,sizeof(range));
    range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=6;
    D3D12_ROOT_PARAMETER roots[2];memset(roots,0,sizeof(roots));
    roots[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[0].DescriptorTable.NumDescriptorRanges=1;roots[0].DescriptorTable.pDescriptorRanges=&range;
    roots[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[1].Constants.ShaderRegister=0;roots[1].Constants.Num32BitValues=8;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));rd.NumParameters=2;rd.pParameters=roots;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&se);
    if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),
        sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&world_rs);
    if(FAILED(hr)||!world_rs)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.pRootSignature=world_rs;
    pd.VS.pShaderBytecode=v->lpVtbl->GetBufferPointer(v);pd.VS.BytecodeLength=v->lpVtbl->GetBufferSize(v);
    pd.PS.pShaderBytecode=p->lpVtbl->GetBufferPointer(p);pd.PS.BytecodeLength=p->lpVtbl->GetBufferSize(p);
    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;
    pd.RTVFormats[1]=DXGI_FORMAT_R16G16_FLOAT;
    pd.RTVFormats[2]=DXGI_FORMAT_R32_FLOAT;
    pd.NumRenderTargets=3;
    for(UINT i=0;i<3;++i)pd.BlendState.RenderTarget[i].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&world_pso);
    if(FAILED(hr)||!world_pso)goto fail;
    hr=compile(restore_ps,sizeof(restore_ps)-1,"fringe_restore",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&rp,&e);
    if(FAILED(hr)||!rp)goto fail;
    if(e){e->lpVtbl->Release(e);e=NULL;}
    pd.PS.pShaderBytecode=rp->lpVtbl->GetBufferPointer(rp);
    pd.PS.BytecodeLength=rp->lpVtbl->GetBufferSize(rp);
    pd.NumRenderTargets=1;
    pd.RTVFormats[1]=DXGI_FORMAT_UNKNOWN;pd.RTVFormats[2]=DXGI_FORMAT_UNKNOWN;
    pd.BlendState.RenderTarget[0].BlendEnable=TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend=D3D12_BLEND_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOp=D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha=D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha=D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha=D3D12_BLEND_OP_ADD;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&fringe_restore_pso);
    if(FAILED(hr)||!fringe_restore_pso)goto fail;
    log_msg("FM5 [fringe] BACKPLATE+RESTORE PSOs READY: matched core/fringe coverage, depth+class gated");
    if(v)v->lpVtbl->Release(v);if(p)p->lpVtbl->Release(p);if(rp)rp->lpVtbl->Release(rp);
    if(e)e->lpVtbl->Release(e);if(sig)sig->lpVtbl->Release(sig);
    if(se)se->lpVtbl->Release(se);FreeLibrary(cm);
    return 1;
fail:
    InterlockedExchange(&world_failed,1);
    log_msg("FM5 [world] BACKPLATE PSO FAIL hr=0x%08lx %.240s; normal DLAA retained",
        (unsigned long)hr,e?(const char*)e->lpVtbl->GetBufferPointer(e):"no shader diagnostic");
    if(v)v->lpVtbl->Release(v);if(p)p->lpVtbl->Release(p);if(rp)rp->lpVtbl->Release(rp);
    if(e)e->lpVtbl->Release(e);if(sig)sig->lpVtbl->Release(sig);
    if(se)se->lpVtbl->Release(se);FreeLibrary(cm);
    return 0;
}
static ID3D12DescriptorHeap *world_inputs(UINT idx){
    if(idx>1)return NULL;
    ID3D12Resource *res[6]={self_hist_color[idx],mirror_mask_tex,self_depth_copy_tex,
                             self_mv_tex,tag_mask_tex,self_hist_class[idx]};
    for(UINT i=0;i<6;++i)if(!res[i])return NULL;
    if(world_srvs_heaps[idx]){
        for(UINT i=0;i<6;++i)if(world_fixed[idx][i]!=res[i]){
            InterlockedExchange(&world_failed,1);
            log_msg("FM5 [world] SOURCE CHANGED: refusing unsafe in-flight descriptor edit");
            return NULL;
        }
        return world_srvs_heaps[idx];
    }
    D3D12_DESCRIPTOR_HEAP_DESC d;memset(&d,0,sizeof(d));
    d.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;d.NumDescriptors=6;
    d.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&d,&IID_ID3D12DescriptorHeap,(void**)&heap))||!heap)return NULL;
    world_srv_inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    DXGI_FORMAT fmts[6]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R32_FLOAT,
                        DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R8_UNORM};
    for(UINT i=0;i<6;++i){
        D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
        v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;v.Format=fmts[i];
        ID3D12Device_CreateShaderResourceView(g_device,res[i],&v,cpu_handle(heap,i,world_srv_inc));
        world_fixed[idx][i]=res[i];
    }
    world_srvs_heaps[idx]=heap;
    log_msg("FM5 [world] STATIC INPUT HEAP READY raw_index=%u",idx);
    return heap;
}
static int world_prepare(ID3D12GraphicsCommandList *cl,const ListState *s,
    ID3D12Resource *color,ID3D12Resource *motion,ID3D12Resource *depth,LONG64 seq){
    LONG mode=InterlockedCompareExchange(&world_mode,0,0);
    if(!mode||!view_mirror_isolated()||
       InterlockedCompareExchange64(&view_transition_resolve,0,0)==seq)return 0;
    int valid=cl&&s&&color==scene_color&&motion==self_mv_tex&&depth==self_depth_copy_tex&&
        InterlockedCompareExchange(&active_resolve_role,0,0)==ROLE_RESOLVE_2F4S&&
        (InterlockedCompareExchange(&final_route_native_fresh_2f4s,0,0)||rear_mask_recovery())&&
        !self_final_view_camera_active&&
        self_hist_valid&&self_last_color_id==seq&&
        mirror_mask_tex&&tag_mask_tex&&
        (cockpit_rear_mode()!=0||
         (InterlockedCompareExchange64(&mirror_mask_hint,0,0)==seq&&
          InterlockedCompareExchange64(&tag_mask_hint,0,0)==seq&&
          InterlockedCompareExchange64(&valid_depth_seq,0,0)==seq))&&
        (InterlockedCompareExchange(&mirror_mask_select,0,0)==5||
         InterlockedCompareExchange(&mirror_mask_select,0,0)==0);
    if(!valid){
        if(view_current()!=1 && view_mirror_isolated()){
            LONG64 missed=InterlockedIncrement64(&rear_cockpit_mask_misses);
            if(missed<=6||(missed%180)==0)
                log_msg("FM5 [rear] T34 UNISOLATED n=%lld seq=%lld mask=%lld tag=%lld depth=%lld raw=%lld nativeMV=%ld photo=%d role=%ld; world K retained, no false isolation claim",
                    missed,seq,InterlockedCompareExchange64(&mirror_mask_hint,0,0),
                    InterlockedCompareExchange64(&tag_mask_hint,0,0),
                    InterlockedCompareExchange64(&valid_depth_seq,0,0),
                    self_last_color_id,InterlockedCompareExchange(&final_route_native_fresh_2f4s,0,0),
                    self_final_view_camera_active,InterlockedCompareExchange(&active_resolve_role,0,0));
        }
        LONG64 n=InterlockedIncrement64(&world_skips);
        if(n<=5||(n%300)==0)
            log_msg("FM5 [world] SAFE FALLBACK n=%lld resolve=%lld mask=%lld tag=%lld depth=%lld src=%lld role=%ld",
                n,seq,InterlockedCompareExchange64(&mirror_mask_hint,0,0),
                InterlockedCompareExchange64(&tag_mask_hint,0,0),
                InterlockedCompareExchange64(&valid_depth_seq,0,0),self_last_color_id,
                InterlockedCompareExchange(&active_resolve_role,0,0));
        return 0;
    }
    /* 139: maskless path does not consume tag mask compositor or mask heap SRV heap.
       Keep the raw frame and all six world descriptor resources intact. */
    int g19lean=cockpit_rear_mode()==139;
    if(!world_alloc(self_mv_w,self_mv_h)||!world_pso_ready()||
       (!g19lean&&(!tag_mask_make_comp_pso()||
          !mask_heap_for(self_hist_color[self_hist_index^1u]))))return 0;
    UINT rawidx=self_hist_index^1u;
    ID3D12DescriptorHeap *heap=world_inputs(rawidx);
    if(!heap)return 0;
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_DEPTH_WRITE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,world_color,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,world_motion,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,world_depth,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    real_SetDescriptorHeaps(cl,1,&heap);
    real_SetGraphicsRootSignature(cl,world_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(heap,0,world_srv_inc));
    int g12mode=cockpit_rear_mode();
    LONG framePolicy=7;
    InterlockedExchange(&fringe_mode,framePolicy);
    InterlockedExchange(&mirror_frame_mode,InterlockedCompareExchange(&mirror_aa_mode,0,0));
    /* the stable private world triplet is byte-for-byte identical across
       all new modes. The current-frame raw/NGX comparison occurs at commit. */
    float classPolicy=0.0f;
    float cfg[4]={g12mode?2.0f:(mode==1?1.0f:0.0f),
                  (float)framePolicy,0.0f,classPolicy};
    real_SetGraphicsRoot32BitConstants(cl,1,4,cfg,0);
    real_SetPipelineState(cl,world_pso);
    real_OMSetRenderTargets(cl,3,world_rtvs,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)world_w,(float)world_h,0,1};
    D3D12_RECT sc={0,0,(LONG)world_w,(LONG)world_h};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    transition(cl,world_color,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,world_motion,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,world_depth,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_DEPTH_WRITE);
    restore_game_graphics_state(cl,s);
    if(rear_mask_recovery() &&
       !InterlockedCompareExchange(&final_route_native_fresh_2f4s,0,0)){
        LONG64 recovered=InterlockedIncrement64(&rear_recovered_world_frames);
        if(recovered<=6||(recovered%300)==0)
            log_msg("FM5 [rear] COCKPIT WORLD ISOLATED recovered=%lld seq=%lld T34=only T16=world",
                recovered,seq);
    }
    LONG64 n=InterlockedIncrement64(&world_draws);
    if(n<=5||(n%300)==0)
       log_msg("FM5 [world] PRIVATE WORLD INPUT n=%lld seq=%lld mode=%s color=%p mv=%p depth=%p raw_index=%u (coverage quality requires preview)",
          n,seq,"WORLD TRIPLET + RAW MIRRORS",(void*)world_color,(void*)world_motion,(void*)world_depth,rawidx);
    return 1;
}
/* post-NGX match. Uses the SAME fringe_coverage HLSL as the world input,
   so no reflection or trim pixels can be isolated before NGX yet missed after.
   All resource transitions restore original states, including a non-RT scene. */
static int fringe_restore(ID3D12GraphicsCommandList *cl,const ListState *s,
    ID3D12Resource *scene,D3D12_RESOURCE_STATES state,UINT rawidx){
    if(!cl||!s||!scene||!fringe_restore_pso||!mirror_mask_rtv_heap||rawidx>1)return 0;
    ID3D12DescriptorHeap *heap=world_inputs(rawidx);
    if(!heap)return 0;
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_DEPTH_WRITE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,state,D3D12_RESOURCE_STATE_RENDER_TARGET);
    real_SetDescriptorHeaps(cl,1,&heap);
    real_SetGraphicsRootSignature(cl,world_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(heap,0,world_srv_inc));
    float cfg[4]={0,(float)InterlockedCompareExchange(&fringe_mode,0,0),
        0.0f,0};
    float jit8[8]={cfg[0],cfg[1],cfg[2],cfg[3],0,0,0,0};
    {float jx,jy;mirror_unjit_offset(&jx,&jy);jit8[4]=jx;jit8[5]=jy;}
    real_SetGraphicsRoot32BitConstants(cl,1,8,jit8,0);
    real_SetPipelineState(cl,fringe_restore_pso);
    ID3D12Device_CreateRenderTargetView(g_device,scene,NULL,mirror_mask_comp_rtv);
    real_OMSetRenderTargets(cl,1,&mirror_mask_comp_rtv,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)world_w,(float)world_h,0,1};
    D3D12_RECT sc={0,0,(LONG)world_w,(LONG)world_h};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,D3D12_RESOURCE_STATE_RENDER_TARGET,state);
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_DEPTH_WRITE);
    restore_game_graphics_state(cl,s);
    static volatile LONG64 calls=0;
    LONG64 n=InterlockedIncrement64(&calls);
    if(n<=5||(n%300)==0)
        log_msg("FM5 [fringe] MATCHED MIRROR RESTORE n=%lld fringe=%s raw_idx=%u depth+stencil guarded",
           n,"OCCLUSION GAP3",rawidx);
    return 1;
}
/* ---- Chase-view car pass (Ctrl+Shift+F4) ----
   The CNN presets (E/F) carry the car's colour into road pixels that were just uncovered next to it.
   Here the frame is split before DLAA: the WORLD input has every object pixel (stencil class != 0) filled with the
   nearest road pixel's colour/motion/depth, and the CAR input has the objects with their surroundings extended
   from the object edge. Each goes through its own NGX feature with its own history, and the results are
   composited by class. Road history therefore never sees the car. */
static volatile LONG car_pass_mode=3; /* default: car pass with preset F for the car (CNN presets, chase view) */
#define CAR_PASS_N 5
static ID3D12Resource *cp_tex[6];
static ID3D12DescriptorHeap *cp_rtv_heap,*cp_comp_srv[4];
static D3D12_CPU_DESCRIPTOR_HANDLE cp_rtv[6];
static ID3D12RootSignature *cp_comp_rs;
static UINT cp_inc;
static D3D12_CPU_DESCRIPTOR_HANDLE cp_scene_rtv;
static UINT cp_srv_inc(void){if(!cp_inc&&g_device)cp_inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);return cp_inc;}
static ID3D12PipelineState *cp_split_pso,*cp_comp_pso;
/* World fill + disocclusion fade. The WORLD feature never sees the car, but its input has the car's area filled.
   Temporal fill: the car's area gets last frame's world result moved along the road motion, so it moves like road.
   Fade: road that comes out from behind the car can still inherit stale CNN history for a few frames (grey car-shaped
   ghost), and the CNN presets do not reject it. Every pixel keeps an age: frames since it was last covered by the
   car, carried along with the road motion. Freshly uncovered pixels show the raw (un-DLAA'd) image, fading to the
   world DLAA result over N frames, so the stale history is never shown. */
#define CP_FADE_FRAMES 6
/* Only the player's car uses the car feature; opponents stay in the world input with their own colour and
   motion, like preset M. Distant opponents were a few pixels in the car feature, and blending their edges with
   the filled world hole every frame hurt AA on them. */
static ID3D12Resource *cp_prevw;     /* copy of last frame's world DLAA output */
static LONG64 cp_prevw_rs=-1;
static ID3D12Resource *cp_age[2];
static ID3D12DescriptorHeap *cp_age_rtv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE cp_age_rtv[2];
static LONG64 cp_age_last_rs=-1;
static volatile LONG cp_fail;
static UINT cp_w,cp_h;
static ID3D12Resource *cp_comp_res[4][8];
static int cp_init(UINT w,UINT h){
    if(cp_split_pso&&cp_comp_pso&&cp_tex[0]&&cp_w==w&&cp_h==h)return 1;
    if(InterlockedCompareExchange(&cp_fail,0,0)||!g_device||!world_rs)return 0;
    if(cp_split_pso&&(cp_w!=w||cp_h!=h))return 0; /* resolution change: keep it simple, fall back */
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *vb=NULL,*sb=NULL,*cb=NULL,*e=NULL,*sig=NULL,*se=NULL;
    HRESULT hr=E_FAIL;
    if(!compile||!serialize)goto fail;
    static const char vs[]="float4 main(uint i:SV_VertexID):SV_POSITION{float2 p=float2((i<<1)&2,i&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char split_ps[]=
        "Texture2D<float3> Raw : register(t0);\n"
        "Texture2D<float3> S1 : register(t1);\n" /* car shadow drawn on white */
        "Texture2D<float> Z : register(t2);\n"
        "Texture2D<float2> MV : register(t3);\n"
        "Texture2D<float3> PrevW : register(t4);\n" /* last frame's world DLAA output (temporal fill) */
        "Texture2D<float> Cls : register(t5);\n"
        "cbuffer P : register(b0) { float4 cfg; float4 cfg2; }\n" /* cfg.x car shadow valid, cfg.y shadow threshold, cfg.z temporal fill */
        "static const int2 dirs[8]={int2(0,1),int2(-1,0),int2(1,0),int2(0,-1),int2(-1,1),int2(1,1),int2(-1,-1),int2(1,-1)};\n"
        /* cfg.w = player car class: only the player's car (and mirror/marker ids >= 26) goes through the car
           feature; opponents stay in the world input with their own colour and motion, exactly like preset M.
           0 = unknown or the old all-objects mode. */
        "bool isobj(int2 p){float k=Cls.Load(int3(p,0));if(cfg.w<0.5)return k>0.001;uint id=(uint)round(k*255.0);\n"
        " return id>=253u||id==(uint)round(cfg.w);}\n"
        "bool issh(int2 p){if(cfg.x<0.5)return false;\n"
        " return dot(1.0-S1.Load(int3(p,0)),1.0/3.0)>cfg.y;}\n"
        "bool incar(int2 p){return isobj(p)||issh(p);}\n"
        "bool nearcar(int2 q,int maxR,int2 mx,out int2 hit){\n"
        " hit=q;\n"
        " [loop]for(int r=1;r<=maxR;++r){\n"
        "  [unroll]for(int i=0;i<8;++i){\n"
        "   int2 p=q+dirs[i]*r;\n"
        "   if(p.x<0||p.y<0||p.x>mx.x||p.y>mx.y)continue;\n"
        "   if(incar(p)){hit=p;return true;}\n"
        "  }\n"
        " }\n"
        " return false;\n"
        "}\n"
        "bool nearest(int2 q,bool wantObj,int maxR,int stp,int2 mx,out int2 hit){\n"
        " hit=q;\n"
        " [loop]for(int r=stp;r<=maxR;r+=stp){\n"
        "  [unroll]for(int i=0;i<8;++i){\n"
        "   int2 p=q+dirs[i]*r;\n"
        "   if(p.x<0||p.y<0||p.x>mx.x||p.y>mx.y)continue;\n"
        "   if(isobj(p)==wantObj){hit=p;return true;}\n"
        "  }\n"
        " }\n"
        " return false;\n"
        "}\n"
        "struct Out{float3 wc:SV_Target0;float2 wm:SV_Target1;float wz:SV_Target2;float3 cc:SV_Target3;float2 cm:SV_Target4;float cz:SV_Target5;};\n"
        "Out main(float4 pos:SV_POSITION){\n"
        " Out o;int2 q=int2(pos.xy);uint w,h;Raw.GetDimensions(w,h);int2 mx=int2((int)w-1,(int)h-1);\n"
        " float3 col=Raw.Load(int3(q,0));float2 mv=MV.Load(int3(q,0));float z=Z.Load(int3(q,0));\n"
        " o.wc=col;o.wm=mv;o.wz=z;o.cc=col;o.cm=mv;o.cz=z;\n"
        " int2 hit;\n"
        " if(isobj(q)){\n"
        "  bool got=nearest(q,false,96,3,mx,hit);\n"
        "  if(!got)got=nearest(q,false,720,24,mx,hit);\n"
        "  if(got){o.wc=Raw.Load(int3(hit,0));o.wm=MV.Load(int3(hit,0));o.wz=Z.Load(int3(hit,0));\n"
        /* temporal fill: carry last frame's world result along the road motion, so the road under the car keeps
           moving like road (what slid under the front of the car comes out at the back) instead of being a
           per-frame copy of the nearest pixel that the CNN history smears into a grey car shape */
        "   if(cfg.z>0.5){int2 pp=int2(floor(float2(q)+0.5+o.wm*float2(w,h)));\n"
        "    if(pp.x>=0&&pp.y>=0&&pp.x<=mx.x&&pp.y<=mx.y)o.wc=PrevW.Load(int3(pp,0));}}\n"
        "  else{o.wc=float3(0.045,0.045,0.05);o.wm=float2(0,0);}\n"
        " }else if(!issh(q)){\n" /* car shadow pixels keep their own (already shadowed) colour in the car input */
        "  if(nearcar(q,6,mx,hit)){o.cc=Raw.Load(int3(hit,0));o.cm=MV.Load(int3(hit,0));o.cz=Z.Load(int3(hit,0));}\n"
        "  else{o.cc=float3(0.02,0.02,0.02);o.cm=float2(0,0);o.cz=1.0;}\n"
        " }\n"
        " return o;\n"
        "}\n";
    static const char comp_ps[]=
        "Texture2D<float3> W : register(t0);\n"
        "Texture2D<float3> C : register(t1);\n"
        "Texture2D<float> K : register(t2);\n"
        "Texture2D<float3> S1 : register(t3);\n"
        "Texture2D<float3> S0 : register(t4);\n"
        "Texture2D<float3> Raw : register(t5);\n"   /* raw scene colour (DLAA input) */
        "Texture2D<float2> MV : register(t6);\n"    /* world (road) motion, current->previous, UV units */
        "Texture2D<float> AgeP : register(t7);\n"   /* last frame's age (frames since car / 64) */
        /* cfg.xy car edge smoothing, cfg.z car shadow valid, cfg.w player car class (0 = all objects); cfg2.xy shadow strength where the car
           feature starts / fully takes over; cfg2.z fade frames (0 off), cfg2.w previous age valid */
        "cbuffer P : register(b0) { float4 cfg; float4 cfg2; }\n"
        "struct CO{float4 c:SV_Target0;float age:SV_Target1;};\n"
        "float sd(int2 p){if(cfg.z<0.5)return 0;uint w,h;S1.GetDimensions(w,h);\n"
        " if(p.x<0||p.y<0||p.x>=(int)w||p.y>=(int)h)return 0;\n"
        " return saturate(max(dot(1.0-S1.Load(int3(p,0)),1.0/3.0),dot(S0.Load(int3(p,0)),1.0/3.0)));}\n"
        /* cfg.w = player car class (see split shader) */
        "bool kc(int2 p){float k=K.Load(int3(p,0));if(cfg.w<0.5)return k>0.001;\n"
        " uint id=(uint)round(k*255.0);return id>=253u||id==(uint)round(cfg.w);}\n"
        "bool km(int2 p){return kc(p)||sd(p)>cfg2.x;}\n"
        "CO main(float4 pos:SV_POSITION){\n"
        " CO o;int2 q=int2(pos.xy);uint dw,dh;K.GetDimensions(dw,dh);\n"
        " bool car=kc(q);\n"
        " float agef=64.0;\n"
        " if(car)agef=0;\n"
        " else if(cfg2.w>0.5){int2 p=int2(floor(float2(q)+0.5+MV.Load(int3(q,0))*float2(dw,dh)));\n"
        "  if(p.x>=0&&p.y>=0&&p.x<(int)dw&&p.y<(int)dh)agef=min(AgeP.Load(int3(p,0))*64.0+1.0,64.0);}\n"
        " o.age=agef/64.0;\n"
        " float fr=(cfg2.z>0.5&&!car)?1.0-saturate((agef-1.0)/cfg2.z):0;\n" /* 1 = just uncovered: raw */
        " float3 c=lerp(W.Load(int3(q,0)),Raw.Load(int3(q,0)),fr);\n"
        " if(car){\n"
        "  int R=(int)cfg.x;float a=1;\n"
        "  if(R>0){float n=0,t=0;[loop]for(int y=-R;y<=R;++y){[loop]for(int x=-R;x<=R;++x){n+=km(q+int2(x,y))?1.0:0.0;t+=1.0;}}\n"
        "   a=cfg.y+(1.0-cfg.y)*smoothstep(0.22,0.89,n/t);}\n"
        "  c=lerp(c,C.Load(int3(q,0)),a);\n"
        " }else{\n"
        "  c=lerp(c,C.Load(int3(q,0)),smoothstep(cfg2.x,cfg2.y,sd(q)));\n" /* car shadow crossfade */
        " }\n"
        " o.c=float4(c,1);return o;\n"
        "}\n";
    hr=compile(vs,sizeof(vs)-1,"cp_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&vb,&e);
    if(FAILED(hr)||!vb)goto fail;
    if(e){e->lpVtbl->Release(e);e=NULL;}
    hr=compile(split_ps,sizeof(split_ps)-1,"cp_split",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&sb,&e);
    if(FAILED(hr)||!sb){if(e)log_msg("FM5 [car pass] SPLIT SHADER ERROR: %s",(const char*)e->lpVtbl->GetBufferPointer(e));goto fail;}
    if(e){e->lpVtbl->Release(e);e=NULL;}
    hr=compile(comp_ps,sizeof(comp_ps)-1,"cp_comp",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&cb,&e);
    if(FAILED(hr)||!cb){if(e)log_msg("FM5 [car pass] COMPOSITE SHADER ERROR: %s",(const char*)e->lpVtbl->GetBufferPointer(e));goto fail;}
    if(e){e->lpVtbl->Release(e);e=NULL;}
    /* composite root signature: 8 SRVs (world, car, class, car shadow on white/black, raw, motion, age) */
    D3D12_DESCRIPTOR_RANGE range;memset(&range,0,sizeof(range));
    range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=8;
    D3D12_ROOT_PARAMETER rp[2];memset(rp,0,sizeof(rp));
    rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[0].DescriptorTable.NumDescriptorRanges=1;rp[0].DescriptorTable.pDescriptorRanges=&range;
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].Constants.ShaderRegister=0;rp[1].Constants.RegisterSpace=0;rp[1].Constants.Num32BitValues=8;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));rd.NumParameters=2;rd.pParameters=rp;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&se);
    if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),sig->lpVtbl->GetBufferSize(sig),
        &IID_ID3D12RootSignature,(void**)&cp_comp_rs);
    if(FAILED(hr)||!cp_comp_rs)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.VS.pShaderBytecode=vb->lpVtbl->GetBufferPointer(vb);pd.VS.BytecodeLength=vb->lpVtbl->GetBufferSize(vb);
    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    /* split: six render targets, no blending */
    pd.pRootSignature=world_rs;
    pd.PS.pShaderBytecode=sb->lpVtbl->GetBufferPointer(sb);pd.PS.BytecodeLength=sb->lpVtbl->GetBufferSize(sb);
    pd.NumRenderTargets=6;
    pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;pd.RTVFormats[1]=DXGI_FORMAT_R16G16_FLOAT;pd.RTVFormats[2]=DXGI_FORMAT_R32_FLOAT;
    pd.RTVFormats[3]=DXGI_FORMAT_R11G11B10_FLOAT;pd.RTVFormats[4]=DXGI_FORMAT_R16G16_FLOAT;pd.RTVFormats[5]=DXGI_FORMAT_R32_FLOAT;
    for(UINT i=0;i<6;++i)pd.BlendState.RenderTarget[i].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&cp_split_pso);
    if(FAILED(hr)||!cp_split_pso)goto fail;
    /* composite: scene colour (overwrite) + disocclusion age */
    pd.pRootSignature=cp_comp_rs;
    pd.PS.pShaderBytecode=cb->lpVtbl->GetBufferPointer(cb);pd.PS.BytecodeLength=cb->lpVtbl->GetBufferSize(cb);
    pd.NumRenderTargets=2;pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;pd.RTVFormats[1]=DXGI_FORMAT_R8_UNORM;
    for(UINT i=2;i<8;++i)pd.RTVFormats[i]=DXGI_FORMAT_UNKNOWN;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&cp_comp_pso);
    if(FAILED(hr)||!cp_comp_pso)goto fail;
    /* textures */
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=7;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&cp_rtv_heap);
    if(FAILED(hr)||!cp_rtv_heap)goto fail;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td;memset(&td,0,sizeof(td));td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width=w;td.Height=h;td.DepthOrArraySize=1;td.MipLevels=1;td.SampleDesc.Count=1;
    td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    DXGI_FORMAT tf[6]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT,
                       DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT};
    UINT inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for(UINT i=0;i<6;++i){
        td.Format=tf[i];
        hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,NULL,&IID_ID3D12Resource,(void**)&cp_tex[i]);
        if(FAILED(hr)||!cp_tex[i])goto fail;
        cp_rtv[i]=cpu_handle(cp_rtv_heap,i,inc);
        ID3D12Device_CreateRenderTargetView(g_device,cp_tex[i],NULL,cp_rtv[i]);
        if(i==5)cp_scene_rtv=cpu_handle(cp_rtv_heap,6,inc);
    }
    /* previous world output for the temporal fill */
    td.Format=DXGI_FORMAT_R11G11B10_FLOAT;
    hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,NULL,&IID_ID3D12Resource,(void**)&cp_prevw);
    if(FAILED(hr)||!cp_prevw)goto fail;
    ID3D12Resource_SetName(cp_prevw,L"Azimuth [car pass] Previous World Output");
    /* disocclusion age ping-pong (composite writes one, reads the other) */
    {
        D3D12_DESCRIPTOR_HEAP_DESC ah;memset(&ah,0,sizeof(ah));ah.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;ah.NumDescriptors=2;
        hr=ID3D12Device_CreateDescriptorHeap(g_device,&ah,&IID_ID3D12DescriptorHeap,(void**)&cp_age_rtv_heap);
        if(FAILED(hr)||!cp_age_rtv_heap)goto fail;
        td.Format=DXGI_FORMAT_R8_UNORM;
        for(UINT i=0;i<2;++i){
            hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,NULL,&IID_ID3D12Resource,(void**)&cp_age[i]);
            if(FAILED(hr)||!cp_age[i])goto fail;
            cp_age_rtv[i]=cpu_handle(cp_age_rtv_heap,i,inc);
            ID3D12Device_CreateRenderTargetView(g_device,cp_age[i],NULL,cp_age_rtv[i]);
        }
        ID3D12Resource_SetName(cp_age[0],L"Azimuth [car pass] Disocclusion Age A");
        ID3D12Resource_SetName(cp_age[1],L"Azimuth [car pass] Disocclusion Age B");
    }
    /* car shadow targets, same format as the scene colour the shadow PSO renders to. Not fatal: without them the
       car pass runs as in 0.3.0. */
    {
        D3D12_DESCRIPTOR_HEAP_DESC sh;memset(&sh,0,sizeof(sh));sh.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;sh.NumDescriptors=2;
        ID3D12Resource *t[2]={NULL,NULL};
        int good=SUCCEEDED(ID3D12Device_CreateDescriptorHeap(g_device,&sh,&IID_ID3D12DescriptorHeap,(void**)&cs_rtv_heap))&&cs_rtv_heap;
        td.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        for(UINT i=0;good&&i<2;++i)
            good=SUCCEEDED(ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,NULL,&IID_ID3D12Resource,(void**)&t[i]))&&t[i];
        if(good){
            for(UINT i=0;i<2;++i){
                cs_rtv[i]=cpu_handle(cs_rtv_heap,i,inc);
                ID3D12Device_CreateRenderTargetView(g_device,t[i],NULL,cs_rtv[i]);
            }
            ID3D12Resource_SetName(t[0],L"Azimuth [car shadow] Shadow on White");
            ID3D12Resource_SetName(t[1],L"Azimuth [car shadow] Shadow on Black");
            cs_tex[0]=t[0];cs_tex[1]=t[1];
            log_msg("FM5 [car shadow] READY %ux%u: car shadow goes through the car pass",w,h);
        }else{
            for(UINT i=0;i<2;++i)if(t[i])ID3D12Resource_Release(t[i]);
            log_msg("FM5 [car shadow] INIT FAILED; car shadow stays in the world pass");
        }
        hr=S_OK;
    }
    cp_w=w;cp_h=h;
    log_msg("FM5 [car pass] READY %ux%u: world/car split, independent car DLAA history",w,h);
    if(vb)vb->lpVtbl->Release(vb);if(sb)sb->lpVtbl->Release(sb);if(cb)cb->lpVtbl->Release(cb);
    if(sig)sig->lpVtbl->Release(sig);if(se)se->lpVtbl->Release(se);if(cm)FreeLibrary(cm);
    return 1;
fail:
    InterlockedExchange(&cp_fail,1);
    log_msg("FM5 [car pass] INIT FAILED hr=0x%08lx; normal DLAA used",(unsigned long)hr);
    if(e)e->lpVtbl->Release(e);if(sig)sig->lpVtbl->Release(sig);if(se)se->lpVtbl->Release(se);
    if(vb)vb->lpVtbl->Release(vb);if(sb)sb->lpVtbl->Release(sb);if(cb)cb->lpVtbl->Release(cb);if(cm)FreeLibrary(cm);
    return 0;
}
/* one heap per (raw source path, history index): the raw source differs between the scene and private-world paths */
static ID3D12DescriptorHeap *cp_comp_inputs(UINT rawidx,int use_world,ID3D12Resource *raw){
    UINT k=(use_world?2u:0u)+rawidx;
    ID3D12Resource *res[8]={cp_tex[0],dlss_car_output(),self_hist_class[rawidx],cs_tex[0],cs_tex[1],
                            raw,cp_tex[1],cp_age[rawidx^1u]};
    for(UINT i=0;i<3;++i)if(!res[i])return NULL; /* [3],[4] may be null: null SRVs, unused while cfg.z=0 */
    for(UINT i=5;i<8;++i)if(!res[i])return NULL;
    if(cp_comp_srv[k]){
        for(UINT i=0;i<8;++i)if(cp_comp_res[k][i]!=res[i])return NULL;
        return cp_comp_srv[k];
    }
    D3D12_DESCRIPTOR_HEAP_DESC d;memset(&d,0,sizeof(d));
    d.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;d.NumDescriptors=8;d.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&d,&IID_ID3D12DescriptorHeap,(void**)&heap))||!heap)return NULL;
    DXGI_FORMAT f[8]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R8_UNORM,
                      DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R11G11B10_FLOAT,
                      DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R8_UNORM};
    for(UINT i=0;i<8;++i){
        D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
        v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;v.Format=f[i];
        ID3D12Device_CreateShaderResourceView(g_device,res[i],&v,cpu_handle(heap,i,cp_inc));
        cp_comp_res[k][i]=res[i];
    }
    cp_comp_srv[k]=heap;
    return heap;
}
/* Returns 1 when the split DLAA ran and its composite is in `scene`; 0 when nothing was changed (caller runs the
   normal DLAA). -1 when the car feature ran but the world feature failed. */
static ID3D12DescriptorHeap *cp_world_srv[2];
static ID3D12Resource *cp_world_res[2][4];
/* Source heap when the private world triplet (world_color/depth/motion) is the DLAA input, as in chase with the
   mirror isolation active: t0 colour, t2 depth, t3 motion, t5 class; t1 car shadow on white, t4 previous world output. */
static ID3D12DescriptorHeap *cp_world_inputs(UINT rawidx){
    ID3D12Resource *res[4]={world_color,world_depth,world_motion,self_hist_class[rawidx]};
    for(UINT i=0;i<4;++i)if(!res[i])return NULL;
    if(cp_world_srv[rawidx]){
        for(UINT i=0;i<4;++i)if(cp_world_res[rawidx][i]!=res[i])return NULL;
        return cp_world_srv[rawidx];
    }
    D3D12_DESCRIPTOR_HEAP_DESC d;memset(&d,0,sizeof(d));
    d.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;d.NumDescriptors=6;d.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&d,&IID_ID3D12DescriptorHeap,(void**)&heap))||!heap)return NULL;
    ID3D12Resource *slot[6]={res[0],cs_tex[0],res[1],res[2],cp_prevw,res[3]}; /* t1 car shadow, t4 previous world output */
    DXGI_FORMAT f[6]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R32_FLOAT,
                      DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R8_UNORM};
    for(UINT i=0;i<6;++i){
        D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
        v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;v.Format=f[i];
        ID3D12Device_CreateShaderResourceView(g_device,slot[i],&v,cpu_handle(heap,i,cp_inc));
    }
    for(UINT i=0;i<4;++i)cp_world_res[rawidx][i]=res[i];
    cp_world_srv[rawidx]=heap;
    return heap;
}

/* Source heap for the plain (non-world) path: raw colour, depth, motion and class straight from the self-MV
   resources, independent of the mirror/world isolation system (which is bypassed in chase for the CNN presets). */
static ID3D12DescriptorHeap *cp_scene_srv[2];
static ID3D12Resource *cp_scene_res[2][4];
static ID3D12DescriptorHeap *cp_scene_inputs(UINT rawidx){
    ID3D12Resource *res[4]={self_hist_color[rawidx],self_depth_copy_tex,self_mv_tex,self_hist_class[rawidx]};
    for(UINT i=0;i<4;++i)if(!res[i])return NULL;
    if(cp_scene_srv[rawidx]){
        for(UINT i=0;i<4;++i)if(cp_scene_res[rawidx][i]!=res[i])return NULL;
        return cp_scene_srv[rawidx];
    }
    D3D12_DESCRIPTOR_HEAP_DESC d;memset(&d,0,sizeof(d));
    d.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;d.NumDescriptors=6;d.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&d,&IID_ID3D12DescriptorHeap,(void**)&heap))||!heap)return NULL;
    ID3D12Resource *slot[6]={res[0],cs_tex[0],res[1],res[2],cp_prevw,res[3]}; /* t1 car shadow, t4 previous world output */
    DXGI_FORMAT f[6]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R32_FLOAT,
                      DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R8_UNORM};
    for(UINT i=0;i<6;++i){
        D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
        v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;v.Format=f[i];
        ID3D12Device_CreateShaderResourceView(g_device,slot[i],&v,cpu_handle(heap,i,cp_srv_inc()));
    }
    for(UINT i=0;i<4;++i)cp_scene_res[rawidx][i]=res[i];
    cp_scene_srv[rawidx]=heap;
    return heap;
}
static int car_pass_run(ID3D12GraphicsCommandList *cl,const ListState *s,ID3D12Resource *scene,
    D3D12_RESOURCE_STATES scene_state,int use_world,UINT rawidx,int depth_inverted){
    LONG mode=InterlockedCompareExchange(&car_pass_mode,0,0);
    if(mode<=0||mode>=CAR_PASS_N||!cl||!s||!scene||rawidx>1||!dlss_car_available())return 0;
    /* Never compile shaders on the game's render thread: the 2.4 s world_pso_ready() compile here was the
       black screen at the first race countdown. The prewarm worker (started in the menu) does it; until it is
       done the car pass simply stays off for those frames. */
    if(InterlockedCompareExchange(&view_prewarm_state,0,0)!=2){view_start_prewarm(self_mv_w,self_mv_h);return 0;}
    if(!world_pso_ready())return 0;
    cp_srv_inc();
    D3D12_RESOURCE_DESC sd;scene->lpVtbl->GetDesc(scene,&sd);
    if(sd.Format!=DXGI_FORMAT_R11G11B10_FLOAT||sd.SampleDesc.Count!=1)return 0;
    UINT w=(UINT)sd.Width,h=sd.Height;
    /* cp_init first: it creates the car shadow targets the source heaps reference (t1/t4). */
    if(!cp_init(w,h))return 0;
    ID3D12DescriptorHeap *heap=use_world?cp_world_inputs(rawidx):cp_scene_inputs(rawidx);
    if(!heap||!self_hist_class[rawidx])return 0;
    /* car shadow: only when this resolve's native shadow draws were captured */
    int cs_on=cs_tex[0]&&cs_tex[1]&&
              InterlockedCompareExchange64(&cs_cap_rs,0,0)==InterlockedCompareExchange64(&resolve_seq,0,0);
    /* 1) split */
    for(UINT i=0;i<6;++i)transition(cl,cp_tex[i],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    real_SetDescriptorHeaps(cl,1,&heap);
    real_SetGraphicsRootSignature(cl,world_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(heap,0,cp_inc));
    int tfill=cp_prevw_rs==InterlockedCompareExchange64(&resolve_seq,0,0)-1;
    LONG pcls=g_player_cls;
    if(pcls<0||pcls>=SELF_OBJ_CLASSES)pcls=0; /* 0 = all cars (player class unknown) */
    float split_cfg[8]={cs_on?1.0f:0.0f,CS_BLEND_LO,tfill?1.0f:0.0f,(float)pcls,0,0,0,0};
    real_SetGraphicsRoot32BitConstants(cl,1,8,split_cfg,0);
    real_SetPipelineState(cl,cp_split_pso);
    real_OMSetRenderTargets(cl,6,cp_rtv,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)w,(float)h,0,1};
    D3D12_RECT sc={0,0,(LONG)w,(LONG)h};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    for(UINT i=0;i<6;++i)transition(cl,cp_tex[i],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    restore_game_graphics_state(cl,s);
    /* 2) car feature first: jitter has not advanced yet, so it shares this frame's jitter with the world feature */
    int preset=dlss_aux_preset(); /* the car always renders in preset F */
    if(!dlss_run_car(cl,cp_tex[3],cp_tex[5],cp_tex[4],w,h,depth_inverted,preset))return 0;
    /* 3) world feature on the split world input (result lands in cp_tex[0]); mode 4 = diagnostic, no DLAA at all */
    int ok=dlss_run(cl,cp_tex[0],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    cp_tex[2],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    cp_tex[1],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    NULL,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    NULL,D3D12_RESOURCE_STATE_RENDER_TARGET,
                    NULL,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,depth_inverted);
    if(!ok){cp_prevw_rs=-1;return -1;}
    /* keep this frame's world result for next frame's temporal fill */
    transition(cl,cp_tex[0],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(cl,cp_prevw,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
    cl->lpVtbl->CopyResource(cl,cp_prevw,cp_tex[0]);
    transition(cl,cp_prevw,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,cp_tex[0],D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cp_prevw_rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    /* 4) composite by class into the scene */
    ID3D12Resource *rawsrc=use_world?world_color:self_hist_color[rawidx];
    ID3D12DescriptorHeap *ch=cp_comp_inputs(rawidx,use_world,rawsrc);
    if(!ch)return -1;
    /* disocclusion age: previous frame's age is only valid if the car pass ran on the previous resolve */
    LONG64 age_rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    int age_valid=(cp_age_last_rs==age_rs-1);
    cp_age_last_rs=age_rs;
    transition(cl,cp_age[rawidx],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource *co=dlss_car_output();
    transition(cl,co,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if(scene_state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,scene_state,D3D12_RESOURCE_STATE_RENDER_TARGET);
    real_SetDescriptorHeaps(cl,1,&ch);
    real_SetGraphicsRootSignature(cl,cp_comp_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(ch,0,cp_inc));
    {
        static const float lv[4][2]={{0,1},{1,0.5f},{2,0.35f},{3,0.2f}};
        LONG L=InterlockedCompareExchange(&car_smooth,0,0);if(L<0||L>3)L=2;
        float cfg[8]={lv[L][0],lv[L][1],cs_on?1.0f:0.0f,(float)pcls,
                      CS_BLEND_LO,CS_BLEND_HI,(float)CP_FADE_FRAMES,age_valid?1.0f:0.0f};
        real_SetGraphicsRoot32BitConstants(cl,1,8,cfg,0);
    }
    real_SetPipelineState(cl,cp_comp_pso);
    ID3D12Device_CreateRenderTargetView(g_device,scene,NULL,cp_scene_rtv);
    {
        D3D12_CPU_DESCRIPTOR_HANDLE rts[2]={cp_scene_rtv,cp_age_rtv[rawidx]};
        real_OMSetRenderTargets(cl,2,rts,FALSE,NULL);
    }
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    if(scene_state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,D3D12_RESOURCE_STATE_RENDER_TARGET,scene_state);
    transition(cl,co,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(cl,cp_age[rawidx],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    restore_game_graphics_state(cl,s);
    return 1;
}
/* independent AA for the RAW mirror composite. The proven fringe world-only
 * color/MV/depth triplet and GAP3/GAP6 exclusion are byte-for-byte unchanged.
 * Keep temporal history for the geometry COVERAGE only, not for reflection color;
 * the latter needs its own reflection-camera motion vectors. AA failure falls
 * back to fringe's raw restore, never disables NGX or exposes a world backplate. */
static ID3D12Resource *mirror_cov[2];
static ID3D12DescriptorHeap *mirror_rtv_heap, *mirror_srv_heap[2][2];
static D3D12_CPU_DESCRIPTOR_HANDLE mirror_rtv[2];
static ID3D12RootSignature *mirror_rs;
static ID3D12PipelineState *mirror_cov_pso, *mirror_restore_pso;
static volatile LONG mirror_fail, mirror_hist_valid, mirror_hist_idx, mirror_last_mode, mirror_last_policy;
static volatile LONG64 mirror_last_seq=-1, mirror_count;
static UINT mirror_w,mirror_h,mirror_srv_inc;
static const char *mirror_aa_name(LONG);
static void mirror_invalidate(void){
    InterlockedExchange(&mirror_hist_valid,0);
    InterlockedExchange64(&mirror_last_seq,-1);
}
static int mirror_init(void){
    if(InterlockedCompareExchange(&mirror_fail,0,0)||!g_device||!world_w||!world_h)return 0;
    if(mirror_cov_pso&&mirror_restore_pso&&mirror_cov[0]&&mirror_cov[1])
        return mirror_w==world_w&&mirror_h==world_h;
    HRESULT hr=E_FAIL;
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;
    PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *vsb=NULL,*covb=NULL,*restb=NULL,*err=NULL,*sig=NULL,*sigerr=NULL;
    if(!compile||!serialize)goto fail;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=2;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&mirror_rtv_heap);
    if(FAILED(hr)||!mirror_rtv_heap)goto fail;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc;memset(&desc,0,sizeof(desc));
    desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width=world_w;desc.Height=world_h;desc.DepthOrArraySize=1;desc.MipLevels=1;
    desc.Format=DXGI_FORMAT_R8_UNORM;desc.SampleDesc.Count=1;
    desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    UINT inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for(UINT i=0;i<2;++i){
      hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&desc,
         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,NULL,&IID_ID3D12Resource,(void**)&mirror_cov[i]);
      if(FAILED(hr)||!mirror_cov[i])goto fail;
      mirror_rtv[i]=cpu_handle(mirror_rtv_heap,i,inc);
      ID3D12Device_CreateRenderTargetView(g_device,mirror_cov[i],NULL,mirror_rtv[i]);
    }
    ID3D12Resource_SetName(mirror_cov[0],L"Azimuth [mirror restore] Mirror Coverage History A");
    ID3D12Resource_SetName(mirror_cov[1],L"Azimuth [mirror restore] Mirror Coverage History B");
    static const char vs[]="float4 main(uint i:SV_VertexID):SV_POSITION{float2 p=float2((i<<1)&2,i&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char cov_ps[]=
        "Texture2D<float3> Raw:register(t0);\n"
        "Texture2D<float> Mask:register(t1);\n"
        "Texture2D<float> SceneZ:register(t2);\n"
        "Texture2D<float2> SceneMV:register(t3);\n"
        "Texture2D<float> MirrorZ:register(t4);\n"
        "Texture2D<float> SceneClass:register(t5);\n"
        "Texture2D<float> PrevCoverage:register(t6);\n"
        "cbuffer Params:register(b0){float4 cfg;} // x=temporal weight, y=frame-latched seam policy, zw=prev-current jitter\n"
        FRINGE_SHADER_COVERAGE
        "float prevBilinear(float2 pp,int2 wh){\n"
        " float2 uv=pp-0.5;\n"
        " int2 p=int2(floor(uv));float2 f=frac(uv);\n"
        " int2 a=clamp(p,0,wh-1),b=clamp(p+int2(1,0),0,wh-1);\n"
        " int2 c=clamp(p+int2(0,1),0,wh-1),d=clamp(p+1,0,wh-1);\n"
        " return lerp(lerp(PrevCoverage.Load(int3(a,0)),PrevCoverage.Load(int3(b,0)),f.x),\n"
        "             lerp(PrevCoverage.Load(int3(c,0)),PrevCoverage.Load(int3(d,0)),f.x),f.y);\n"
        "}\n"
        "float main(float4 p:SV_POSITION):SV_TARGET{\n"
        " int2 q=int2(p.xy);uint w,h;Raw.GetDimensions(w,h);int2 wh=int2(w,h);\n"
        " if(fringe_coverage(q,wh)<0.5)return 0; // do NOT enlarge the ghost-free world exclusion\n"
        " static const int2 offsets[8]={int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),\n"
        "     int2(1,1),int2(-1,1),int2(1,-1),int2(-1,-1)};\n"
        " float n=0;\n"
        " [unroll]for(int i=0;i<8;++i){int2 t=q+offsets[i];\n"
        "   n+=(fringe_coverage(t,wh)>0.5)?1.0:0.0;}\n"
        " float current=0.5+n*0.0625; // spatial coverage, 1.0 in the interior, >0.5 on edges\n"
        " if(cfg.x>0.01 && (int)round(SceneClass.Load(int3(q,0))*255.0)==1){\n"
        "   float2 mv=SceneMV.Load(int3(q,0));\n"
        "   float2 pp=float2(q)+0.5+mv*float2(wh)+cfg.zw;\n"
        "   if(all(abs(mv)<0.15)&&all(pp>1.5)&&all(pp<float2(wh)-2.5)){\n"
        "     float old=prevBilinear(pp,wh);\n"
        "     if(old>=0.45 && abs(old-current)<0.50){\n"
        "       current=lerp(current,old,cfg.x);\n"
        "     }\n"
        "   }\n"
        " }\n"
        " return clamp(current,0.50,1.0);\n"
        "}\n";
    static const char restore_ps[]= 
        "Texture2D<float3> Raw:register(t0);\n"
        "Texture2D<float> Mask:register(t1);\n"
        "Texture2D<float> SceneZ:register(t2);\n"
        "Texture2D<float2> SceneMV:register(t3);\n"
        "Texture2D<float> MirrorZ:register(t4);\n"
        "Texture2D<float> SceneClass:register(t5);\n"
        "Texture2D<float> Coverage:register(t6);\n"
        "cbuffer Params:register(b0){float4 cfg;} // x=AA mode, y=latched seam policy\n"
        "float4 main(float4 p:SV_POSITION):SV_TARGET{\n"
        " int2 q=int2(p.xy);uint w,h;Raw.GetDimensions(w,h);int2 wh=int2(w,h);\n"
        " float a=Coverage.Load(int3(q,0));\n"
        " if(a<0.01)return float4(0,0,0,0);\n"
        " float3 rgb=Raw.Load(int3(q,0));\n"
        " // Optional spatial color antialias ONLY within one-pixel mirror boundaries.\n"
        " // No image history: reflection-camera motion is not known yet.\n"
        " if(cfg.x>3.5&&cfg.x<4.5&&a<0.995){\n"
        "   static const int2 xy[4]={int2(1,0),int2(-1,0),int2(0,1),int2(0,-1)};\n"
        "   float3 v=rgb;float n=1;\n"
        "   [unroll]for(int i=0;i<4;++i){int2 t=q+xy[i];\n"
        "     if(all(t>=0)&&all(t<wh)&&Coverage.Load(int3(t,0))>0.5){\n"
        "       v+=Raw.Load(int3(t,0));n+=1;\n"
        "     }\n"
        "   }\n"
        "   rgb=lerp(rgb,v/n,0.20);\n"
        " }\n"
        "// [mirror view] T34-only current-frame edge-aware spatial AA. Never sample exterior\n"
        " // or mix any previous reflection pixels. Adjacent depth must agree.\n"
        " if(cfg.x>10.5 && a>0.97){\n"
        "   static const int2 xy[4]={int2(-1,0),int2(1,0),int2(0,-1),int2(0,1)};\n"
        "   float3 v[4];bool good=true;float z=SceneZ.Load(int3(q,0));\n"
        "   [unroll]for(int i=0;i<4;++i){int2 t=q+xy[i];int2 safe=clamp(t,0,wh-1);\n"
        "     if(any(t<0)||any(t>=wh)||Coverage.Load(int3(safe,0))<0.97)good=false;\n"
        "     if(abs(SceneZ.Load(int3(safe,0))-z)>0.00020)good=false;\n"
        "     v[i]=Raw.Load(int3(safe,0));\n"
        "   }\n"
        "   if(good){\n"
        "     const float3 lum=float3(0.2126,0.7152,0.0722);\n"
        "     float l=dot(rgb,lum);\n"
        "     float gx=abs(dot(v[0],lum)-l)+abs(dot(v[1],lum)-l);\n"
        "     float gy=abs(dot(v[2],lum)-l)+abs(dot(v[3],lum)-l);\n"
        "     float edge=max(gx,gy);\n"
        "     if(edge>0.11 && abs(gx-gy)>0.04){\n"
        "       float3 along=gx>gy?(v[2]+v[3])*0.5:(v[0]+v[1])*0.5;\n"
        "       rgb=lerp(rgb,along,0.25);\n"
        "     }\n"
        "   }\n"
        " }\n"
        " if(cfg.x>4.5&&cfg.x<10.5)rgb=float3(a,0.08,1-a); // old diagnostic only\n"
        " return float4(rgb,a);\n"
        "}\n";
    hr=compile(vs,sizeof(vs)-1,"mirror_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL0,0,&vsb,&err);
    if(FAILED(hr)||!vsb)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(cov_ps,sizeof(cov_ps)-1,"mirror_cov",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL0,0,&covb,&err);
    if(FAILED(hr)||!covb)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(restore_ps,sizeof(restore_ps)-1,"mirror_restore",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL0,0,&restb,&err);
    if(FAILED(hr)||!restb)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    D3D12_DESCRIPTOR_RANGE range;memset(&range,0,sizeof(range));
    range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=7;
    D3D12_ROOT_PARAMETER roots[2];memset(roots,0,sizeof(roots));
    roots[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[0].DescriptorTable.NumDescriptorRanges=1;roots[0].DescriptorTable.pDescriptorRanges=&range;
    roots[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[1].Constants.ShaderRegister=0;roots[1].Constants.Num32BitValues=4;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));
    rd.NumParameters=2;rd.pParameters=roots;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&sigerr);
    if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),
       sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&mirror_rs);
    if(FAILED(hr)||!mirror_rs)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.pRootSignature=mirror_rs;
    pd.VS.pShaderBytecode=vsb->lpVtbl->GetBufferPointer(vsb);
    pd.VS.BytecodeLength=vsb->lpVtbl->GetBufferSize(vsb);
    pd.PS.pShaderBytecode=covb->lpVtbl->GetBufferPointer(covb);
    pd.PS.BytecodeLength=covb->lpVtbl->GetBufferSize(covb);
    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R8_UNORM;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&mirror_cov_pso);
    if(FAILED(hr)||!mirror_cov_pso)goto fail;
    pd.PS.pShaderBytecode=restb->lpVtbl->GetBufferPointer(restb);
    pd.PS.BytecodeLength=restb->lpVtbl->GetBufferSize(restb);
    pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;
    pd.BlendState.RenderTarget[0].BlendEnable=TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend=D3D12_BLEND_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOp=D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha=D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha=D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha=D3D12_BLEND_OP_ADD;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&mirror_restore_pso);
    if(FAILED(hr)||!mirror_restore_pso)goto fail;
    mirror_w=world_w;mirror_h=world_h;
    log_msg("FM5 [mirror restore] MIRROR COVERAGE AA PSOs READY: R8 history, SRV t0..t6, independent NGX world");
    if(vsb)vsb->lpVtbl->Release(vsb);
    if(covb)covb->lpVtbl->Release(covb);
    if(restb)restb->lpVtbl->Release(restb);
    if(err)err->lpVtbl->Release(err);
    if(sig)sig->lpVtbl->Release(sig);
    if(sigerr)sigerr->lpVtbl->Release(sigerr);
    if(cm)FreeLibrary(cm);
    return 1;
fail:
    InterlockedExchange(&mirror_fail,1);
    log_msg("FM5 [mirror restore] MIRROR AA PSO/ALLOC FAIL hr=0x%08lx %.240s; [fringe] raw restore retained",
       (unsigned long)hr,err?(const char*)err->lpVtbl->GetBufferPointer(err):"no shader diagnostic");
    if(vsb)vsb->lpVtbl->Release(vsb);
    if(covb)covb->lpVtbl->Release(covb);
    if(restb)restb->lpVtbl->Release(restb);
    if(err)err->lpVtbl->Release(err);
    if(sig)sig->lpVtbl->Release(sig);
    if(sigerr)sigerr->lpVtbl->Release(sigerr);
    if(cm)FreeLibrary(cm);
    return 0;
}
/* Immutable heaps for all raw-index/coverage-index pairs: no in-flight descriptor edits. */
static ID3D12DescriptorHeap *mirror_inputs(UINT rawidx,UINT coveridx){
    if(rawidx>1||coveridx>1)return NULL;
    ID3D12Resource *res[7]={self_hist_color[rawidx],mirror_mask_tex,self_depth_copy_tex,
         self_mv_tex,tag_mask_tex,self_hist_class[rawidx],mirror_cov[coveridx]};
    for(UINT i=0;i<7;++i)if(!res[i])return NULL;
    if(mirror_srv_heap[rawidx][coveridx])return mirror_srv_heap[rawidx][coveridx];
    D3D12_DESCRIPTOR_HEAP_DESC h;memset(&h,0,sizeof(h));
    h.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    h.NumDescriptors=7;h.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&h,&IID_ID3D12DescriptorHeap,(void**)&heap))||!heap)return NULL;
    mirror_srv_inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    DXGI_FORMAT fmt[7]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R8_UNORM,
         DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT,
         DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R8_UNORM};
    for(UINT i=0;i<7;++i){
       D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
       v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
       v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
       v.Texture2D.MipLevels=1;v.Format=fmt[i];
       ID3D12Device_CreateShaderResourceView(g_device,res[i],&v,cpu_handle(heap,i,mirror_srv_inc));
    }
    mirror_srv_heap[rawidx][coveridx]=heap;
    return heap;
}
static int mirror_restore(ID3D12GraphicsCommandList *cl,const ListState *s,
    ID3D12Resource *scene,D3D12_RESOURCE_STATES state,UINT rawidx,LONG64 seq){
    LONG mode=InterlockedCompareExchange(&mirror_frame_mode,0,0);
    /* mode 6 changes PRE-NGX material ownership, not post colour.
       T16 is processed by NGX; exact T34 remains raw/current-frame and is
       restored with fringe's matched depth-validated compositor. This avoids
       the R8 temporal coverage pass and any reflection-camera speculation. */
    if(mode==6||mode==7)return fringe_restore(cl,s,scene,state,rawidx);
    if(mode==8){
        if(housing_restore(cl,s,scene,state,rawidx,seq))return 1;
        return fringe_restore(cl,s,scene,state,rawidx); // safe failure: no black mirror
    }
    if(mode<=0)return fringe_restore(cl,s,scene,state,rawidx); // proven fringe baseline
    if(!cl||!s||!scene||rawidx>1||!mirror_mask_comp_rtv.ptr||!mirror_init()){
       mirror_invalidate();return fringe_restore(cl,s,scene,state,rawidx);
    }
    LONG policy=InterlockedCompareExchange(&fringe_mode,0,0);
    int prior=InterlockedCompareExchange(&mirror_hist_valid,0,0);
    UINT prev=(UINT)(InterlockedCompareExchange(&mirror_hist_idx,0,0)&1);
    UINT next=prev^1u; /* never read/write the same coverage texture, even on reset */
    int temporal=prior&&self_hist_valid&&self_mv_history_valid&&
        InterlockedCompareExchange64(&mirror_last_seq,0,0)==seq-1&&
        InterlockedCompareExchange(&mirror_last_mode,0,0)==mode&&
        InterlockedCompareExchange(&mirror_last_policy,0,0)==policy;
    ID3D12DescriptorHeap *sample=mirror_inputs(rawidx,prev),*restore=mirror_inputs(rawidx,next);
    if(!sample||!restore){mirror_invalidate();return fringe_restore(cl,s,scene,state,rawidx);}
    // The fringe capture textures are still in their native tracking states.
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_DEPTH_WRITE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,mirror_cov[next],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    real_SetDescriptorHeaps(cl,1,&sample);
    real_SetGraphicsRootSignature(cl,mirror_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(sample,0,mirror_srv_inc));
    float weight=(mode>=3)?0.70f:0.45f;
    float cfg[4]={((mode>1)&&temporal)?weight:0.0f,(float)policy,mv_jitter_dx,mv_jitter_dy};
    real_SetGraphicsRoot32BitConstants(cl,1,4,cfg,0);
    real_SetPipelineState(cl,mirror_cov_pso);
    real_OMSetRenderTargets(cl,1,&mirror_rtv[next],FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)world_w,(float)world_h,0,1};
    D3D12_RECT sc={0,0,(LONG)world_w,(LONG)world_h};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    transition(cl,mirror_cov[next],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,state,D3D12_RESOURCE_STATE_RENDER_TARGET);
    real_SetDescriptorHeaps(cl,1,&restore);
    real_SetGraphicsRootSignature(cl,mirror_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(restore,0,mirror_srv_inc));
    float rcfg[4]={(float)mode,(float)policy,0,0};
    real_SetGraphicsRoot32BitConstants(cl,1,4,rcfg,0);
    real_SetPipelineState(cl,mirror_restore_pso);
    ID3D12Device_CreateRenderTargetView(g_device,scene,NULL,mirror_mask_comp_rtv);
    real_OMSetRenderTargets(cl,1,&mirror_mask_comp_rtv,FALSE,NULL);
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,D3D12_RESOURCE_STATE_RENDER_TARGET,state);
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_DEPTH_WRITE);
    restore_game_graphics_state(cl,s);
    InterlockedExchange(&mirror_hist_idx,(LONG)next);
    InterlockedExchange(&mirror_hist_valid,1);
    InterlockedExchange64(&mirror_last_seq,seq);
    InterlockedExchange(&mirror_last_mode,mode);
    InterlockedExchange(&mirror_last_policy,policy);
    LONG64 n=InterlockedIncrement64(&mirror_count);
    if(n<=5||(n%300)==0)
       log_msg("FM5 [mirror restore] MIRROR COVERAGE AA n=%lld seq=%lld mode=%s history=%d fringe=%s, color=raw, world=NGX",
          n,seq,mirror_aa_name(mode),temporal,"OCCLUSION GAP3");
    return 1;
}

/* keep the native mirror layer outside DLAA, but decouple its
   *geometry* from the world viewport jitter. The optional 4x coverage mode
   rasterizes ONLY T16 at four controlled subpixel offsets during its native
   draw (never from previous-frame colour). Current-frame world DLAA remains
   the background; no housing pixel ever enters NGX's temporal history. */
static int housing_alloc_masks(UINT w,UINT h){
    if(housing_house_native&&housing_house_coverage)return housing_w==w&&housing_h==h;
    if(!g_device||!w||!h||InterlockedCompareExchange(&housing_failed,0,0))return 0;
    HRESULT hr=E_FAIL;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=2;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&housing_mask_rtvs);
    if(FAILED(hr)||!housing_mask_rtvs)goto fail;
    UINT inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    housing_native_rtv=cpu_handle(housing_mask_rtvs,0,inc);
    housing_coverage_rtv=cpu_handle(housing_mask_rtvs,1,inc);
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd;memset(&rd,0,sizeof(rd));
    rd.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;rd.Width=w;rd.Height=h;
    rd.DepthOrArraySize=1;rd.MipLevels=1;rd.Format=DXGI_FORMAT_R8_UNORM;
    rd.SampleDesc.Count=1;rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    FLOAT zero[4]={0,0,0,0};
    D3D12_CLEAR_VALUE cv;memset(&cv,0,sizeof(cv));cv.Format=rd.Format;
    memcpy(cv.Color,zero,sizeof(zero));
    hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&rd,
       D3D12_RESOURCE_STATE_RENDER_TARGET,&cv,&IID_ID3D12Resource,(void**)&housing_house_native);
    if(FAILED(hr)||!housing_house_native)goto fail;
    hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&rd,
       D3D12_RESOURCE_STATE_RENDER_TARGET,&cv,&IID_ID3D12Resource,(void**)&housing_house_coverage);
    if(FAILED(hr)||!housing_house_coverage)goto fail;
    ID3D12Device_CreateRenderTargetView(g_device,housing_house_native,NULL,housing_native_rtv);
    ID3D12Device_CreateRenderTargetView(g_device,housing_house_coverage,NULL,housing_coverage_rtv);
    ID3D12Resource_SetName(housing_house_native,L"Azimuth [housing] Native T16 Visible Housing Mask");
    ID3D12Resource_SetName(housing_house_coverage,L"Azimuth [housing] 4x Subpixel T16 Coverage");
    housing_w=w;housing_h=h;
    log_msg("FM5 [housing] T16 4x spatial AA masks created %ux%u (2 R8 targets, no history)",w,h);
    return 1;
fail:
    InterlockedExchange(&housing_failed,1);
    log_msg("FM5 [housing] T16 spatial mask allocation failed hr=0x%08lx; [fringe] fallback",(unsigned long)hr);
    return 0;
}
static void housing_rasterize(ID3D12GraphicsCommandList *cl,const ListState *s,
                           ID3D12PipelineState *ordinary,ID3D12PipelineState *quarter,
                           UINT count,UINT inst,UINT start,INT base,UINT startinst,UINT w,UINT h){
    if(!cl||!s||!s->num_vp||!ordinary||!housing_alloc_masks(w,h))return;
    LONG64 seq=InterlockedCompareExchange64(&resolve_seq,0,0)+1;
    if(InterlockedCompareExchange64(&housing_mask_seq,0,0)!=seq){
        const FLOAT black[4]={0,0,0,0};
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl,housing_native_rtv,black,0,NULL);
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl,housing_coverage_rtv,black,0,NULL);
        InterlockedExchange64(&housing_mask_seq,seq);
    }
    /* Exact current-frame visible house pixels: respect the native depth test. */
    real_SetPipelineState(cl,ordinary);
    real_OMSetRenderTargets(cl,1,&housing_native_rtv,FALSE,&s->dsv);
    real_DrawIndexedInstanced(cl,count,inst,start,base,startinst);
    LONG64 n=InterlockedIncrement64(&housing_native_draws);
    /* record the exact T16 housing silhouette under the SAME jitter
       as the separate NGX input. No spatial mask or viewport change here. */
    if(!quarter)return;
    /* Independent coverage: hardware offsets are symmetric about the nominal
       UNJITTERED viewport, so the silhouette never follows Halton jitter. */
    static const float dxy[4][2]={{-0.375f,-0.125f},{0.125f,-0.375f},
                                  {-0.125f,0.375f},{0.375f,0.125f}};
    real_SetPipelineState(cl,quarter);
    D3D12_CPU_DESCRIPTOR_HANDLE rt=housing_coverage_rtv;
    real_OMSetRenderTargets(cl,1,&rt,FALSE,NULL);
    for(UINT k=0;k<4;++k){
        D3D12_VIEWPORT vp[4];memcpy(vp,s->vp,s->num_vp*sizeof(D3D12_VIEWPORT));
        for(UINT i=0;i<s->num_vp;++i){vp[i].TopLeftX+=dxy[k][0];vp[i].TopLeftY+=dxy[k][1];}
        real_RSSetViewports(cl,s->num_vp,vp);
        real_DrawIndexedInstanced(cl,count,inst,start,base,startinst);
    }
    /* The caller restores the original PSO and game RT/DSV. The viewport was
       already unjittered for this T16 draw and stays so until the next draw. */
    real_RSSetViewports(cl,s->num_vp,s->vp);
    if(n<=4||(n%300)==0)
        log_msg("FM5 [housing] T16 4x SUBPIXEL n=%lld seq=%lld quarter_draws=4 native_mask=1",n,seq);
    InterlockedIncrement64(&housing_supersample_draws);
}
static int housing_init_restore(void){
    if(housing_restore_pso&&housing_restore_rs)return 1;
    if(!g_device||InterlockedCompareExchange(&housing_failed,0,0))return 0;
    HRESULT hr=E_FAIL;
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *v=NULL,*ps=NULL,*err=NULL,*sig=NULL,*se=NULL;
    if(!compile||!serialize)goto fail;
    static const char vs[]="float4 main(uint i:SV_VertexID):SV_POSITION{float2 p=float2((i<<1)&2,i&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char fp[]= 
        "Texture2D<float3> Raw:register(t0);\n"
        "Texture2D<float> Mask:register(t1);\n"
        "Texture2D<float> SceneZ:register(t2);\n"
        "Texture2D<float2> SceneMV:register(t3);\n"
        "Texture2D<float> MirrorZ:register(t4);\n"
        "Texture2D<float> SceneClass:register(t5);\n"
        "Texture2D<float> House:register(t6);\n"
        "Texture2D<float> Coverage4x:register(t7);\n"
        "cbuffer Params:register(b0){float4 cfg;}\n"
        FRINGE_SHADER_COVERAGE
        "float4 main(float4 pos:SV_POSITION):SV_TARGET{\n"
        " int2 q=int2(pos.xy);uint w,h;Raw.GetDimensions(w,h);int2 wh=int2(w,h);\n"
        " float visible=fringe_coverage(q,wh);\n"
        " float house=House.Load(int3(q,0));\n"
        " float ss=saturate(Coverage4x.Load(int3(q,0)));\n"
        " if(visible>0.5){\n"
        "   if(house>0.5){\n"
        "     return float4(Raw.Load(int3(q,0)),max(ss,0.5)); // subpixel housing edge\n"
        "   }\n"
        "   return float4(Raw.Load(int3(q,0)),1); // original T34/GAP3 current colour\n"
        " }\n"
        " if(ss<0.015 || cfg.y>=5.5)return 0; // strict profile: no exterior car-bleed\n"
        " // A one-pixel exterior edge may need house colour, but MUST be\n"
        " // directly adjacent to a *visible* native T16 pixel. No geometry\n"
        " // history and no arbitrary road/screen-space expansion.\n"
        " static const int2 off[8]={int2(-1,0),int2(1,0),int2(0,-1),int2(0,1),\n"
        "                             int2(-1,-1),int2(1,-1),int2(-1,1),int2(1,1)};\n"
        " [unroll]for(int i=0;i<8;++i){\n"
        "   int2 n=q+off[i];if(any(n<0)||any(n>=wh))continue;\n"
        "   if(House.Load(int3(n,0))>0.5 && fringe_coverage(n,wh)>0.5){\n"
        "      return float4(Raw.Load(int3(n,0)),ss);\n"
        "   }\n"
        " }\n"
        " return 0;\n"
        "}\n";
    hr=compile(vs,sizeof(vs)-1,"housing_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL0,0,&v,&err);
    if(FAILED(hr)||!v)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(fp,sizeof(fp)-1,"housing_restore",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL0,0,&ps,&err);
    if(FAILED(hr)||!ps)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    D3D12_DESCRIPTOR_RANGE range;memset(&range,0,sizeof(range));
    range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=8;
    D3D12_ROOT_PARAMETER roots[2];memset(roots,0,sizeof(roots));
    roots[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[0].DescriptorTable.NumDescriptorRanges=1;roots[0].DescriptorTable.pDescriptorRanges=&range;
    roots[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    roots[1].Constants.ShaderRegister=0;roots[1].Constants.Num32BitValues=8;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));rd.NumParameters=2;rd.pParameters=roots;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&se);
    if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),
        sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&housing_restore_rs);
    if(FAILED(hr)||!housing_restore_rs)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.pRootSignature=housing_restore_rs;
    pd.VS.pShaderBytecode=v->lpVtbl->GetBufferPointer(v);pd.VS.BytecodeLength=v->lpVtbl->GetBufferSize(v);
    pd.PS.pShaderBytecode=ps->lpVtbl->GetBufferPointer(ps);pd.PS.BytecodeLength=ps->lpVtbl->GetBufferSize(ps);
    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.BlendState.RenderTarget[0].BlendEnable=TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend=D3D12_BLEND_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOp=D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha=D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha=D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha=D3D12_BLEND_OP_ADD;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&housing_restore_pso);
    if(FAILED(hr)||!housing_restore_pso)goto fail;
    log_msg("FM5 [housing] independent T16 4x subpixel AA compositor ready; no temporal layer");
    if(v)v->lpVtbl->Release(v);
    if(ps)ps->lpVtbl->Release(ps);
    if(err)err->lpVtbl->Release(err);
    if(sig)sig->lpVtbl->Release(sig);
    if(se)se->lpVtbl->Release(se);
    if(cm)FreeLibrary(cm);
    return 1;
fail:
    InterlockedExchange(&housing_failed,1);
    log_msg("FM5 [housing] T16 AA shader failed hr=0x%08lx %.180s; raw [fringe] fallback",
       (unsigned long)hr,err?(const char*)err->lpVtbl->GetBufferPointer(err):"no diagnostic");
    if(v)v->lpVtbl->Release(v);
    if(ps)ps->lpVtbl->Release(ps);
    if(err)err->lpVtbl->Release(err);
    if(sig)sig->lpVtbl->Release(sig);
    if(se)se->lpVtbl->Release(se);
    if(cm)FreeLibrary(cm);
    return 0;
}
static ID3D12DescriptorHeap *housing_inputs(UINT rawidx){
    if(rawidx>1||!housing_house_native||!housing_house_coverage)return NULL;
    if(housing_srv_heaps[rawidx])return housing_srv_heaps[rawidx];
    ID3D12Resource *res[8]={self_hist_color[rawidx],mirror_mask_tex,self_depth_copy_tex,
        self_mv_tex,tag_mask_tex,self_hist_class[rawidx],housing_house_native,housing_house_coverage};
    for(UINT i=0;i<8;++i)if(!res[i])return NULL;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=8;
    hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&heap))||!heap)return NULL;
    housing_srv_inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    DXGI_FORMAT fmt[8]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R8_UNORM,
         DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT,
         DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R8_UNORM};
    for(UINT i=0;i<8;++i){
        D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
        v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;v.Format=fmt[i];
        ID3D12Device_CreateShaderResourceView(g_device,res[i],&v,cpu_handle(heap,i,housing_srv_inc));
    }
    housing_srv_heaps[rawidx]=heap;
    return heap;
}
static int housing_restore(ID3D12GraphicsCommandList *cl,const ListState *s,
                        ID3D12Resource *scene,D3D12_RESOURCE_STATES state,UINT rawidx,LONG64 seq){
    if(!cl||!s||!scene||rawidx>1||!mirror_mask_comp_rtv.ptr||
       InterlockedCompareExchange64(&housing_mask_seq,0,0)!=seq||
       !housing_house_native||!housing_house_coverage||!housing_init_restore())return 0;
    ID3D12DescriptorHeap *heap=housing_inputs(rawidx);
    if(!heap)return 0;
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_DEPTH_WRITE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,housing_house_native,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl,housing_house_coverage,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,state,D3D12_RESOURCE_STATE_RENDER_TARGET);
    real_SetDescriptorHeaps(cl,1,&heap);
    real_SetGraphicsRootSignature(cl,housing_restore_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(heap,0,housing_srv_inc));
    float cfg[4]={0,(float)InterlockedCompareExchange(&fringe_mode,0,0),0,0};
    real_SetGraphicsRoot32BitConstants(cl,1,4,cfg,0);
    real_SetPipelineState(cl,housing_restore_pso);
    ID3D12Device_CreateRenderTargetView(g_device,scene,NULL,mirror_mask_comp_rtv);
    real_OMSetRenderTargets(cl,1,&mirror_mask_comp_rtv,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)world_w,(float)world_h,0,1};
    D3D12_RECT sc={0,0,(LONG)world_w,(LONG)world_h};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&sc);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET)
        transition(cl,scene,D3D12_RESOURCE_STATE_RENDER_TARGET,state);
    transition(cl,mirror_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,tag_mask_tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_DEPTH_WRITE);
    transition(cl,housing_house_native,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(cl,housing_house_coverage,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    restore_game_graphics_state(cl,s);
    LONG64 n=InterlockedIncrement64(&housing_restore_count);
    if(n<=5||(n%300)==0)
       log_msg("FM5 [housing] 4x HOUSING RESTORED n=%lld seq=%lld jitter=OFF-MIRROR/ON-WORLD current_color=1 gap=%s",
          n,seq,"OCCLUSION GAP3");
    return 1;
}

/* source-versus-NGX comparison without overwriting the scene twice.
   The NGX private output is sampled as an SRV, the game scene is written ONCE.
   This tests different identification masks; it is not proof of the T34
   texture-consumer mapping. Failure falls back to the known-good NGX copy. */

/* copy RAW, private NGX and committed scene on the SAME command list.
   The main swap-chain queue signals a fence after game submission; a worker
   waits without blocking the render thread. All three files share a tone map. */
/* Chase view runs the normal in-place DLAA (no private world path), so the world capture copies the scene
   to a private texture before DLAA (RAW) and records raw / final / final afterwards (NGX = FINAL). */
/* Signal the fence on the SAME queue, immediately after the command list
   carrying the three CopyTextureRegion operations has been submitted.
   A swap-chain Present cannot be used as a reliable boundary in Azimuth. */
/* Preferred: actual submission of the exact command list carrying copies. */
/* Azimuth can dispatch through a cached or alternate queue interface, bypassing
   the vtable hook. After multiple future Presents, signal the known main queue.
   This fallback is intentionally labeled: it does not PROVE list submission. */

static void world_copy_to_scene(ID3D12GraphicsCommandList *cl,
     ID3D12Resource *scene,D3D12_RESOURCE_STATES scene_state){
    transition(cl,world_color,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(cl,scene,scene_state,D3D12_RESOURCE_STATE_COPY_DEST);
    cl->lpVtbl->CopyResource(cl,scene,world_color);
    transition(cl,scene,D3D12_RESOURCE_STATE_COPY_DEST,scene_state);
    transition(cl,world_color,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    LONG64 n=InterlockedIncrement64(&world_copies);
    if(n<=3||(n%300)==0)log_msg("FM5 [world] PRIVATE NGX OUTPUT COMMITTED n=%lld; original game scene valid",n);
}
static void world_recover_native(ID3D12GraphicsCommandList *cl,
    ID3D12Resource *scene,D3D12_RESOURCE_STATES scene_state,ID3D12Resource *raw){
    if(!cl||!scene||!raw)return;
    transition(cl,raw,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(cl,scene,scene_state,D3D12_RESOURCE_STATE_COPY_DEST);
    cl->lpVtbl->CopyResource(cl,scene,raw);
    transition(cl,scene,D3D12_RESOURCE_STATE_COPY_DEST,scene_state);
    transition(cl,raw,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    LONG64 n=InterlockedIncrement64(&world_recoveries);
    if(n<=3||(n%300)==0)log_msg("FM5 [world] MIRROR RESTORE FAILED: native raw scene safely recovered frame=%lld",n);
}

/* LIMITED post-NGX replacement from the exact current-frame scene color.
   mirror mask restored only mirror-covered pixels and missed the actual trailing road;
   R uses an explicit, visible (diagnostic) road-sweep region beyond those pixels.
   Crucially, the original NGX history and all MV fields remain intact OUTSIDE
   the sweep, so the whole scene does not lose temporal AA like a full reset. */
  

/* NGX BiasCurrentColorMask (NOT a post-NGX color patch).
   Draw the two proven opaque components normally. At their original draw sites,
   mirror mask rasterizes their exact visible coverage using unchanged VS, same DSV.
   On this same resolve, supply that mask to NGX; optional dilation is a
   separate R8 render target. No opaque replay, no MV modifications. */
   

/* O1: helpers and overlay window are defined later in this translation unit. */
static BOOL process_is_foreground(void);
static BOOL ctrl_shift_down(void);

static const char *mirror_aa_name(LONG m){
    switch(m){case 1:return "SPATIAL EDGE";case 2:return "COVERAGE TEMP45";
              case 3:return "COVERAGE TEMP70";case 4:return "TEMP70 + EDGE COLOR";
              case 5:return "COVERAGE DEBUG";
              case 6:return "T16 DLAA / T34 RAW ([mirror])";
              case 7:return "MIRROR JITTER OFF / RAW ([housing])";
              case 8:return "MIRROR JITTER OFF / 4x T16 AA";
              case 9:return "T16 SEPARATE K / T34 RAW ([chase housing])";
              case 10:return "SEPARATE K + 1PX SEAM ([chase housing])";
              case 11:return "T34 CURRENT-FRAME EDGE-AA ([mirror view])";
              default:return "OFF ([fringe])";}
}
static void rear_prebuild(void);
/* Low-priority one-shot shader/texture preparation. Runs ONLY after the
   gameplay GenerateVelocity path, never in menu/race loading or on the game
   D3D12 command-list recording thread. Shader/PSO helpers must not be called
   concurrently with live render paths: those paths are gated by state==2. */
static UINT view_warm_w,view_warm_h;
static DWORD WINAPI view_prewarm_worker(LPVOID unused){
    (void)unused;
    /* Core isolation must never wait for the two expensive AA shaders.
       All initialization remains on this post-gameplay worker. */
    SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
    ULONGLONG begun=GetTickCount64();
    UINT w=view_warm_w,h=view_warm_h;
    int ok=(w>=256&&h>=256&&g_device);
#define REAR_WARM_STEP(fn) do{if(ok){ULONGLONG t=GetTickCount64();ok=(fn); \
        log_msg("FM5 [rear] WARM %-18s %s %llums total=%llums",#fn,ok?"OK":"FAILED", \
          (unsigned long long)(GetTickCount64()-t),(unsigned long long)(GetTickCount64()-begun));}}while(0)
    /* About 2.3 s in camera detect's log; matched fringe restore is already inside
       world_pso_ready(). The core supports depth/mask-safe mirror isolation. */
    REAR_WARM_STEP(world_pso_ready());
    REAR_WARM_STEP(tag_mask_make_comp_pso());
    REAR_WARM_STEP(mirror_mask_create_texture(w,h));
    REAR_WARM_STEP(tag_mask_make_tex(w,h));
    REAR_WARM_STEP(world_alloc(w,h));
    /* Car pass shaders/targets too (optional: a failure only leaves the car pass off). */
    if(ok){ULONGLONG t=GetTickCount64();int cok=cp_init(w,h);
        log_msg("FM5 [rear] WARM cp_init(w,h)       %s %llums total=%llums",cok?"OK":"FAILED",
            (unsigned long long)(GetTickCount64()-t),(unsigned long long)(GetTickCount64()-begun));}
    InterlockedExchange(&view_prewarm_state,ok?2:3);
    log_msg("FM5 [rear] CORE %s elapsed=%llums: mirror isolation enabled; advanced T16/AA still preparing", 
        ok?"READY":"FAILED",(unsigned long long)(GetTickCount64()-begun));
    if(!ok)return 0;
    /* Bridge validation and native rear preparation do not require the
       expensive T16/Coverage AA compilation. */
    if(dlss_rear_bridge_available())rear_prebuild();
    else log_msg("FM5 [rear] REAR NGX UNAVAILABLE: azimuth_ngx.dll is old. Rebuild bridge/build_bridge.bat and deploy BOTH DLLs. RAW/BORDER/EDGE modes work.");
    InterlockedExchange(&view_advanced_state,1);
    /* Advanced PSOs are optional: failure never disables the core split.
       The render thread must use fringe until advanced_state == 2. */
    REAR_WARM_STEP(housing_init_restore());
    REAR_WARM_STEP(housing_alloc_masks(w,h));
    REAR_WARM_STEP(mirror_init());
#undef REAR_WARM_STEP
    InterlockedExchange(&view_advanced_state,ok?2:3);
    log_msg("FM5 [rear] ADVANCED %s elapsed=%llums (core isolated throughout), T16=%s T34=%s", 
        ok?"READY":"FAILED",(unsigned long long)(GetTickCount64()-begun),
        ok?"INDEPENDENT DLAA":"RAW [fringe]",ok?"COVERAGE AA":"RAW [fringe]");
    return 0;
}
static void view_start_prewarm(UINT w,UINT h){
    if(w<256||h<256||!g_device)return;
    if(InterlockedCompareExchange(&view_prewarm_state,1,0)!=0)return;
    view_warm_w=w;view_warm_h=h;
    DWORD id=0;
    HANDLE thread=CreateThread(NULL,0,view_prewarm_worker,NULL,0,&id);
    if(!thread){
        InterlockedExchange(&view_prewarm_state,3);
        log_msg("FM5 [mirror view] PREWARM THREAD CREATE FAILED err=%lu; [rear] world DLAA remains active",GetLastError());
        return;
    }
    CloseHandle(thread);
    log_msg("FM5 [mirror view] PREWARM START async CPU/GPU shader setup only (low priority worker)");
}

/* concise active comparison set. Old mode implementations are inaccessible
   from navigation but left compiled where they share working rendering code. */

static void poll_preset_key(void){
    static SHORT prev;
    SHORT k=GetAsyncKeyState(VK_F7)&0x8000;
    if(process_is_foreground()&&ctrl_shift_down()&&k&&!prev){
        dlss_cycle_preset();
        mirror_invalidate();
    }
    prev=k;
}

/* ---------------------------------------------------------------- release coverage tracer
   Rendering is intentionally unchanged from gameplay guard. These diagnostics are lightweight:
   1) FinalCombine resource coverage when normal gameplay inputs are absent/stale,
   2) the exact car/drop-shadow shader discovered during the V17 UI investigation,
   3) per-semantic geometry signatures to expose likely LOD/mesh swaps. */
static const DWORD SEMANTIC_SHADOW_PS[4] = {0x9422af6f,0xac36127a,0xb4decffb,0x79a65430}; /* FM5 DropShadow.pshader */

static int hash_eq(const DWORD a[4], const DWORD b[4]) {
    return a[0]==b[0] && a[1]==b[1] && a[2]==b[2] && a[3]==b[3];
}

/* dump the exact shader and native blend/stencil states once. This
   is passive and works whether SHADOW SKIP is selected or not. The shader may
   implement a projective decal or another related effect; the dump, rather
   than its guessed name, is the source of truth for a later non-destructive fix. */
/* shadow-decal PSO remains tracked, but no files are written. */


/* isolate the known V17 projected-car/drop-shadow PSO. This is an
   intentionally destructive A/B: the corresponding native effect can disappear.
   Do not skip offscreen 3072x1024, or an unknown PSO, or photo/replay scenes. */
static int shadow_skip_draw(const ListState *s, int indexed, UINT count, UINT instances,
                                  UINT start_index, INT base_vertex, UINT start_instance) {
    if(!s||!s->pso||!s->num_rtv||!s->stencil_ref_valid||s->stencil_ref!=128)
        return 0;
    ScanPsoMapEntry *m=scan_find_pso(s->pso);
    if(!m||!hash_eq(m->hash,SEMANTIC_SHADOW_PS)||m->depth_enable||!m->stencil_enable||
       m->front_stencil_func!=D3D12_COMPARISON_FUNC_EQUAL)return 0;
    const ViewEntry *v=view_find(s->rtv[0].ptr);
    LONG w=InterlockedCompareExchange(&scan_swap_w,0,0);
    LONG h=InterlockedCompareExchange(&scan_swap_h,0,0);
    if(!v||!v->resource||v->format!=DXGI_FORMAT_R11G11B10_FLOAT||
       v->width!=(UINT)w||v->height!=(UINT)h||
       !InterlockedCompareExchange(&final_route_native_fresh_2f4s,0,0)||
       InterlockedCompareExchange(&active_resolve_role,0,0)!=ROLE_RESOLVE_2F4S||
       self_final_view_camera_active)return 0;
    LONG64 seen=InterlockedIncrement64(&shadow_eligible);
    /* one bounded snapshot of resources bound during a *qualifying*
       gameplay projected-shadow pass, not a guessed later FinalCombine table. */
    if(seen==1) {
        unsigned emitted=0;
        for(unsigned root=0;root<32&&emitted<28;++root) {
            if(!(s->tables_mask&(1u<<root)))continue;
            for(unsigned slot=0;slot<32&&emitted<28;++slot) {
                DescMeta dm;
                if(!table_srv_meta(s,root,slot,&dm)||!dm.has_resource_desc||
                   dm.resource_desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D)continue;
                log_msg("FM5 [shadow] SHADOW BIND root=%u slot=%u res=%p size=%ux%u resource_fmt=%d view_fmt=%d",
                    root,slot,(void*)dm.resource,(unsigned)dm.resource_desc.Width,
                    dm.resource_desc.Height,(int)dm.resource_desc.Format,(int)dm.srv.Format);
                ++emitted;
            }
        }
        log_msg("FM5 [shadow] SHADOW BIND END reported=%u bound_tables=0x%08x",emitted,s->tables_mask);
    }
    int race=shadow_race_allowed();
    LONG prior_race=InterlockedExchange(&shadow_race_gate,race);
    if(prior_race!=race || seen<=2 || (seen%300)==0)
        log_msg("FM5 SHADOW eligible=%lld effective=%s race=%d preset=%s present=%lld pso=%p target=%p",
                seen,race?"DEFER":"NATIVE",
                race,dlss_preset_name(),InterlockedCompareExchange64(&present_count,0,0),
                (void*)s->pso,(void*)v->resource);
    if(!race){
        LONG64 gated=InterlockedIncrement64(&shadow_race_gated);
        if(gated<=3 || gated%1800==0)
            log_msg("FM5 SHADOW NATIVE gated=%lld race=%d preset=%s gameplay=%ld route_final=%ld role=%ld(want %d) cam_active=%d writers=%ld mpol=%d mv_age=%lld",
                gated,race,dlss_preset_name(),
                InterlockedCompareExchange(&view_gameplay_enabled,0,0),
                InterlockedCompareExchange(&final_route_final,0,0),
                InterlockedCompareExchange(&active_resolve_role,0,0),(int)ROLE_RESOLVE_2F4S,
                (int)self_final_view_camera_active,InterlockedCompareExchange(&final_route_gameplay_writer_count,0,0),
                dlss_m_policy(),
                InterlockedCompareExchange64(&present_count,0,0)-InterlockedCompareExchange64(&mv_last_present,0,0));
        cs_native_pending=indexed; /* drawn natively: capture it for the car pass after the real draw */
        return 0;
    }
    if(indexed && shadow_queue(s,count,instances,start_index,base_vertex,start_instance))
        return 1;
    cs_native_pending=indexed;
    LONG64 f=InterlockedIncrement64(&shadow_fallback);
    if(f<=3||(f%300)==0)
        log_msg("FM5 SHADOW FALLBACK native n=%lld indexed=%d other_depth=%lld full=%lld not_ready=%lld",
            f,indexed,
            InterlockedCompareExchange64(&shadow_fallback_other_depth,0,0),
            InterlockedCompareExchange64(&shadow_fallback_full,0,0),
            InterlockedCompareExchange64(&shadow_fallback_not_ready,0,0));
    return 0;
}


typedef struct {
    LONG64 hint;
    UINT64 sig[SELF_OBJ_CLASSES];
    UINT draws[SELF_OBJ_CLASSES];
} GeomFrame;



/* lightweight photo/replay diagnostics. Unlike the forensic capture this only
   counts semantic draws and hashes camera matrices; it performs no GPU readback. */
typedef struct {
    LONG64 hint;
    UINT scene_jittered;
    UINT scene_raw;
    UINT semantic_mask;
    UINT jittered[SELF_OBJ_CLASSES];
    UINT raw[SELF_OBJ_CLASSES];
} JitterFrame;





static BOOL should_dispatch_resolve(int role) {
    /* FM5 uses two full-resolution EQAA resolve families. Gameplay is normally 2F4S,
       while menus/showroom and some cinematic/replay cameras can switch to 4F8S.
       Both write a 4K R11G11B10 scene-color target consumed by FinalCombine, so both
       are valid frame producers for the same self-MV/DLAA path. */
    return role == ROLE_RESOLVE_2F4S || role == ROLE_RESOLVE_4F8S;
}

#include "fm5_mirror.inc"

static BOOL process_is_foreground(void);
static BOOL ctrl_shift_down(void);

/* Arm compute-root hooks only for mirror modes that actually need them. */
static void compute_hooks_arm(ID3D12GraphicsCommandList *cl){
    LONG mode=InterlockedCompareExchange(&rear_mode,0,0);
    if(mode!=70 && mode!=178 && mode!=208)return;
    if(!InterlockedCompareExchange(&view_gameplay_enabled,0,0))return;
    if(InterlockedCompareExchange(&compute_hooks_state,0,0)!=0)return;
    if(InterlockedCompareExchange(&compute_hooks_state,-1,0)!=0)return;
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRootDescriptorTable), (void *)hook_SetComputeRootDescriptorTable, (void **)&real_SetComputeRootDescriptorTable);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstant), (void *)hook_SetComputeRoot32BitConstant, (void **)&real_SetComputeRoot32BitConstant);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstants), (void *)hook_SetComputeRoot32BitConstants, (void **)&real_SetComputeRoot32BitConstants);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRootConstantBufferView), (void *)hook_SetComputeRootConstantBufferView, (void **)&real_SetComputeRootConstantBufferView);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRootShaderResourceView), (void *)hook_SetComputeRootShaderResourceView, (void **)&real_SetComputeRootShaderResourceView);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRootUnorderedAccessView), (void *)hook_SetComputeRootUnorderedAccessView, (void **)&real_SetComputeRootUnorderedAccessView);
    InterlockedExchange(&compute_hooks_state,1);
    log_msg("FM5 [compute hooks] COMPUTE HOOKS ARMED mode=%ld after_gameplay=1; no NGX from installer",mode);
}

/* Per-resolve record of which stencil classes drew this frame (read by the final-route learner). */
static void note_semantic_classes(const ListState *s) {
    static LONG64 hint_seen = -1;
    static UINT mask;
    if (!s || !s->has_dsv || !is_scene_render_target(s)) return;
    if (!s->stencil_ref_valid || s->stencil_ref == 0 || s->stencil_ref >= SELF_OBJ_CLASSES) return;
    LONG64 hint = InterlockedCompareExchange64(&resolve_seq, 0, 0) + 1;
    if (hint != hint_seen) { hint_seen = hint; mask = 0; }
    mask |= 1u << s->stencil_ref;
    InterlockedExchange64(&colorwriter_semantic_hint, hint);
    InterlockedExchange(&colorwriter_semantic_mask, (LONG)mask);
}

/* Once: find FinalCombine's processed-velocity input (root 17 slot 3, half size, RG16F). */
static void find_finalcombine_velocity_input_once(const ListState *s) {
    static LONG done;
    if (!s || !native_mv_tex || InterlockedCompareExchange(&done, 0, 0)) return;
    LONG sw = InterlockedCompareExchange(&scan_swap_w, 0, 0);
    LONG sh = InterlockedCompareExchange(&scan_swap_h, 0, 0);
    if (sw <= 0 || sh <= 0) return;
    for (UINT root = 0; root < 32; ++root) {
        if (!(s->tables_mask & (1u << root))) continue;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_DESCRIPTOR_HEAP_TYPE type;
        UINT base_index = 0, inc = 0;
        if (!descriptor_cpu_from_gpu(s, s->tables[root], &cpu, &type, &base_index, &inc) ||
            type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
        for (UINT slot = 0; slot < 32; ++slot) {
            DescMeta m;
            if (!desc_meta_copy_out(cpu.ptr + (SIZE_T)slot * inc, &m) ||
                m.kind != DESC_META_SRV || !m.resource || !m.has_resource_desc) continue;
            const D3D12_RESOURCE_DESC *rd = &m.resource_desc;
            if (rd->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
            UINT w = (UINT)rd->Width, h = rd->Height;
            if (root == 17 && slot == 3 && w * 2 == (UINT)sw && h * 2 == (UINT)sh &&
                (m.srv.Format == DXGI_FORMAT_R16G16_FLOAT || rd->Format == DXGI_FORMAT_R16G16_FLOAT)) {
                final_velocity_tex = m.resource;
                InterlockedExchange(&final_velocity_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                InterlockedExchange(&final_velocity_state_valid, 0);
            }
            if (root == 17 && slot == 5 && w == (UINT)sw && h == (UINT)sh) forensic_stencil_tex = m.resource;
        }
    }
    InterlockedExchange(&done, 1);
}

/* Capture the gameplay resolve and velocity passes; evaluate at the FinalCombine boundary. */
static void count_frame(void);
static void STDMETHODCALLTYPE hook_DrawInstanced(ID3D12GraphicsCommandList *cl, UINT vc, UINT ic, UINT sv, UINT si) {
    if (!fm5_live()) { real_DrawInstanced(cl, vc, ic, sv, si); return; }
    ListState *s = state_for(cl);
    compute_hooks_arm(cl);
    rear_before_writer(cl,s);
    latch_scene_geometry_camera(s);
    latch_cockpit_object_transform(s);
    if (shadow_skip_draw(s, 0, vc, ic, 0, 0, si)) return;
    /* no non-indexed or offscreen draw suppression. */
    if (ui_layer_draw(cl, s, vc, ic, sv, si)) return;
    if (ui_should_defer(s, 0) && defer_ui_draw(s, FALSE, vc, ic, sv, 0, 0, si)) return;
    ID3D12PipelineState *variant = NULL, *recon_variant = NULL;
    int role = s ? pso_lookup(s->pso, &variant, &recon_variant) : ROLE_NONE;
    colorwriter_record_color_writer(s, vc);
    prepare_draw_viewport(cl, s, vc, FALSE);
    note_semantic_classes(s);
    if (s && role == ROLE_FINAL_COMBINE) {
        refresh_finalcombine_class_texture(s);
        find_finalcombine_velocity_input_once(s);
        refresh_object_mv_from_finalcombine(s);
        count_frame();
        run_dlss_pre_final(cl, s);
        shadow_replay(cl, s); replay_deferred_ui(cl, s); ui_layer_composite(cl, s);
        real_DrawInstanced(cl, vc, ic, sv, si);
        return;
    }
    if (s && should_dispatch_resolve(role)) {
        LONG64 ev = InterlockedIncrement64(&phase_event_seq);
        LONG64 pr = InterlockedCompareExchange64(&present_count, 0, 0);
        BOOL scene_ok = note_scene_color(s);
        LONG64 rs = scene_ok ? InterlockedIncrement64(&resolve_seq) : 0;
        if (scene_ok) {
            LONG old_role = InterlockedExchange(&active_resolve_role, role);
            if (old_role != role)
                log_msg("FM5 [camera jitter] scene resolve family -> %s scene_color=%p resolve=%lld",
                        role_name(role), (void*)scene_color, rs);
        }
        if (scene_ok) {
            InterlockedExchange64(&resolve_last_present, pr);
            InterlockedExchange64(&resolve_last_event, ev);
        }
        real_DrawInstanced(cl, vc, ic, sv, si);
        return;
    }
    if (role == ROLE_MV && s && s->num_vp) {
        capture_mv_depth_source(s);
        forensic_snapshot_mv_constants(s);
        /* Always remember FM5's real GenerateVelocity RTV, even while DLAA uses the
           custom reconstruction. FinalCombine binding capture needs this pointer as
           the native-reference identity. */
        int native_target_captured = capture_native_mv_target(s);
        /* Observe FM5 GenerateVelocity but never replay or edit it. */
        real_DrawInstanced(cl, vc, ic, sv, si);
        if (native_target_captured) note_mv_complete(cl, "native-reference-only");
        return;
    }
    real_DrawInstanced(cl, vc, ic, sv, si);
}

static void view_note_cockpit_material(const ListState *s,UINT count){
    /* Preserve rear load-path overhead: do not do per-draw hash lookups before opt-in. */
    if(!InterlockedCompareExchange(&view_gameplay_enabled,0,0))return;
    if(!s||!s->pso||!s->num_rtv||count<96||
       InterlockedCompareExchange(&active_resolve_role,0,0)!=ROLE_RESOLVE_2F4S)return;
    ScanPsoMapEntry *p=scan_find_pso(s->pso);
    if(!p || !((p->hash[0]==0x9ba471c3U&&p->hash[1]==0x6c5fb8d5U)||
               (p->hash[0]==0x70711649U&&p->hash[1]==0x9829856cU)))return;
    const ViewEntry *rt=view_find(s->rtv[0].ptr);
    LONG w=InterlockedCompareExchange(&scan_swap_w,0,0);
    LONG h=InterlockedCompareExchange(&scan_swap_h,0,0);
    if(!rt||w<=0||h<=0||rt->width!=(UINT)w||rt->height!=(UINT)h||
       (rt->format!=DXGI_FORMAT_R11G11B10_FLOAT &&
        rt->format!=DXGI_FORMAT_R10G10B10A2_UNORM))return;
    LONG64 rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    LONG64 old=InterlockedExchange64(&view_cockpit_last,rs);
    if(old==rs)return;
    InterlockedExchange(&view_cockpit_streak,
        old==rs-1?InterlockedCompareExchange(&view_cockpit_streak,0,0)+1:1);
    static volatile LONG64 count_log;
    LONG64 n=InterlockedIncrement64(&count_log);
    if(n<=4||(n%600)==0)
        log_msg("FM5 [view] COCKPIT POSITIVE n=%lld resolve=%lld indices=%u consecutive=%ld (AX material hash)",
          n,rs,count,InterlockedCompareExchange(&view_cockpit_streak,0,0));
}

static void STDMETHODCALLTYPE hook_DrawIndexedInstanced(ID3D12GraphicsCommandList *cl, UINT index_count,
                                                        UINT instance_count, UINT start_index,
                                                        INT base_vertex, UINT start_instance) {
    if (!fm5_live()) { real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance); return; }
    ListState *s = state_for(cl);
    cs_native_pending=0;
    if(rear_active())rear_scene_note_geometry(s,1,index_count);
    latch_scene_geometry_camera(s);
    latch_cockpit_object_transform(s);
    view_note_cockpit_material(s,index_count);
    if (shadow_skip_draw(s, 1, index_count, instance_count, start_index, base_vertex, start_instance)) return;
    if (ui_should_defer(s, 1) && defer_ui_draw(s, TRUE, index_count, instance_count, 0, start_index, base_vertex, start_instance)) return;
    ID3D12PipelineState *variant = NULL, *recon_variant = NULL;
    int role = s ? pso_lookup(s->pso, &variant, &recon_variant) : ROLE_NONE;
    colorwriter_record_color_writer(s, index_count);
    prepare_draw_viewport(cl, s, index_count, TRUE);
    note_semantic_classes(s);
    if(rear_active())(void)rear_jitter_viewport(cl,s,index_count,TRUE);
    if (s && role == ROLE_FINAL_COMBINE) {
        refresh_finalcombine_class_texture(s);
        find_finalcombine_velocity_input_once(s);
        refresh_object_mv_from_finalcombine(s);
        count_frame();
        run_dlss_pre_final(cl, s);
        shadow_replay(cl, s); replay_deferred_ui(cl, s);
        real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
        return;
    }
    if (s && should_dispatch_resolve(role)) {
        LONG64 ev = InterlockedIncrement64(&phase_event_seq);
        LONG64 pr = InterlockedCompareExchange64(&present_count, 0, 0);
        BOOL scene_ok = note_scene_color(s);
        LONG64 rs = scene_ok ? InterlockedIncrement64(&resolve_seq) : 0;
        if (scene_ok) {
            LONG old_role = InterlockedExchange(&active_resolve_role, role);
            if (old_role != role)
                log_msg("FM5 [camera jitter] scene resolve family -> %s scene_color=%p resolve=%lld",
                        role_name(role), (void*)scene_color, rs);
        }
        if (scene_ok) {
            InterlockedExchange64(&resolve_last_present, pr);
            InterlockedExchange64(&resolve_last_event, ev);
        }
        real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
        return;
    }
    if (role == ROLE_MV && s && s->num_vp) {
        capture_mv_depth_source(s);
        forensic_snapshot_mv_constants(s);
        /* Always remember FM5's real GenerateVelocity RTV, even while DLAA uses the
           custom reconstruction. FinalCombine binding capture needs this pointer as
           the native-reference identity. */
        int native_target_captured = capture_native_mv_target(s);
        /* Observe FM5 GenerateVelocity but never replay or edit it. */
        real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
        if (native_target_captured) note_mv_complete(cl, "native-reference-only-indexed");
        return;
    }
    /* Captured BEFORE the native T34/T16 draw: exactly the still-visible
       scene under this mirror, not a guessed cubemap or painted road mask. */
    real_DrawIndexedInstanced(cl, index_count, instance_count, start_index, base_vertex, start_instance);
    if(cs_native_pending){
        cs_native_pending=0;
        car_shadow_capture(cl,s,index_count,instance_count,start_index,base_vertex,start_instance);
    }
    /* alternative 3072x1024 post-process may be indexed in bonnet. */
    objmv_object_draw(cl,s,index_count,instance_count,start_index,base_vertex,start_instance);
    mirror_mask_rasterize(cl,s,index_count,instance_count,start_index,base_vertex,start_instance);
}

/* ---------------------------------------------------------------- device hooks */

static void hook_command_list(ID3D12GraphicsCommandList *cl) {
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, Reset), (void *)hook_Reset, (void **)&real_Reset);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetPipelineState), (void *)hook_SetPipelineState, (void **)&real_SetPipelineState);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, OMSetRenderTargets), (void *)hook_OMSetRenderTargets, (void **)&real_OMSetRenderTargets);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, OMSetStencilRef), (void *)hook_OMSetStencilRef, (void **)&real_OMSetStencilRef);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, RSSetViewports), (void *)hook_RSSetViewports, (void **)&real_RSSetViewports);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, RSSetScissorRects), (void *)hook_RSSetScissorRects, (void **)&real_RSSetScissorRects);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, ClearDepthStencilView), (void *)hook_ClearDepthStencilView, (void **)&real_ClearDepthStencilView);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, DrawInstanced), (void *)hook_DrawInstanced, (void **)&real_DrawInstanced);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, DrawIndexedInstanced), (void *)hook_DrawIndexedInstanced, (void **)&real_DrawIndexedInstanced);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, IASetPrimitiveTopology), (void *)hook_IASetPrimitiveTopology, (void **)&real_IASetPrimitiveTopology);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, IASetIndexBuffer), (void *)hook_IASetIndexBuffer, (void **)&real_IASetIndexBuffer);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, IASetVertexBuffers), (void *)hook_IASetVertexBuffers, (void **)&real_IASetVertexBuffers);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, ResourceBarrier), (void *)hook_ResourceBarrier, (void **)&real_ResourceBarrier);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetDescriptorHeaps), (void *)hook_SetDescriptorHeaps, (void **)&real_SetDescriptorHeaps);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetComputeRootSignature), (void *)hook_SetComputeRootSignature, (void **)&real_SetComputeRootSignature);

    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootSignature), (void *)hook_SetGraphicsRootSignature, (void **)&real_SetGraphicsRootSignature);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootDescriptorTable), (void *)hook_SetGraphicsRootDescriptorTable, (void **)&real_SetGraphicsRootDescriptorTable);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstant), (void *)hook_SetGraphicsRoot32BitConstant, (void **)&real_SetGraphicsRoot32BitConstant);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstants), (void *)hook_SetGraphicsRoot32BitConstants, (void **)&real_SetGraphicsRoot32BitConstants);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootConstantBufferView), (void *)hook_SetGraphicsRootConstantBufferView, (void **)&real_SetGraphicsRootConstantBufferView);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootShaderResourceView), (void *)hook_SetGraphicsRootShaderResourceView, (void **)&real_SetGraphicsRootShaderResourceView);
    patch_slot(VT_SLOT(cl, ID3D12GraphicsCommandListVtbl, SetGraphicsRootUnorderedAccessView), (void *)hook_SetGraphicsRootUnorderedAccessView, (void **)&real_SetGraphicsRootUnorderedAccessView);
}

static HRESULT STDMETHODCALLTYPE hook_CreateCommandList(ID3D12Device *dev, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                                        ID3D12CommandAllocator *alloc, ID3D12PipelineState *pso,
                                                        REFIID riid, void **out) {
    if (!fm5_live()) return real_CreateCommandList(dev, mask, type, alloc, pso, riid, out);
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


/* ---------------------------------------------------------------- hotkeys */

static BOOL process_is_foreground(void) {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) {
        GetWindowThreadProcessId(fg, &pid);
    }
    return pid == GetCurrentProcessId();
}

static void poll_f11(void) {
    static SHORT last;
    SHORT now = GetAsyncKeyState(VK_F11) & 0x8000;
    if (!process_is_foreground()) { last = now; return; }
    if (now && !last) {
        dlss_toggle();
    }
    last = now;
}

static BOOL ctrl_shift_down(void) {
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
           (GetAsyncKeyState(VK_SHIFT) & 0x8000);
}

static volatile LONG hotkey_thread_started;

static DWORD WINAPI hotkey_thread_main(LPVOID unused) {
    (void)unused;
    for (;;) {
        if (fm5_live()) {
            poll_f11();
            poll_preset_key();
        }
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
        log_msg("FM5 SELF-MV hotkey thread failed to start (error %lu)", GetLastError());
        return;
    }
    CloseHandle(thread);
}

/* Once per scene frame (called from the FinalCombine draw): old textures are released 8 frames after they were
   replaced. This used to count Presents; the Steam overlay hooks Present too and the two hooks together crashed
   the game at launch, so this engine does not hook Present at all. */
/* Start the one-time shader setup in the menu instead of at the race start: once DLAA has run for ~5 s
   (scene size known, NGX and the rear bridge up), the low-priority prewarm worker compiles everything, so
   the first race starts with all shaders ready. The split/mirror gates still wait for real gameplay. */
static void menu_prewarm_tick(void){
    static LONG64 first_seen=-1;
    if(InterlockedCompareExchange(&view_prewarm_state,0,0)!=0)return;
    if(!self_mv_tex||self_mv_w<256||self_mv_h<256||!dlss_enabled()||!dlss_rear_bridge_available()){first_seen=-1;return;}
    LONG64 now=InterlockedCompareExchange64(&present_count,0,0);
    if(first_seen<0){first_seen=now;return;}
    if(now-first_seen<300)return;
    log_msg("FM5 menu prewarm: starting one-time shader setup before the race (present=%lld)",(long long)now);
    view_start_prewarm(self_mv_w,self_mv_h);
}
static void count_frame(void) {
    InterlockedIncrement64(&present_count);
    menu_prewarm_tick();
    AcquireSRWLockExclusive(&mv_lock);
    for (int i = 0; i < 16; ++i) {
        if (retired[i] && present_count - retired_at[i] > 8) {
            ID3D12Resource_Release(retired[i]);
            retired[i] = NULL;
        }
    }
    ReleaseSRWLockExclusive(&mv_lock);
}

/* ---------------------------------------------------------------- entry points used by the shared core */

void fm5_engine_init(HINSTANCE inst) {
    InitializeCriticalSection(&log_lock);
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(inst, path, MAX_PATH);
    while (n && path[n - 1] != L'\\') {
        --n;
    }
    memcpy(module_dir, path, n * sizeof(wchar_t));
    module_dir[n] = 0;
    /* Logging is opt-in: create fm5_dlaa_debug.txt next to dxgi.dll to get fm5_dlaa.log. */
    lstrcpyW(path + n, L"fm5_dlaa_debug.txt");
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
        lstrcpyW(path + n, L"fm5_dlaa.log");
        log_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    log_msg("FM5 engine selected");
}

void fm5_device_created(void *device_out) {
    if (device_out && !g_device) {
        ID3D12Device *dev = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)device_out, &IID_ID3D12Device, (void **)&dev))) {
            g_device = dev; /* keep the reference for the process lifetime */
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateGraphicsPipelineState), (void *)hook_CreateGraphicsPipelineState, (void **)&real_CreateGraphicsPipelineState);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateCommandList), (void *)hook_CreateCommandList, (void **)&real_CreateCommandList);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateCommittedResource), (void *)hook_CreateCommittedResource, (void **)&real_CreateCommittedResource);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreatePlacedResource), (void *)hook_CreatePlacedResource, (void **)&real_CreatePlacedResource);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateRootSignature), (void *)hook_CreateRootSignature, (void **)&real_CreateRootSignature);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateShaderResourceView), (void *)hook_CreateShaderResourceView, (void **)&real_CreateShaderResourceView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateConstantBufferView), (void *)hook_CreateConstantBufferView, (void **)&real_CreateConstantBufferView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateUnorderedAccessView), (void *)hook_CreateUnorderedAccessView, (void **)&real_CreateUnorderedAccessView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CopyDescriptorsSimple), (void *)hook_CopyDescriptorsSimple, (void **)&real_CopyDescriptorsSimple);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CopyDescriptors), (void *)hook_CopyDescriptors, (void **)&real_CopyDescriptors);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateRenderTargetView), (void *)hook_CreateRenderTargetView, (void **)&real_CreateRenderTargetView);
            patch_slot(VT_SLOT(dev, ID3D12DeviceVtbl, CreateDepthStencilView), (void *)hook_CreateDepthStencilView, (void **)&real_CreateDepthStencilView);
            patch_slot(VT_SLOT(dev, ID3D12Device1Vtbl, CreatePipelineLibrary), (void *)hook_CreatePipelineLibrary, (void **)&real_CreatePipelineLibrary);
            dlss_init(dev);
            dlss_init(dev);
            log_msg("D3D12 device hooked (FM5 engine)");
        }
    }
}

void fm5_swapchain_created(IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGISwapChain1 *sc) {
    (void)hwnd;
    if (desc->Width >= 3000u && desc->Height >= 1700u && !main_game_queue) {
        ID3D12CommandQueue *q = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(device, &IID_ID3D12CommandQueue, (void **)&q)) && q) {
            if (!main_game_queue) {
                main_game_queue = q;
                main_swapchain = (IDXGISwapChain *)sc;
            } else ID3D12CommandQueue_Release(q);
        }
    }
    if ((UINT64)desc->Width * desc->Height > (UINT64)(UINT)scan_swap_w * (UINT)scan_swap_h) {
        InterlockedExchange(&scan_swap_w, (LONG)desc->Width);
        InterlockedExchange(&scan_swap_h, (LONG)desc->Height);
    }
    ensure_hotkey_thread();
    log_msg("swap chain %ux%u format %d hooked", desc->Width, desc->Height, (int)desc->Format);
}
