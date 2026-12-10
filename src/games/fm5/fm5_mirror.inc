/* Rear-view mirror DLAA.
 * The game renders the rear camera into a native 3072x1024 target. This file
 * builds rear motion vectors, runs a separate NGX DLAA feature on that target in
 * the same frame (inline on the game's command list), and composites the result
 * where the game samples the mirror image.
 * Rear modes (Ctrl+Shift+] next, Ctrl+Shift+[ previous): 70 camera MVs, 178 world + rear NGX in
 * cockpit view, 208 optical-flow MVs plus object markers.
 * World 4K inputs are never sent to the rear NGX feature.
 */
#define REAR_W 3072u
#define REAR_H 1024u
#define REAR_READ (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
static volatile LONG rear_scene_mode=88; /* AX's verified aligned 92% mode */
static volatile LONG rear_ready; /* 0 no, 1 preparing, 2 ready, 3 failed */
static volatile LONG64 rear_mode_enter_resolve=-100;
/* A diagnostic may run before the regular mirror-isolation bit is set.
   It never evaluates NGX or alters the 4K world source. */
/* pristine rear capture, populated before the game's RT->SRV handoff. */
/* exact bonnet mode 70 RAW/NGX/FINAL capture.
   Keep a private copy of the native T34 image before the compositor overwrites
   it, then reuse the shared Ctrl+Shift+F10 capture worker from hooks.c. */
static ID3D12Resource *rear_raw_copy;
static volatile LONG rear_raw_failed;

 
static int rear_active(void){return
    InterlockedCompareExchange(&rear_ready,0,0)==2 &&
    dlss_rear_bridge_available() &&
    InterlockedCompareExchange(&rear_scene_mode,0,0)==88 &&
    InterlockedCompareExchange(&view_gameplay_enabled,0,0) &&
    InterlockedCompareExchange(&view_prewarm_state,0,0)==2 &&
    InterlockedCompareExchange(&world_mode,0,0)==3 &&
    view_current()!=1 && dlss_enabled() && view_mirror_isolated();
}
static volatile LONG rear_scene_failed,rear_scene_busy;
static SRWLOCK rear_scene_lock=SRWLOCK_INIT;
static ID3D12Resource *rear_scene,*rear_scene_depth,*rear_scene_prev,*rear_scene_mv;
static ID3D12Resource *rear_native_resource(void){return rear_scene;}
static D3D12_RESOURCE_STATES rear_scene_state=D3D12_RESOURCE_STATE_RENDER_TARGET;
static D3D12_RESOURCE_STATES rear_scene_depth_state=D3D12_RESOURCE_STATE_DEPTH_WRITE;
static LONG64 rear_scene_prev_resolve=-1,rear_scene_eval_resolve=-1;
static float rear_scene_origin[3],rear_scene_clip[16],rear_scene_prev_origin[3],rear_scene_prev_clip[16];
static int rear_scene_prev_valid;
static LONG64 rear_jitter_jittered_resolve=-1,rear_jitter_used_resolve=-1;
static ID3D12Resource *rear_jitter_jittered_color;
static volatile LONG64 rear_jitter_draws,rear_jitter_frames;
static ID3D12DescriptorHeap *rear_scene_srv_heap,*rear_scene_rtv_heap;
static ID3D12Resource *rear_scene_srv_resource;
static D3D12_CPU_DESCRIPTOR_HANDLE rear_scene_mv_rtv;
static ID3D12RootSignature *rear_scene_rs;
static ID3D12PipelineState *rear_scene_pso;
static volatile LONG64 rear_scene_evals,rear_scene_misses;
static float rear_jitter_radical_inverse(UINT idx, UINT base){
    float f=1.0f/(float)base,result=0.0f;
    while(idx){result+=f*(float)(idx%base);idx/=base;f/=(float)base;}
    return result;
}
static void rear_jitter_for_resolve(LONG64 rs,float *x,float *y){
    UINT i=(UINT)((rs&7LL)+1LL); /* 8-phase Halton */
    *x=rear_jitter_radical_inverse(i,2u)-0.5f;
    *y=rear_jitter_radical_inverse(i,3u)-0.5f;
}
static BOOL rear_jitter_viewport(ID3D12GraphicsCommandList *cl,ListState *s,UINT count,BOOL indexed){
    LONG mode=71;
    if(!rear_active())return FALSE;
    if((!indexed&&count<=6u)||!dlss_enabled()||
       !s||!s->num_vp||s->num_vp>4||
       !s->num_rtv||!s->has_dsv||!s->pso)return FALSE;
    const ViewEntry *rt=view_find(s->rtv[0].ptr);
    const ViewEntry *dv=view_find(s->dsv.ptr);
    if(!rt||!dv||!rt->resource||!dv->resource||
       rt->width!=REAR_W||rt->height!=REAR_H||
       dv->width!=REAR_W||dv->height!=REAR_H||
       rt->format!=DXGI_FORMAT_R11G11B10_FLOAT)return FALSE;
    /* Prevent accidentally jittering a different 3072-size render pass. */
    if(s->vp[0].Width<3071.5f||s->vp[0].Width>3072.5f||
       s->vp[0].Height<1023.5f||s->vp[0].Height>1024.5f)return FALSE;
    LONG64 rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    float jx,jy;rear_jitter_for_resolve(rs,&jx,&jy);
    D3D12_VIEWPORT vp[4];memcpy(vp,s->vp,s->num_vp*sizeof(D3D12_VIEWPORT));
    for(UINT i=0;i<s->num_vp;++i){vp[i].TopLeftX+=jx;vp[i].TopLeftY+=jy;}
    real_RSSetViewports(cl,s->num_vp,vp);
    s->vp_jittered=TRUE;
    LONG64 n=InterlockedIncrement64(&rear_jitter_draws);
    LONG64 was=InterlockedExchange64(&rear_jitter_jittered_resolve,rs);
    rear_jitter_jittered_color=rt->resource;
    if(was!=rs){
        LONG64 frame=InterlockedIncrement64(&rear_jitter_frames);
        if(frame<=8||(frame%300)==0)
          log_msg("FM5 [rear jitter] REAR GEOMETRY JITTER frame=%lld resolve=%lld mode=%ld draws=%lld offset=(%.5f,%.5f) source=%p (4K/T16 untouched)",
                  frame,rs,mode,n,jx,jy,(void*)rt->resource);
    }
    return TRUE;
}
static void rear_scene_barrier_observe(const D3D12_RESOURCE_BARRIER *b,UINT n){
    if(!b||!n||!InterlockedCompareExchange(&rear_scene_mode,0,0))return;
    AcquireSRWLockExclusive(&rear_scene_lock);
    for(UINT i=0;i<n;++i){
        if(b[i].Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)continue;
        const D3D12_RESOURCE_TRANSITION_BARRIER *t=&b[i].Transition;
        if(t->pResource==rear_scene &&
           (t->Subresource==0u||t->Subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
            rear_scene_state=t->StateAfter;
        if(t->pResource==rear_scene_depth){
            if(t->Subresource==0u||t->Subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
                rear_scene_depth_state=t->StateAfter;
        }
    }
    ReleaseSRWLockExclusive(&rear_scene_lock);
}
/* Read the root22 selector and camera-relative shader rows of the rear
   geometry; only one substantial 3072 geometry draw per resolve. */
static void rear_scene_note_geometry(const ListState *s,UINT indexed,UINT count){
    if(!s||!indexed||count<100u||!rear_active()||
       !s->num_rtv||!s->has_dsv||
       !(s->constants_mask&(1u<<3))||s->constants_count[3]<1u||
       !(s->cbv_mask&(1u<<22)))return;
    LONG64 rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    if(rs==InterlockedCompareExchange64(&rear_scene_resolve,0,0))return;
    const ViewEntry *rt=view_find(s->rtv[0].ptr),*dv=view_find(s->dsv.ptr);
    if(!rt||!dv||!rt->resource||!dv->resource||
       rt->width!=REAR_W||rt->height!=REAR_H||dv->width!=REAR_W||dv->height!=REAR_H||
       rt->format!=DXGI_FORMAT_R11G11B10_FLOAT)return;
    UINT idx=(s->constants[3][0]>>8)&15u;
    UINT64 cb22=(UINT64)s->cbv[22];
    float org[4],clip[16];
    if(!cb22||!read_cb_range_bytes(cb22,(SIZE_T)(idx+8u)*16u,org,sizeof(org))||
       !read_cb_range_bytes(cb22,(SIZE_T)(idx+16u)*16u,clip,sizeof(clip))||
       !self_matrix_finite(clip))return;
    AcquireSRWLockExclusive(&rear_scene_lock);
    /* Only the first qualifying draw in the resolve owns this camera sample.
       The shader-captured 3072 geometry uses identical camera rows per draw. */
    if(rear_scene_resolve!=rs){
        rear_scene=rt->resource;rear_scene_depth=dv->resource;
        rear_scene_resolve=rs;
        rear_scene_state=D3D12_RESOURCE_STATE_RENDER_TARGET;
        rear_scene_depth_state=D3D12_RESOURCE_STATE_DEPTH_WRITE;
        memcpy(rear_scene_origin,org,3*sizeof(float));
        memcpy(rear_scene_clip,clip,sizeof(rear_scene_clip));
    }
    ReleaseSRWLockExclusive(&rear_scene_lock);
}
static void rear_scene_depth_transition(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,
                                  D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to){
    if(from==to)return;
    D3D12_RESOURCE_BARRIER b;memset(&b,0,sizeof(b));
    b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource=r;
    /* R32G8X24: depth plane is subresource 0, stencil plane 1 untouched. */
    b.Transition.Subresource=0u;
    b.Transition.StateBefore=from;b.Transition.StateAfter=to;
    real_ResourceBarrier(cl,1,&b);
}
static int rear_scene_pipeline(void){
    if(rear_scene_mv&&rear_scene_rs&&rear_scene_pso&&rear_scene_srv_heap&&rear_scene_rtv_heap)return 1;
    if(InterlockedCompareExchange(&rear_scene_failed,0,0)||!g_device)return 0;
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll");
    HMODULE dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *vb=NULL,*pb=NULL,*sig=NULL,*err=NULL,*serr=NULL;
    HRESULT hr=E_FAIL;
    if(!compile||!serialize)goto failed;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td;memset(&td,0,sizeof(td));
    td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width=REAR_W;td.Height=REAR_H;td.DepthOrArraySize=1;td.MipLevels=1;
    td.Format=DXGI_FORMAT_R16G16_FLOAT;td.SampleDesc.Count=1;
    td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,
        REAR_READ,NULL,&IID_ID3D12Resource,(void**)&rear_scene_mv);
    if(FAILED(hr)||!rear_scene_mv)goto failed;
    ID3D12Resource_SetName(rear_scene_mv,L"Azimuth [rear scene] Native 3072 Rear Scene UV Motion Vectors");
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=1;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&rear_scene_rtv_heap);
    if(FAILED(hr)||!rear_scene_rtv_heap)goto failed;
    rear_scene_mv_rtv=cpu_handle(rear_scene_rtv_heap,0,0);
    ID3D12Device_CreateRenderTargetView(g_device,rear_scene_mv,NULL,rear_scene_mv_rtv);
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&rear_scene_srv_heap);
    if(FAILED(hr)||!rear_scene_srv_heap)goto failed;
    static const char vs[]=
      "float4 main(uint id:SV_VertexID):SV_POSITION{float2 p=float2((id<<1)&2,id&2);"
      "return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char ps[]=
      "Texture2D<float> Z:register(t0);"
      "cbuffer B:register(b0){row_major float4x4 Prev;row_major float4x4 InvCur;float4 DeltaReset;float4 RasterJitter;}"
      "float2 main(float4 p:SV_POSITION):SV_Target{"
      "uint2 q=(uint2)p.xy;uint w,h;Z.GetDimensions(w,h);"
      "float z=Z.Load(int3(q,0));"
      "if(DeltaReset.w>.5||z!=z||z<=1e-7||z>1)return float2(0,0);"
      "float2 uv=(float2(q)+.5)/float2(w,h);"
      "float2 unjittered=uv-RasterJitter.xy;"
      "float4 cp=mul(InvCur,float4(unjittered.x*2-1,1-unjittered.y*2,z,1));"
      "if(cp.w!=cp.w||abs(cp.w)<1e-9)return float2(0,0);"
      "float3 world=cp.xyz/cp.w+DeltaReset.xyz;"
      "float4 old=mul(Prev,float4(world,1));"
      "if(old.w!=old.w||old.w<=1e-8)return float2(0,0);"
      "float2 last=float2(old.x/old.w*.5+.5,.5-old.y/old.w*.5)+RasterJitter.zw;"
      "float2 velocity=last-uv;"
      "if(DeltaReset.w < -1.0)velocity+=RasterJitter.xy-RasterJitter.zw;"      "if(any(abs(velocity)>.3)||any(velocity!=velocity))return float2(0,0);"
      "return velocity;}";
    hr=compile(vs,sizeof(vs)-1,"rear_scene_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&vb,&err);
    if(FAILED(hr)||!vb)goto failed;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(ps,sizeof(ps)-1,"rear_scene_ps",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&pb,&err);
    if(FAILED(hr)||!pb)goto failed;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    D3D12_DESCRIPTOR_RANGE dr;memset(&dr,0,sizeof(dr));
    dr.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;dr.NumDescriptors=1;
    D3D12_ROOT_PARAMETER rp[2];memset(rp,0,sizeof(rp));
    rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[0].DescriptorTable.NumDescriptorRanges=1;rp[0].DescriptorTable.pDescriptorRanges=&dr;
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].Constants.ShaderRegister=0;rp[1].Constants.Num32BitValues=40;
    D3D12_ROOT_SIGNATURE_DESC rdesc;memset(&rdesc,0,sizeof(rdesc));
    rdesc.NumParameters=2;rdesc.pParameters=rp;
    rdesc.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rdesc,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&serr);
    if(FAILED(hr)||!sig)goto failed;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),
        sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&rear_scene_rs);
    if(FAILED(hr)||!rear_scene_rs)goto failed;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.pRootSignature=rear_scene_rs;
    pd.VS.pShaderBytecode=vb->lpVtbl->GetBufferPointer(vb);
    pd.VS.BytecodeLength=vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode=pb->lpVtbl->GetBufferPointer(pb);
    pd.PS.BytecodeLength=pb->lpVtbl->GetBufferSize(pb);
    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.RTVFormats[0]=DXGI_FORMAT_R16G16_FLOAT;pd.NumRenderTargets=1;
    hr=ID3D12Device_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&rear_scene_pso);
    if(FAILED(hr)||!rear_scene_pso)goto failed;
    log_msg("FM5 GPU NATIVE REAR MV PSO READY 3072x1024, independent private evaluation optional");
    if(vb)vb->lpVtbl->Release(vb);if(pb)pb->lpVtbl->Release(pb);
    if(sig)sig->lpVtbl->Release(sig);if(err)err->lpVtbl->Release(err);
    if(serr)serr->lpVtbl->Release(serr);if(cm)FreeLibrary(cm);return 1;
failed:
    InterlockedExchange(&rear_scene_failed,1);
    log_msg("FM5 [rear scene] GPU MV PIPELINE FAILED 0x%08lx %.240s; experiment disabled",
        (unsigned long)hr,err?(const char*)err->lpVtbl->GetBufferPointer(err):
        (serr?(const char*)serr->lpVtbl->GetBufferPointer(serr):"no compiler details"));
    if(vb)vb->lpVtbl->Release(vb);if(pb)pb->lpVtbl->Release(pb);
    if(sig)sig->lpVtbl->Release(sig);if(err)err->lpVtbl->Release(err);
    if(serr)serr->lpVtbl->Release(serr);if(cm)FreeLibrary(cm);return 0;
}
/* GPU-isolated rear-scene NGX. NO NGX commands or compute-root hooks
 * execute on FM5's graphics command lists. The only inline work is three
 * state-preserving copies into private, non-game resources. The captured
 * swapchain's DIRECT queue signals a fence at Present; a *different* DIRECT
 * queue waits on that fence before executing the private NGX command list.
 * Mode 4 makes four color/output comparison pairs per activation. No mode
 * ever writes the filtered output back into a game texture. */
typedef struct StagingSlot {
    ID3D12Resource *color,*depth,*mv,*readback_in,*readback_out,*feedback;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *cmd;
    /* 0 free; 1 staging; 2 staged; 3 dispatching; 4 private GPU in flight;
       5 sampled by game list; 6 game-queue sample in flight; 7 private image ready. */
    volatile LONG state;
    UINT64 done_value,retire_value;
    LONG64 resolve;
    LONG mode,session,frame,ui_mode;
    ID3D12Resource *actual_mv_input; /* camera/flow/root23, exact NGX evaluation input */
    float jitter_x,jitter_y; /* AK metadata of the actual rear raster phase */
    int copied_once,has_readback,feedback_once,feedback_valid;
    float object_markers[36]; /* first 8 uv+current-to-prev vectors, then count */
} StagingSlot;
static ID3D12CommandQueue *main_game_queue;
static IDXGISwapChain *main_swapchain;
/* Private NGX writes to its own output; only a completed immutable snapshot
   may be sampled by FM5's command list. No live inline NGX commands. */

static int make_texture(DXGI_FORMAT fmt,D3D12_RESOURCE_FLAGS flags,ID3D12Resource **out){
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d;memset(&d,0,sizeof(d));
    d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width=REAR_W;d.Height=REAR_H;d.DepthOrArraySize=1;d.MipLevels=1;
    d.Format=fmt;d.SampleDesc.Count=1;d.Flags=flags;
    HRESULT hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,
        &d,D3D12_RESOURCE_STATE_COPY_DEST,NULL,&IID_ID3D12Resource,(void**)out);
    return SUCCEEDED(hr)&&*out;
}

/* guarded LIVE rear-scene AA from *completed* previous-frame NGX.
   This is not same-frame DLAA: private NGX runs after Present, so we
   reproject its prior frame with verified native camera/depth MVs, color-
   clamp outliers and composite on the original game list via a graphics PSO.
   This avoids NGX's compute-root-state side effects entirely. */

/* game-queue-only, filtered DISPLAY output continuity. The native
   T34 rear NGX still runs on an independent queue at present time. These
   two resources are NOT the private NGX slots: they hold the last image
   displayed by the GAME, plus its corresponding native depth plane.
   Missing NGX frames are reconstructed using clean current-frame MVs.
   Never enqueue a GPU or CPU wait for this history path. */

/* verified shader hash for the post-geometry 3072x1024 writer. */
static int rear_is_writer(const ScanPsoMapEntry *m,const ViewEntry *rt){
    return m&&rt&&rt->resource&&rt->width==REAR_W&&rt->height==REAR_H&&
       rt->format==DXGI_FORMAT_R11G11B10_FLOAT&&
       m->hash[0]==0x5ce6df95u&&m->hash[1]==0x524c38bdu;
}
/* Called on an original *offscreen* postprocess draw before the game samples
 * its t4 panorama. No world-color copy or world NGX inputs are changed here. */
static ID3D12PipelineState *rear_compose_comp_pso;
/* Forward declaration for mode 7, defined later with the compositor resources. */
static ID3D12Resource *rear_compose_comp_tex;
/* Debug compositor RTV is declared later with the compositor allocation. */
static D3D12_CPU_DESCRIPTOR_HANDLE rear_compose_comp_rtv;
/* depth-tested rear-geometry object velocity experiment.
 * Only enabled by modes 10/11/12. The game draw executes first, unchanged;
 * a duplicate original VS then depth-tests into our R16G16 velocity overlay.
 * PS blending receives the per-draw motion correction through the dynamic
 * blend factor, so the game's root descriptors and VS are left intact.
 * The overlay holds ONLY object-specific motion; camera reprojection is still
 * calculated per pixel from the matching native rear depth on the writer.
 * Rotation/deformation requires vertex-accurate previous transforms and is
 * not solved by a single per-draw centroid motion vector. */
#define OBJMV_OBJECT_CAP 8192u
typedef struct {
    UINT64 key;
    LONG64 frame,prev_frame;
    float current[16],prev[16];
} ObjectHistory;
static ObjectHistory objmv_objects[OBJMV_OBJECT_CAP];
static ID3D12Resource *objmv_obj_tex;
static ID3D12DescriptorHeap *objmv_rtv_heap,*objmv_mv_srv_heap,*objmv_dbg_srv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE objmv_obj_rtv;
static ID3D12RootSignature *objmv_rs;
static ID3D12PipelineState *objmv_full_pso,*objmv_debug_pso;
static BYTE *objmv_object_ps;static SIZE_T objmv_object_ps_len;
static volatile LONG objmv_failed;
static LONG64 objmv_finished_resolve=-1;
static volatile LONG64 objmv_object_tests;
/* diagnostics: object-center markers are independent of native PSO replay.
   Store only successful root23 history matches from the current rear resolve. */
#define OBJMARK_MARK_CAP 8u
static LONG64 objmark_marker_resolve=-1;
static UINT objmark_marker_count;
static UINT64 objmark_marker_keys[OBJMARK_MARK_CAP];
static float objmark_marker_data[OBJMARK_MARK_CAP][4];
/* marker depth and conservative projected extent (not an object-ID mask). */
static float objmark_marker_extra[OBJMARK_MARK_CAP][3];
static SRWLOCK objmark_marker_lock=SRWLOCK_INIT;
static int objmark_project_current(const float pos[3],float *u,float *v){
    float p[4]={pos[0]-rear_scene_origin[0],pos[1]-rear_scene_origin[1],
                pos[2]-rear_scene_origin[2],1.f},q[4];
    for(UINT i=0;i<4;++i){q[i]=0;for(UINT j=0;j<4;++j)q[i]+=rear_scene_clip[i*4+j]*p[j];}
    if(!(q[3]>1e-5f)||!isfinite(q[0])||!isfinite(q[1])||!isfinite(q[3]))return 0;
    *u=q[0]/q[3]*.5f+.5f;*v=.5f-q[1]/q[3]*.5f;
    return isfinite(*u)&&isfinite(*v)&&*u>=0.f&&*u<=1.f&&*v>=0.f&&*v<=1.f;
}
static void objmark_mark_object(UINT64 key,LONG64 rs,const float p[3],float vx,float vy){
    float u=0,v=0;
    if(!objmark_project_current(p,&u,&v))return;
    AcquireSRWLockExclusive(&objmark_marker_lock);
    if(objmark_marker_resolve!=rs){objmark_marker_resolve=rs;objmark_marker_count=0;}
    UINT k=0;
    for(;k<objmark_marker_count;++k)if(objmark_marker_keys[k]==key)break;
    if(k< OBJMARK_MARK_CAP){
        if(k==objmark_marker_count){objmark_marker_keys[k]=key;++objmark_marker_count;}
        objmark_marker_data[k][0]=u;objmark_marker_data[k][1]=v;
        objmark_marker_data[k][2]=vx;
        objmark_marker_data[k][3]=vy;
        {float cp[4]={p[0]-rear_scene_origin[0],p[1]-rear_scene_origin[1],p[2]-rear_scene_origin[2],1.f};
         float qz=0,qw=0;for(UINT j=0;j<4;++j){qz+=rear_scene_clip[2*4+j]*cp[j];qw+=rear_scene_clip[3*4+j]*cp[j];}
         float z=(fabsf(qw)>1.e-5f)?qz/qw:0.f;
         float rad=(fabsf(qw)>1.e-5f)?(2200.f/fabsf(qw)):0.f;
         if(rad<18.f)rad=18.f;if(rad>220.f)rad=220.f;
         objmark_marker_extra[k][0]=isfinite(z)?z:0.f;
         objmark_marker_extra[k][1]=rad;
         objmark_marker_extra[k][2]=fmaxf(.006f,fabsf(z)*.35f);}

    }
    ReleaseSRWLockExclusive(&objmark_marker_lock);
}
 

/* immutable per-resolve snapshot for the optional depth-guided PSO.
 * [0..31] mark uv/full vectors; [32..55] depth/radius/tolerance;
 * [56] valid count. Strictly bounded at eight, never claim true IDs. */
static UINT objmark_snapshot(LONG64 rs,float out[60]){
    memset(out,0,60*sizeof(float));
    AcquireSRWLockShared(&objmark_marker_lock);
    UINT count=0;
    if(objmark_marker_resolve==rs){
        count=objmark_marker_count;if(count>OBJMARK_MARK_CAP)count=OBJMARK_MARK_CAP;
        for(UINT i=0;i<count;++i){
            memcpy(out+i*4,objmark_marker_data[i],4*sizeof(float));
            memcpy(out+32+i*3,objmark_marker_extra[i],3*sizeof(float));
        }
    }
    ReleaseSRWLockShared(&objmark_marker_lock);
    out[56]=(float)count;
    return count;
}
static int objmv_project_previous(const float pos[3],float *u,float *v){
    float p[4]={pos[0]-rear_scene_prev_origin[0],pos[1]-rear_scene_prev_origin[1],
                pos[2]-rear_scene_prev_origin[2],1.f},q[4];
    for(UINT i=0;i<4;++i){q[i]=0;for(UINT j=0;j<4;++j)q[i]+=rear_scene_prev_clip[i*4+j]*p[j];}
    if(!(q[3]>1e-5f)||!isfinite(q[0])||!isfinite(q[1])||!isfinite(q[3]))return 0;
    *u=q[0]/q[3]*.5f+.5f;*v=.5f-q[1]/q[3]*.5f;
    return isfinite(*u)&&isfinite(*v);
}
static ObjectHistory *objmv_get_history(UINT64 address){
    UINT key=(UINT)(((address>>8)*0x9E3779B97F4A7C15ull)>>51)&(OBJMV_OBJECT_CAP-1u);
    for(UINT probe=0;probe<16;++probe){
        ObjectHistory *e=&objmv_objects[(key+probe)&(OBJMV_OBJECT_CAP-1u)];
        if(!e->key || e->key==address){if(!e->key){e->key=address;e->frame=-1;e->prev_frame=-1;}return e;}
    }
    return NULL;
}
/* two FUNDAMENTALLY different private motion-field constructors.
 * 16: optical flow against prior independently copied rear color.
 * 17: root23 history -> depth-bounded per-object centroid correction.
 * Both write R16G16_FLOAT on the private queue, never game-owned resources.
 * They cannot repair same-frame display latency; feedback remains guarded. */

static int objmv_prepare(void){
    if(objmv_obj_tex&&objmv_rs&&objmv_full_pso&&objmv_debug_pso&&objmv_object_ps&&
       objmv_mv_srv_heap&&objmv_dbg_srv_heap)return 1;
    if(!g_device||!rear_scene_pipeline()||InterlockedCompareExchange(&objmv_failed,0,0))return 0;
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *vs=NULL,*op=NULL,*mp=NULL,*dp=NULL,*sig=NULL,*err=NULL;
    HRESULT hr=E_FAIL;
    if(!compile||!serialize)goto fail;
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td;memset(&td,0,sizeof(td));
    td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;td.Width=REAR_W;td.Height=REAR_H;
    td.DepthOrArraySize=1;td.MipLevels=1;td.Format=DXGI_FORMAT_R16G16_FLOAT;
    td.SampleDesc.Count=1;td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,
        REAR_READ,NULL,&IID_ID3D12Resource,(void **)&objmv_obj_tex);
    if(FAILED(hr)||!objmv_obj_tex)goto fail;
    ID3D12Resource_SetName(objmv_obj_tex,L"[object MV] depth-tested per-object correction 3072x1024");
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=1;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&objmv_rtv_heap);
    if(FAILED(hr)||!objmv_rtv_heap)goto fail;
    objmv_obj_rtv=cpu_handle(objmv_rtv_heap,0,0);
    ID3D12Device_CreateRenderTargetView(g_device,objmv_obj_tex,NULL,objmv_obj_rtv);
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hd.NumDescriptors=2;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&objmv_mv_srv_heap);
    if(FAILED(hr)||!objmv_mv_srv_heap)goto fail;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&objmv_dbg_srv_heap);
    if(FAILED(hr)||!objmv_dbg_srv_heap)goto fail;
    UINT inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv;memset(&sv,0,sizeof(sv));
    sv.Format=DXGI_FORMAT_R16G16_FLOAT;sv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;sv.Texture2D.MipLevels=1;
    ID3D12Device_CreateShaderResourceView(g_device,objmv_obj_tex,&sv,cpu_handle(objmv_mv_srv_heap,1,inc));
    ID3D12Device_CreateShaderResourceView(g_device,objmv_obj_tex,&sv,cpu_handle(objmv_dbg_srv_heap,1,inc));
    ID3D12Device_CreateShaderResourceView(g_device,rear_scene_mv,&sv,cpu_handle(objmv_dbg_srv_heap,0,inc));
    D3D12_DESCRIPTOR_RANGE dr;memset(&dr,0,sizeof(dr));
    dr.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;dr.NumDescriptors=2;
    D3D12_ROOT_PARAMETER rp[2];memset(rp,0,sizeof(rp));
    rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[0].DescriptorTable.NumDescriptorRanges=1;rp[0].DescriptorTable.pDescriptorRanges=&dr;
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].Constants.ShaderRegister=0;rp[1].Constants.Num32BitValues=40;
    D3D12_ROOT_SIGNATURE_DESC rs;memset(&rs,0,sizeof(rs));
    rs.NumParameters=2;rs.pParameters=rp;
    rs.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&err);
    if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),
        sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&objmv_rs);
    if(FAILED(hr)||!objmv_rs)goto fail;
    static const char vs_src[]=
        "float4 main(uint id:SV_VertexID):SV_POSITION{float2 p=float2((id<<1)&2,id&2);"
        "return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char obj_src[]="float4 main(float4 p:SV_POSITION):SV_Target{return float4(1,1,0,1);}";
    static const char mv_src[]=
        "Texture2D<float> Z:register(t0);Texture2D<float2> O:register(t1);"
        "cbuffer B:register(b0){row_major float4x4 Prev;row_major float4x4 InvCur;float4 DeltaReset;float4 RasterJitter;}"
        "float2 main(float4 p:SV_POSITION):SV_Target{"
        "uint2 q=(uint2)p.xy;uint w,h;Z.GetDimensions(w,h);float z=Z.Load(int3(q,0));"
        "if(DeltaReset.w>.5||z!=z||z<=1e-7||z>1)return float2(0,0);"
        "float2 uv=(float2(q)+.5)/float2(w,h);float2 unjittered=uv-RasterJitter.xy;"
        "float4 cp=mul(InvCur,float4(unjittered.x*2-1,1-unjittered.y*2,z,1));"
        "if(cp.w!=cp.w||abs(cp.w)<1e-9)return float2(0,0);"
        "float3 world=cp.xyz/cp.w+DeltaReset.xyz;float4 old=mul(Prev,float4(world,1));"
        "if(old.w!=old.w||old.w<=1e-8)return float2(0,0);"
        "float2 last=float2(old.x/old.w*.5+.5,.5-old.y/old.w*.5)+RasterJitter.zw;"
        "float2 velocity=last-uv+(O.Load(int3(q,0))-.5)/16.0;"
        "if(DeltaReset.w < -1.0)velocity+=RasterJitter.xy-RasterJitter.zw;"
        "if(any(abs(velocity)>.3)||any(velocity!=velocity))return float2(0,0);return velocity;}";
    static const char debug_src[]=
        "Texture2D<float2> M:register(t0);Texture2D<float2> O:register(t1);"
        "cbuffer B:register(b0){float4 Marks[8];float4 Info;}"
        "float4 main(float4 p:SV_POSITION):SV_Target{uint2 q=(uint2)p.xy;"
        "float2 v=Info.w>.5?M.Load(int3(q,0)):float2(0,0);float energy=0;"
        "if(Info.z>.5){float2 o=(O.Load(int3(q,0))-.5)/16.0;energy=length(o)*1200;}"
        "float3 c=Info.w>.5?float3(saturate(.5+v.x*550),saturate(.5+v.y*550),saturate(energy)):float3(.8,.55,.06);"
        "if(q.y<12||q.y%128<3||q.x%256<3)return float4(1,0,1,1);"
        "float2 uv=p.xy/float2(3072,1024);"
        "[unroll]for(uint i=0;i<8;++i){if((float)i<Info.x){"
        "float2 d=(uv-Marks[i].xy)*float2(3072,1024);"
        "if(dot(d,d)<140)c=float3(.1,1,1);"
        "if(dot(d,d)<40)c=float3(1,saturate(length(Marks[i].zw)*400),0);}}"
        "return float4(c,1);}";
    hr=compile(vs_src,sizeof(vs_src)-1,"objmv_vs",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&vs,&err);
    if(FAILED(hr)||!vs)goto fail;
    hr=compile(obj_src,sizeof(obj_src)-1,"objmv_object",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&op,&err);
    if(FAILED(hr)||!op)goto fail;
    objmv_object_ps_len=op->lpVtbl->GetBufferSize(op);
    objmv_object_ps=(BYTE*)HeapAlloc(GetProcessHeap(),0,objmv_object_ps_len);
    if(!objmv_object_ps)goto fail;
    memcpy(objmv_object_ps,op->lpVtbl->GetBufferPointer(op),objmv_object_ps_len);
    hr=compile(mv_src,sizeof(mv_src)-1,"objmv_mv",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&mp,&err);
    if(FAILED(hr)||!mp)goto fail;
    hr=compile(debug_src,sizeof(debug_src)-1,"objmv_debug",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&dp,&err);
    if(FAILED(hr)||!dp)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.pRootSignature=objmv_rs;
    pd.VS.pShaderBytecode=vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength=vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode=mp->lpVtbl->GetBufferPointer(mp);
    pd.PS.BytecodeLength=mp->lpVtbl->GetBufferSize(mp);
    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R16G16_FLOAT;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&objmv_full_pso);
    if(FAILED(hr)||!objmv_full_pso)goto fail;
    pd.PS.pShaderBytecode=dp->lpVtbl->GetBufferPointer(dp);
    pd.PS.BytecodeLength=dp->lpVtbl->GetBufferSize(dp);
    pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;
    hr=real_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&objmv_debug_pso);
    if(FAILED(hr)||!objmv_debug_pso)goto fail;
    log_msg("FM5 [object MV] OBJECT+CAMERA MV ready: native-VS replay, depth EQUAL, private R16G16, two-SRV full-screen reconstruction; no new hooks");
    if(vs)vs->lpVtbl->Release(vs);if(op)op->lpVtbl->Release(op);
    if(mp)mp->lpVtbl->Release(mp);if(dp)dp->lpVtbl->Release(dp);
    if(sig)sig->lpVtbl->Release(sig);if(err)err->lpVtbl->Release(err);
    if(cm)FreeLibrary(cm);return 1;
fail:
    InterlockedExchange(&objmv_failed,1);
    log_msg("FM5 [object MV] OBJECT MV unavailable hr=0x%08lx %.180s; original rear NGX92 unaffected",
        (unsigned int)hr,err?(const char*)err->lpVtbl->GetBufferPointer(err):"no diagnostics");
    if(vs)vs->lpVtbl->Release(vs);if(op)op->lpVtbl->Release(op);
    if(mp)mp->lpVtbl->Release(mp);if(dp)dp->lpVtbl->Release(dp);
    if(sig)sig->lpVtbl->Release(sig);if(err)err->lpVtbl->Release(err);
    if(cm)FreeLibrary(cm);return 0;
}

static volatile LONG64 flow_root23_candidates,flow_root23_valid;
/* A marker is valid only for independently-moving rear geometry, not merely
   because eight arbitrary CPU transform records were present. */
static volatile LONG64 objproj_independent_hits,objproj_rejects,objproj_projection_ok;
/* instrumentation is CPU-only; aggregate rather than logging each draw. */
static volatile LONG64 objmv_stats_seen_root23,objmv_stats_wrong_resolve,objmv_stats_wrong_target;
static volatile LONG64 objmv_stats_missing_pso,objmv_stats_matrix_unreadable,objmv_stats_no_history;
static volatile LONG64 objmv_stats_projections_rejected;

static void objmv_object_draw(ID3D12GraphicsCommandList *cl,const ListState *s,
                             UINT count,UINT instances,UINT first,INT base,UINT startinst){
    (void)first;(void)base;(void)startinst;
    if(InterlockedCompareExchange(&rear_mode,0,0)!=208||!rear_active()||!cl||!s||!s->pso||!s->has_dsv||
       !(s->cbv_mask&(1u<<23))||count<32||instances!=1||!s->num_rtv)return;
    LONG probe_mode=InterlockedCompareExchange(&rear_mode,0,0);
    InterlockedIncrement64(&objmv_stats_seen_root23);
    LONG64 rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    if(rs<=0||rs!=rear_scene_resolve||rs==objmv_finished_resolve){
        InterlockedIncrement64(&objmv_stats_wrong_resolve);
        return;
    }
    const ViewEntry *rt=view_find(s->rtv[0].ptr),*dv=view_find(s->dsv.ptr);
    if(!rt||!dv||rt->resource!=rear_scene||dv->resource!=rear_scene_depth||
       rt->width!=REAR_W||rt->height!=REAR_H||s->ia_topology!=D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST||s->num_rtv!=1){
        InterlockedIncrement64(&objmv_stats_wrong_target);
        return;
    }
    InterlockedIncrement64(&flow_root23_candidates);
    ObjectPso *e=objmv_find_geometry_pso(s->pso);
    if(!e)InterlockedIncrement64(&objmv_stats_missing_pso);
    /* Continue collecting root23 history even for PSOs that failed to
       compile previously; markers never depend on geometry replay. */
    ++objmv_object_tests;
    UINT64 gpu=(UINT64)s->cbv[23];float matrix[16];
    if(!gpu||forensic_copy_cb_prefix((D3D12_GPU_VIRTUAL_ADDRESS)gpu,(BYTE *)matrix,sizeof(matrix))!=sizeof(matrix)||
       !self_matrix_finite(matrix)){
        InterlockedIncrement64(&objmv_stats_matrix_unreadable);
        return;
    }
    ObjectHistory *entry=objmv_get_history(gpu);
    if(!entry)return;
    if(entry->frame!=rs){
        if(entry->frame>=0){entry->prev_frame=entry->frame;memcpy(entry->prev,entry->current,sizeof(entry->current));}
        entry->frame=rs;memcpy(entry->current,matrix,sizeof(matrix));
    }
    if(entry->prev_frame!=rs-1 || !rear_scene_prev_valid || rear_scene_prev_resolve!=rs-1){
        InterlockedIncrement64(&objmv_stats_no_history);
        return;
    }
    /* Full previous-to-current object vectors (row-major translation 3/7/11):
       previous object under previous rear camera -> current object under
       current rear camera. This includes camera motion and REPLACES the base
       camera MV near the marker. */
    float previous[3]={entry->prev[3],entry->prev[7],entry->prev[11]};
    float current[3]={matrix[3],matrix[7],matrix[11]};
    float prevu,prevv,currentu,currentv,stat_u,stat_v;
    if(!objmv_project_previous(previous,&prevu,&prevv)||
       !objmark_project_current(current,&currentu,&currentv)||
       !objmv_project_previous(current,&stat_u,&stat_v)){
        InterlockedIncrement64(&objproj_rejects);
        InterlockedIncrement64(&objmv_stats_projections_rejected);
        return;
    }
    InterlockedIncrement64(&flow_root23_valid);
    float dx=prevu-currentu,dy=prevv-currentv;
    /* Separate true object movement from camera-only reprojected motion. */
    float rx=prevu-stat_u,ry=prevv-stat_v;
    if(!isfinite(dx)||!isfinite(dy)||!isfinite(rx)||!isfinite(ry)||
       fabsf(dx)>.03f||fabsf(dy)>.03f||fabsf(rx)>.03f||fabsf(ry)>.03f){
        InterlockedIncrement64(&objproj_rejects);return;
    }
    InterlockedIncrement64(&objproj_projection_ok);
    /* Subpixel residual below 0.10px is indistinguishable from static
       geometry and must not be reported as moving-object MV. */
    if(fabsf(rx)*(float)REAR_W+fabsf(ry)*(float)REAR_H<=.10f)return;
    objmark_mark_object(gpu,rs,current,dx,dy);
    LONG64 hit=InterlockedIncrement64(&objproj_independent_hits);
    if(hit<=8||hit%300==0)
        log_msg("FM5 [object projection] OBJECT HIT n=%lld rs=%lld mode=%ld translation=%s residual_px=(%.3f,%.3f) full_px=(%.3f,%.3f) cbv=%p",
            hit,rs,probe_mode,"ROW_3_7_11",
            rx*REAR_W,ry*REAR_H,dx*REAR_W,dy*REAR_H,(void*)(uintptr_t)gpu);
}
 

/* bonnet debug: the 4K mirror geometry samples a 3072 panorama
 * through root17/t4. The writer and the consumer do not necessarily share
 * a source identity. Update ONLY that sampled panorama, once each frame,
 * immediately before this exact, known trace34 T34 geometry draw.
 * The selected consumer texture remains in PIXEL|NONPIXEL_SHADER_RESOURCE
 * state on return. No 4K RTV or world DLAA input is changed here. */

/* read-only CPU provenance and reversible native-draw suppression.
 * Never touches live panorama contents, D3D12 resource states, graphics roots,
 * GPU descriptors or NGX. Mode 3 remains the untouched default.
 * Camera auto labels are informational ONLY; no path gates on cockpit/bonnet. */
   

 

/* source-to-consumer isolation on both indexed AND non-indexed draws,
 * including non-4K targets. Only native draw omission. No GPU commands,
 * no panorama copies, no shader changes, and no inline NGX.
 * Modes 34..41. Automatic camera labels are logging only. */
 

/* ownership A/B with only native 3072x1024 RT operations.
 * No inline NGX, custom PSOs, heap mutations, barriers or arbitrary draw skips.
 * 50: native writer, then magenta RTV clear (verified cockpit control)
 * 51: native T34 writer omitted (known freeze control)
 * 52: omit ONLY that writer and replace its result with magenta RTV clear
 * 53: magenta RTV clear before native writer (must be overwritten)
 * 54: native writer unchanged; mark ONLY alternative (non-T34 PS hash)
 * full-screen RGB10 panorama postprocess draws. Excludes world and
 * geometry because only exactly 3072x1024, no depth, count=3, inst=1.
 * 55: pulse native-writer post clear for 30 resolves ON/30 OFF, to expose
 * delayed consumers without needing to touch them.
 * The camera classifier is never used for eligibility. */
 

/* mark native RT -> read handoffs, not an arbitrary live-SRV write.
 * 56 RAW rear color: magenta on native RTV immediately before RT->SRV.
 * 57 RAW left/right: red/blue regions at same boundary.
 * 58 POST T34: cyan immediately before its native RT->SRV/COPY_SOURCE.
 * 59 RAW magenta + POST cyan: independent producer vs consumer proof.
 * 60 POST T34 magenta immediately after writer: known cockpit control.
 * All draw calls remain native, unmodified, and all transition states are
 * unchanged. A split transition or unrecognized state is observed only. */
static volatile LONG64 rear_barrier_raw_seen,rear_barrier_post_seen,rear_barrier_raw_transitions,rear_barrier_post_transitions,rear_barrier_raw_barriers,rear_barrier_post_barriers,
 rear_barrier_raw_marks,rear_barrier_post_marks,rear_barrier_input_matches,rear_barrier_input_misses;

/* Native RT handoff is now visually proven: RAW serves bonnet, POST
 * serves cockpit. 64-bit resource identity + exact 0x4->0xc0 handoff only.
 * No inline NGX. Temporal modes display a one-frame-old, privately evaluated
 * NGX image: this is an ownership/AA experiment, not same-frame DLAA.
 * Use immutable private copies so the next NGX capture never ingests our own
 * previous-frame output. All new rendering is on FM5's already-active RTV.
 */

/* Pending output belongs to this exact draw invocation and command list.
   No global frame slots, descriptor rewrites or CPU fence waits. */
static int rear_compose_ngx(ID3D12GraphicsCommandList *,const ListState *,ID3D12Resource *,ID3D12Resource *,ID3D12Resource *,D3D12_RESOURCE_STATES,LONG);
/* ROOT23 current-frame object motion uses the existing verified
 * rear camera MV as a base, then conditionally replaces only the near-object
 * vectors with FULL previous->current object reprojection. No RAW history,
 * color-flow GPU work, CopyResource, or native-geometry PSO replay exists in
 * this selectable path. The 4K world remains untouched. */
static volatile LONG flow_failed_eval;
static volatile LONG64 flow_baseline_ok,flow_field_passed;

/* Declared before hotkey-switch callbacks; read by hooks.c's overlay. */
/* mode95 warms the existing camera path before trying object projection. */
  

/* two independent experiments on the verified RAW handoff.
 * 90 visualizes actual camera-MV + rear-depth validity, no NGX.
 * 91 uses validated native-triangle replay (if a PSO is clonable).
 * 92 performs depth-gated full-frame reconstruction from root23 centers.
 * Mode 92 has no true per-pixel object ID; never label it exact coverage. */
   

/* Independent same-game-queue raw-frame color correspondence.
 * No native PSO replay, no stencil-plane sampling and no GPU/CPU readbacks.
 * Every stage is ordered on the command list before NGX; raw history is
 * copied BEFORE NGX modifies the rear input. 206=optical flow, 207=Root23
 * seeded match, 208=confidence-gated hybrid, 209=MV diagnostic only. */
static ID3D12Resource *flow_previous_raw,*flow_field,*flow_filled;
static ID3D12DescriptorHeap *flow_rtvs,*flow_tables[24],*flow_fill_tables[24];
static ID3D12Resource *flow_table_colors[24],*flow_table_depths[24];
static D3D12_CPU_DESCRIPTOR_HANDLE flow_field_rtv,flow_filled_rtv;
static UINT flow_table_count;
static ID3D12RootSignature *flow_rs;
static ID3D12PipelineState *flow_pso,*flow_fill_pso;
static volatile LONG flow_init_failed;
static int flow_prev_used,flow_field_used,flow_filled_used;
static LONG64 flow_last_rs=-1;
static LONG flow_last_mode=-1;
static float flow_last_jx,flow_last_jy;
static volatile LONG64 flow_rendered,flow_fallback,flow_copied;
static volatile LONG64 flow_last_field_rs=-1;
static volatile LONG flow_last_field_mode=-1;
static int flow_prepare(void){
    if(flow_pso&&flow_fill_pso&&flow_rs&&flow_field&&flow_filled&&flow_previous_raw&&flow_rtvs)return 1;
    if(!g_device||!rear_scene_mv||InterlockedCompareExchange(&flow_init_failed,0,0))return 0;
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature serialize=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&serialize=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *vs=NULL,*ps=NULL,*fill=NULL,*sig=NULL,*err=NULL;
    HRESULT hr=E_FAIL;
    if(!compile||!serialize)goto bad;
    if(!make_texture(DXGI_FORMAT_R11G11B10_FLOAT,D3D12_RESOURCE_FLAG_NONE,&flow_previous_raw))goto bad;
    if(!make_texture(DXGI_FORMAT_R16G16_FLOAT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,&flow_field))goto bad;
    if(!make_texture(DXGI_FORMAT_R16G16_FLOAT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,&flow_filled))goto bad;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=2;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&flow_rtvs);
    if(FAILED(hr)||!flow_rtvs)goto bad;
    flow_field_rtv=cpu_handle(flow_rtvs,0,0);
    ID3D12Device_CreateRenderTargetView(g_device,flow_field,NULL,flow_field_rtv);
    UINT rtv_inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    flow_filled_rtv=cpu_handle(flow_rtvs,1,rtv_inc);
    ID3D12Device_CreateRenderTargetView(g_device,flow_filled,NULL,flow_filled_rtv);
    D3D12_DESCRIPTOR_RANGE range;memset(&range,0,sizeof(range));
    range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=4;
    D3D12_ROOT_PARAMETER rp[2];memset(rp,0,sizeof(rp));
    rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[0].DescriptorTable.NumDescriptorRanges=1;rp[0].DescriptorTable.pDescriptorRanges=&range;
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].Constants.ShaderRegister=0;rp[1].Constants.Num32BitValues=60;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));
    rd.NumParameters=2;rd.pParameters=rp;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=serialize(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&err);
    if(FAILED(hr)||!sig)goto bad;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),
            sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&flow_rs);
    if(FAILED(hr)||!flow_rs)goto bad;
    static const char vert[]="float4 main(uint id:SV_VertexID):SV_POSITION{float2 p=float2((id<<1)&2,id&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char frag[]=
        "Texture2D<float3> Current : register(t0);\n"
        "Texture2D<float3> Previous : register(t1);\n"
        "Texture2D<float2> Camera : register(t2);\n"
        "Texture2D<float> Depth : register(t3);\n"
        "cbuffer Parameters : register(b0) { float4 Marks[8]; float4 Extra[6]; float4 Meta; }\n"
        "static const float2 DIM = float2(3072.0,1024.0);\n"
        "float luma(float3 c) { return dot(c, float3(.2126,.7152,.0722)); }\n"
        "float3 tonemap(float3 v) { v=max(v,0.0); return v/(1.0+v); }\n"
        "float cost(int2 q, int2 p, float3 cur0, float3 curX, float3 curY) {\n"
        "    if(any(p<int2(2,2)) || any(p>int2(3069,1021))) return 1e4;\n"
        "    float3 old0=tonemap(Previous.Load(int3(p,0)));\n"
        "    float3 oldX=tonemap(Previous.Load(int3(p+int2(2,0),0)));\n"
        "    float3 oldY=tonemap(Previous.Load(int3(p+int2(0,2),0)));\n"
        "    float3 e=abs(old0-cur0);\n"
        "    float chroma=dot(e,float3(.21,.72,.07));\n"
        "    float grad=abs(luma(oldX-old0)-luma(curX-cur0)) + abs(luma(oldY-old0)-luma(curY-cur0));\n"
        "    return chroma+0.48*grad;\n"
        "}\n"
        "float2 main(float4 p:SV_POSITION):SV_Target {\n"
        "    int2 q=int2(p.xy);\n"
        "    float2 camera=Camera.Load(int3(q,0));\n"
        "    float z=Depth.Load(int3(q,0));\n"
        "    if(any(camera!=camera)||any(abs(camera)>.05)) return float2(0,0);\n"
        "    if(z!=z||z<1e-7||z>1)return camera;\n"
        "    if(any(q<int2(4,4))||any(q>int2(3067,1019)))return camera;\n"
        "    float3 c0=tonemap(Current.Load(int3(q,0)));\n"
        "    float3 cx=tonemap(Current.Load(int3(q+int2(2,0),0)));\n"
        "    float3 cy=tonemap(Current.Load(int3(q+int2(0,2),0)));\n"
        "    float structure=abs(luma(cx-c0))+abs(luma(cy-c0));\n"
        "    if(structure<.012) return camera; // flat areas have ambiguous optical flow\n"
        "    float2 uv=p.xy/DIM;float2 phase=Meta.zw;\n"
        "    float2 root=camera;\n"
        "    float rootScore=-1;\n"
        "    [loop]for(int i=0;i<8;i++) {\n"
        "        if(i >= (int)Meta.x)break;\n"
        "        float2 d=(uv-Marks[i].xy)*DIM;\n"
        "        float radius=Extra[(i*3+1)/4][(i*3+1)%4];\n"
        "        float cz=Extra[(i*3)/4][(i*3)%4];\n"
        "        float tolerance=Extra[(i*3+2)/4][(i*3+2)%4];\n"
        "        float2 delta=(Marks[i].zw-camera)*DIM;\n"
        "        float distance=length(d);\n"
        "        if(radius<1||distance>min(radius,144)||abs(z-cz)>min(tolerance,.022)||length(delta)>64||length(delta)<.5)continue;\n"
        "        float strength=1-distance/max(radius,1);\n"
        "        if(strength>rootScore){rootScore=strength;root=Marks[i].zw;}\n"
        "    }\n"
        "    int2 camCenter=int2(round(float2(q)+camera*DIM+phase));\n"
        "    float cameraCost=cost(q,camCenter,c0,cx,cy);\n"
        "    if(cameraCost>1000 || cameraCost<.030) return camera;\n"
        "    float bestCost=cameraCost;\n"
        "    float2 best=camera;\n"
        "    float secondBest=1e4;\n"
        "    bool useCamera=(Meta.y!=1.0 && Meta.y!=5.0);\n"
        "    bool useRoot=(Meta.y!=0.0 && rootScore>=0);\n"
        "    if(Meta.y==5.0 && rootScore<0.0)return camera;\n"
        "    // 206: camera-seeded color flow; 207: Root23 seeded only;\n"
        "    // 208/209: independent camera + Root23 candidates compete on photometric evidence.\n"
        "    [loop]for(int seed=0;seed<2;seed++){\n"
        "        if(seed==0&&!useCamera)continue;\n"
        "        if(seed==1&&!useRoot)continue;\n"
        "        float2 center=(seed==0)?camera:root;\n"
        "        int2 origin=int2(round(float2(q)+center*DIM+phase));\n"
        "        [loop]for(int y=-2;y<=2;y++){\n"
        "            [loop]for(int x=-2;x<=2;x++){\n"
        "                int2 old=origin+int2(x*3,y*3);\n"
        "                float e=cost(q,old,c0,cx,cy);\n"
        "                if(e<bestCost){secondBest=bestCost;bestCost=e;best=(float2(old)-float2(q)-phase)/DIM;}\n"
        "                else if(e<secondBest && (x!=0||y!=0))secondBest=e;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    if(bestCost>=1000)return camera;\n"
        "    // Refine to single-pixel precision near the winning candidate.\n"
        "    int2 focus=int2(round(float2(q)+best*DIM+((Meta.y>=3.0)?phase:float2(0,0))));\n"
        "    [unroll]for(int y=-1;y<=1;y++){\n"
        "        [unroll]for(int x=-1;x<=1;x++){\n"
        "            int2 old=focus+int2(x,y);\n"
        "            float e=cost(q,old,c0,cx,cy);\n"
        "            if(e<bestCost){bestCost=e;best=(float2(old)-float2(q)-phase)/DIM;}\n"
        "        }\n"
        "    }\n"
        "    float residual=length((best-camera)*DIM);\n"
        "    if(residual<.55 || residual>64 || any(abs(best)>.05)) return camera;\n"
        "    // Don't turn camera/geometry edges into large disocclusion ghosts.\n"
        "    float zx=Depth.Load(int3(q+int2(2,0),0));\n"
        "    float zy=Depth.Load(int3(q+int2(0,2),0));\n"
        "    if(abs(z-zx)>.025||abs(z-zy)>.025)return camera;\n"
        "    if(Meta.y>=3.0){\n"
        "        float zl=Depth.Load(int3(q-int2(2,0),0));\n"
        "        float zu=Depth.Load(int3(q-int2(0,2),0));\n"
        "        float gate=(Meta.y==3.0 || Meta.y==5.0)?0.005:0.012;\n"
        "        if(abs(z-zl)>gate || abs(z-zu)>gate || abs(z-zx)>gate || abs(z-zy)>gate)return camera;\n"
        "        float uniqueness=secondBest-bestCost;\n"
        "        if(Meta.y==3.0 && uniqueness<.008)return camera;\n"
        "        if(Meta.y==5.0 && (uniqueness<.006 || length((best-root)*DIM)>12.0))return camera;\n"
        "    }\n"
        "    // Only commit a correction that strongly explains current RAW color.\n"
        "    float improvement=cameraCost-bestCost;\n"
        "    float factor=(Meta.y==1.0)?0.70:0.66;\n"
        "    if(bestCost>.092 || improvement<.015 || bestCost>cameraCost*factor)return camera;\n"
        "    if(Meta.y==3.0 && (bestCost>.056 || improvement<.025 || bestCost>cameraCost*.50))return camera;\n"
        "    if(Meta.y==5.0 && (bestCost>.060 || improvement<.025 || bestCost>cameraCost*.55))return camera;\n"
        "    return best;\n"
        "}\n"
    ;
    hr=compile(vert,sizeof(vert)-1,"G32_VS",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&vs,&err);
    if(FAILED(hr)||!vs)goto bad;
    log_msg("FM5 [flow MV] SHADER OK: vertex vs_5_1");
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(frag,sizeof(frag)-1,"G32_RAW_FLOW",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&ps,&err);
    if(FAILED(hr)||!ps)goto bad;
    log_msg("FM5 [flow MV] SHADER OK: RAW_FLOW ps_5_1");
    if(err){err->lpVtbl->Release(err);err=NULL;}
    static const char fill_src[]=
        "Texture2D<float3> Current : register(t0);\n"
        "Texture2D<float2> Candidate : register(t1);\n"
        "Texture2D<float2> Camera : register(t2);\n"
        "Texture2D<float> Depth : register(t3);\n"
        "static const float2 DIM = float2(3072,1024);\n"
        "cbuffer Params:register(b0){ float4 Marks[8]; float4 Extra[6]; float4 Meta; }\n"
        "float luma(float3 c){c=max(c,0);c=c/(1+c);return dot(c,float3(.2126,.7152,.0722));}\n"
        "float2 main(float4 pos:SV_POSITION):SV_Target{\n"
        "    int2 q=int2(pos.xy);\n"
        "    float2 cam=Camera.Load(int3(q,0));\n"
        "    float2 own=Candidate.Load(int3(q,0));\n"
        "    float depth=Depth.Load(int3(q,0));\n"
        "    if(any(own!=own)||any(cam!=cam)||depth<1e-7||depth>1 || depth!=depth)return cam;\n"
        "    if(length((own-cam)*DIM)>.60)return own;\n"
        "    if(Meta.y==4.0){\n"
        "        float xl=Depth.Load(int3(max(q-int2(2,0),int2(0,0)),0));\n"
        "        float xu=Depth.Load(int3(max(q-int2(0,2),int2(0,0)),0));\n"
        "        float xr=Depth.Load(int3(min(q+int2(2,0),int2(3071,1023)),0));\n"
        "        float xd=Depth.Load(int3(min(q+int2(0,2),int2(3071,1023)),0));\n"
        "        if(max(max(abs(depth-xl),abs(depth-xu)),max(abs(depth-xr),abs(depth-xd)))>.003)return cam;\n"
        "    }\n"
        "    if(any(q<int2(9,9))||any(q>int2(3062,1014)))return cam;\n"
        "    float col=luma(Current.Load(int3(q,0)));\n"
        "    float2 sum=float2(0,0);float2 ref=float2(0,0);\n"
        "    float votes=0,agree=0;\n"
        "    [unroll]for(int j=-2;j<=2;j++){\n"
        "        [unroll]for(int i=-2;i<=2;i++){\n"
        "            if(i==0&&j==0)continue;\n"
        "            int2 near=q+int2(i,j)*4;\n"
        "            float dz=Depth.Load(int3(near,0));\n"
        "            float2 candidateMV=Candidate.Load(int3(near,0));\n"
        "            float2 camera=Camera.Load(int3(near,0));\n"
        "            float2 correction=(candidateMV-camera)*DIM;\n"
        "            float len=length(correction);\n"
        "            if(dz!=dz||abs(dz-depth)>(Meta.y==4.0?.002:.003)||len<1||len>(Meta.y==4.0?18:28))continue;\n"
        "            float lum=luma(Current.Load(int3(near,0)));\n"
        "            if(abs(col-lum)>(Meta.y==4.0?.022:.035))continue;\n"
        "            if(votes==0)ref=correction;\n"
        "            votes+=1;\n"
        "            if(dot(correction,ref)>0 && length(correction-ref)<max(4.,length(ref)*.45)){\n"
        "                agree+=1;sum+=correction;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    if(votes>=(Meta.y==4.0?5:3)&&agree>=(Meta.y==4.0?5:3)&&agree/votes>(Meta.y==4.0?.80:.70)){\n"
        "        float2 result=cam+(sum/agree)/DIM;\n"
        "        if(all(abs(result)<.05))return result;\n"
        "    }\n"
        "    return cam;\n"
        "}\n"
    ;
    hr=compile(fill_src,sizeof(fill_src)-1,"G32_DEPTH_FILL",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&fill,&err);
    if(FAILED(hr)||!fill)goto bad;
    log_msg("FM5 [flow MV] SHADER OK: DEPTH_FILL ps_5_1");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;memset(&desc,0,sizeof(desc));
    desc.pRootSignature=flow_rs;
    desc.VS.pShaderBytecode=vs->lpVtbl->GetBufferPointer(vs);
    desc.VS.BytecodeLength=vs->lpVtbl->GetBufferSize(vs);
    desc.PS.pShaderBytecode=ps->lpVtbl->GetBufferPointer(ps);
    desc.PS.BytecodeLength=ps->lpVtbl->GetBufferSize(ps);
    desc.SampleMask=UINT_MAX;desc.SampleDesc.Count=1;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable=TRUE;
    desc.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets=1;desc.RTVFormats[0]=DXGI_FORMAT_R16G16_FLOAT;
    hr=real_CreateGraphicsPipelineState(g_device,&desc,&IID_ID3D12PipelineState,(void**)&flow_pso);
    if(FAILED(hr)||!flow_pso)goto bad;
    desc.PS.pShaderBytecode=fill->lpVtbl->GetBufferPointer(fill);
    desc.PS.BytecodeLength=fill->lpVtbl->GetBufferSize(fill);
    hr=real_CreateGraphicsPipelineState(g_device,&desc,&IID_ID3D12PipelineState,(void**)&flow_fill_pso);
    if(FAILED(hr)||!flow_fill_pso)goto bad;
    log_msg("FM5 [flow MV] READY: all 3 shaders compiled, both PSOs created; raw temporal correspondence + depth-color consensus fill");
    if(vs)vs->lpVtbl->Release(vs);if(ps)ps->lpVtbl->Release(ps);if(fill)fill->lpVtbl->Release(fill);
    if(sig)sig->lpVtbl->Release(sig);if(err)err->lpVtbl->Release(err);
    if(cm)FreeLibrary(cm);return 1;
bad:
    InterlockedExchange(&flow_init_failed,1);
    log_msg("FM5 [flow MV] PREPARE FAILED hr=0x%08lx shader=%.210s; ALL FLOW MODES DISABLED; CAMERA ONLY",
        (unsigned)hr,err?(const char*)err->lpVtbl->GetBufferPointer(err):"n/a");
    if(vs)vs->lpVtbl->Release(vs);if(ps)ps->lpVtbl->Release(ps);if(fill)fill->lpVtbl->Release(fill);
    if(sig)sig->lpVtbl->Release(sig);if(err)err->lpVtbl->Release(err);
    if(cm)FreeLibrary(cm);return 0;
}
static ID3D12DescriptorHeap *flow_table_for(ID3D12Resource *color,ID3D12Resource *depth){
    for(UINT i=0;i<flow_table_count;++i)
        if(flow_table_colors[i]==color && flow_table_depths[i]==depth)return flow_tables[i];
    if(flow_table_count>=24){static volatile LONG warned;
        if(InterlockedCompareExchange(&warned,1,0)==0)log_msg("FM5 [flow MV] TABLE CAP: camera MV fallback");
        return NULL;}
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=4;
    hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&heap))||!heap)return NULL;
    UINT inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,hd.Type);
    ID3D12Resource *r[4]={color,flow_previous_raw,rear_scene_mv,depth};
    DXGI_FORMAT f[4]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R11G11B10_FLOAT,
                      DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS};
    for(UINT i=0;i<4;++i){
        D3D12_SHADER_RESOURCE_VIEW_DESC sv;memset(&sv,0,sizeof(sv));
        sv.Format=f[i];sv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels=1;
        ID3D12Device_CreateShaderResourceView(g_device,r[i],&sv,cpu_handle(heap,i,inc));
    }
    ID3D12DescriptorHeap *fill_heap=NULL;
    if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&fill_heap))||!fill_heap)return NULL;
    ID3D12Resource *rfill[4]={color,flow_field,rear_scene_mv,depth};
    DXGI_FORMAT ffill[4]={DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R16G16_FLOAT,
                         DXGI_FORMAT_R16G16_FLOAT,DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS};
    for(UINT i=0;i<4;++i){
        D3D12_SHADER_RESOURCE_VIEW_DESC sv;memset(&sv,0,sizeof(sv));
        sv.Format=ffill[i];sv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels=1;
        ID3D12Device_CreateShaderResourceView(g_device,rfill[i],&sv,cpu_handle(fill_heap,i,inc));
    }
    UINT n=flow_table_count++;
    flow_tables[n]=heap;flow_fill_tables[n]=fill_heap;
    flow_table_colors[n]=color;flow_table_depths[n]=depth;
    return heap;
}
static ID3D12Resource *flow_build_mv(ID3D12GraphicsCommandList *cl,const ListState *s,
    ID3D12Resource *color,ID3D12Resource *depth,D3D12_RESOURCE_STATES cs,LONG64 rs,LONG mode,float jx,float jy,int cut){
    if(!cl||!s||!color||!depth||!rear_scene_mv||color==depth||
       mode!=InterlockedCompareExchange(&rear_mode,0,0) || !flow_prepare())return NULL;
    const int consecutive=!cut && flow_prev_used && flow_last_rs==rs-1 && flow_last_mode==mode;
    ID3D12Resource *answer=NULL;
    if(consecutive && !InterlockedCompareExchange(&flow_failed_eval,0,0)){
        ID3D12DescriptorHeap *heap=flow_table_for(color,depth);
        if(heap){
            float args[60]={0};
            UINT count=objmark_snapshot(rs,args);
            args[56]=(float)count;
            args[57]=2.f; /* dual-seed flow (camera + root23) with depth fill */
            args[58]=flow_last_jx-jx;args[59]=flow_last_jy-jy;
            if(cs!=REAR_READ)transition(cl,color,cs,REAR_READ);
            transition(cl,flow_field,flow_field_used?REAR_READ:D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_RENDER_TARGET);
            real_SetDescriptorHeaps(cl,1,&heap);
            real_SetGraphicsRootSignature(cl,flow_rs);
            real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(heap,0,0));
            real_SetGraphicsRoot32BitConstants(cl,1,60,args,0);
            real_SetPipelineState(cl,flow_pso);
            real_OMSetRenderTargets(cl,1,&flow_field_rtv,FALSE,NULL);
            D3D12_VIEWPORT vp={0,0,(float)REAR_W,(float)REAR_H,0,1};
            D3D12_RECT rect={0,0,(LONG)REAR_W,(LONG)REAR_H};
            real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&rect);
            real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            real_DrawInstanced(cl,3,1,0,0);
            transition(cl,flow_field,D3D12_RESOURCE_STATE_RENDER_TARGET,REAR_READ);
            flow_field_used=1;
            if(cs!=REAR_READ)transition(cl,color,REAR_READ,cs);
            restore_game_graphics_state(cl,s);
            answer=flow_field;
            {
                UINT slot=0;
                for(;slot<flow_table_count;++slot)
                    if(flow_table_colors[slot]==color && flow_table_depths[slot]==depth)break;
                if(slot<flow_table_count && flow_fill_tables[slot]){
                    if(cs!=REAR_READ)transition(cl,color,cs,REAR_READ);
                    transition(cl,flow_filled,flow_filled_used?REAR_READ:D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_RENDER_TARGET);
                    ID3D12DescriptorHeap *fill_heap=flow_fill_tables[slot];
                    real_SetDescriptorHeaps(cl,1,&fill_heap);
                    real_SetGraphicsRootSignature(cl,flow_rs);
                    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(fill_heap,0,0));
                    real_SetGraphicsRoot32BitConstants(cl,1,60,args,0);
                    real_SetPipelineState(cl,flow_fill_pso);
                    real_OMSetRenderTargets(cl,1,&flow_filled_rtv,FALSE,NULL);
                    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&rect);
                    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    real_DrawInstanced(cl,3,1,0,0);
                    transition(cl,flow_filled,D3D12_RESOURCE_STATE_RENDER_TARGET,REAR_READ);
                    flow_filled_used=1;
                    if(cs!=REAR_READ)transition(cl,color,REAR_READ,cs);
                    restore_game_graphics_state(cl,s);
                    answer=flow_filled;
                }
            }
            InterlockedExchange64(&flow_last_field_rs,rs);
            InterlockedExchange(&flow_last_field_mode,mode);
            LONG64 n=InterlockedIncrement64(&flow_rendered);
            if(n<=12||n%120==0)
                log_msg("FM5 [rear] FIELD n=%lld rs=%lld mode=%ld method=%s markers=%u current=RAW prev=RAW jitter_aligned=1 queue=GAME confidence=PATCH+DEPTH output_RG16=%p",
                     n,rs,mode,"DUAL_SEED_WITH_DEPTH_FILL",count,(void*)answer);
        }
    }else{
        LONG64 n=InterlockedIncrement64(&flow_fallback);
        if(n<=12||n%120==0)
            log_msg("FM5 [flow MV] HISTORY FALLBACK n=%lld rs=%lld mode=%ld prior_rs=%lld prior_mode=%ld consecutive=%d failed=%ld MV=CAMERA",
                    n,rs,mode,flow_last_rs,flow_last_mode,consecutive,InterlockedCompareExchange(&flow_failed_eval,0,0));
    }
    /* Snapshot RAW before NGX evaluation or presentation. The previous color
       is read before this copy on the same game command list. No CPU wait. */
    if(mode==InterlockedCompareExchange(&rear_mode,0,0) && flow_last_rs!=rs){
        if(cs!=D3D12_RESOURCE_STATE_COPY_SOURCE)
            transition(cl,color,cs,D3D12_RESOURCE_STATE_COPY_SOURCE);
        if(flow_prev_used)transition(cl,flow_previous_raw,REAR_READ,D3D12_RESOURCE_STATE_COPY_DEST);
        cl->lpVtbl->CopyResource(cl,flow_previous_raw,color);
        transition(cl,flow_previous_raw,D3D12_RESOURCE_STATE_COPY_DEST,REAR_READ);
        if(cs!=D3D12_RESOURCE_STATE_COPY_SOURCE)
            transition(cl,color,D3D12_RESOURCE_STATE_COPY_SOURCE,cs);
        flow_prev_used=1;flow_last_rs=rs;flow_last_mode=mode;flow_last_jx=jx;flow_last_jy=jy;
        LONG64 n=InterlockedIncrement64(&flow_copied);
        if(n<=8||n%240==0)log_msg("FM5 [flow MV] RAW HISTORY n=%lld rs=%lld mode=%ld copied=PRE_NGX",n,rs,mode);
    }
    return answer;
}

 

/* SAME-FRAME image evaluation. RAW is common to bonnet + cockpit.
 * POST is cockpit's separate native filter. The entire evaluation is recorded
 * on the SAME game command list, AFTER the exact rear MV reconstruction and
 * BEFORE the native rear panorama consumers (no queue round trip).
 * Save the game's compute descriptor bindings because NGX's COM calls mutate
 * our hook's state cache. Rebind even if evaluation fails. No native draw skips. */
static volatile LONG64 rear_inline_last_applied_rs=-1;
static volatile LONG rear_inline_last_applied_mode=-1;
static LONG64 rear_inline_prev_rs=-1;
static LONG rear_inline_prev_mode=-1;
static volatile LONG64 rear_inline_success,rear_inline_skip;
static int rear_eval_same_frame(ID3D12GraphicsCommandList *cl,const ListState *s,
    ID3D12Resource *image,ID3D12Resource *depth,D3D12_RESOURCE_STATES image_state,
    D3D12_RESOURCE_STATES depth_state,LONG64 rs,LONG mode,
    float jx,float jy,int cut,ID3D12Resource *requested_mv){
    ID3D12Resource *real_mv=requested_mv?requested_mv:rear_scene_mv;
    const char *why=NULL;
    if(!cl||!s||!image||!depth)why="MISSING_INPUT";
    else if(InterlockedCompareExchange(&compute_hooks_state,0,0)!=1)why="COMPUTE_HOOKS_NOT_ARMED";
    else if(!s->compute_observed_after_arm)why="NO_NATIVE_COMPUTE_ROOT_AFTER_ARM";
    else if(s->compute_out_of_range)why="UNTRACKED_GAME_COMPUTE_ROOT";
    else if(!rear_scene_mv||!rear_compose_comp_pso||!rear_compose_comp_tex)why="MV_OR_COMPOSITOR_NOT_READY";
    else if(!dlss_rear_inline_available())why="INLINE_NGX_BRIDGE_NOT_READY";
    else if(image==real_mv||image==depth||image==dlss_rear_inline_output())why="ALIAS";
    else if(mode==208 && InterlockedCompareExchange(&flow_failed_eval,0,0))why="EXPERIMENT_NGX_FAILED_LATCH";
    else if(mode==208 && mode!=InterlockedCompareExchange(&rear_mode,0,0))why="MODE_SWITCHED_DURING_RECORDING";
    if(why){
        LONG64 n=InterlockedIncrement64(&rear_inline_skip);
        if(n<=12||n%180==0)log_msg("FM5 [rear inline] SKIP n=%lld mode=%ld rs=%lld reason=%s",n,mode,rs,why);
        return 0;
    }
    /* Snapshot must precede NGX's resource bindings, which pass through
       the very same hooked ID3D12GraphicsCommandList COM vtable. */
    ListState saved=*s;
    ListState *live=state_for(cl);
    LONG64 preceding=rear_inline_prev_rs;
    LONG prior_mode=rear_inline_prev_mode;
    int reset=cut||preceding!=rs-1||prior_mode!=mode;
    /* Tested on the bonnet: flipped sign with Y doubled matches the dev DLL JitterConfig 17
       (DLSS SDK guide 3.18.1.1: config 17 = Y*2). */
    jx=-jx;jy=-jy*2.0f;
    if(mode==208){
        static volatile LONG64 rear_inline_eval_frames;
        LONG64 n=InterlockedIncrement64(&rear_inline_eval_frames);
        if(n<=12||n%120==0||reset)
            log_msg("FM5 [rear inline] NGX n=%lld mode=%ld rs=%lld prev=%lld gap=%lld reset=%d object_mv=%s mv=%p depth=%p",
                n,mode,rs,preceding,rs-preceding,reset,requested_mv?"ACTIVE":"CAMERA_FALLBACK",(void*)real_mv,(void*)depth);
    }
    if(image_state!=REAR_READ)transition(cl,image,image_state,REAR_READ);
    if(depth_state!=REAR_READ)rear_scene_depth_transition(cl,depth,depth_state,REAR_READ);
    int ok=dlss_run_rear_inline(cl,image,depth,real_mv,REAR_W,REAR_H,reset,jx,jy);
    ID3D12Resource *out=ok?dlss_rear_inline_output():NULL;
    if(image_state!=REAR_READ)transition(cl,image,REAR_READ,image_state);
    if(depth_state!=REAR_READ)rear_scene_depth_transition(cl,depth,REAR_READ,depth_state);
    if(live)rear_inline_restore_state(cl,live,&saved);
    /* Commit only when the separate NGX output belongs to this evaluation. */
    int applied=0;
    if(ok&&out&&live){
        applied=rear_compose_ngx(cl,&saved,image,depth,out,image_state,mode);
        rear_inline_restore_state(cl,live,&saved);
    }
    rear_inline_prev_rs=(ok&&applied)?rs:-1;
    if(ok&&applied){
        InterlockedExchange(&rear_inline_last_applied_mode,mode);
        InterlockedExchange64(&rear_inline_last_applied_rs,rs);
    }
    rear_inline_prev_mode=mode;
    if(mode==70 && ok&&applied)InterlockedIncrement64(&flow_baseline_ok);
    if(mode==208&&!ok){
        InterlockedExchange(&flow_failed_eval,1);
        log_msg("FM5 [object projection] FAIL CLOSED: NGX evaluation failed mode=%ld rs=%lld; experimental NGX disabled until next mode switch",mode,rs);
    }
    LONG64 n=InterlockedIncrement64(&rear_inline_success);
    const char *mv_label=(mode==208)?
        (requested_mv?"G32_PHOTOMETRIC_FLOW":"CAMERA_FALLBACK"):
        (requested_mv?"G1ZX_OBJECT":"CAMERA");
    if(n<=12||n%120==0||!ok||!applied)
        log_msg("FM5 [rear inline] SAMEFRAME n=%lld rs=%lld mode=%ld source=%s ngx_ok=%d applied=%d reset=%d depth_initial=0x%x j=(%.4f,%.4f) MV=%s world=UNTOUCHED",
            n,rs,mode,"RAW",ok,applied,reset,
            (unsigned)depth_state,jx,jy,mv_label);
    return ok&&applied;
}

/* Periodic report of every condition that gates the rear mirror NGX, per view. */

static void rear_eval_core(ID3D12GraphicsCommandList *cl,const ListState *s,ID3D12Resource *src_resource);
static void rear_before_writer(ID3D12GraphicsCommandList *cl,const ListState *s){
    if(!rear_active())return;
    if(!cl||!s||!s->pso||!s->num_rtv||s->has_dsv||
       InterlockedCompareExchange(&rear_scene_failed,0,0))return;
    const ViewEntry *rt=view_find(s->rtv[0].ptr);
    if(!rear_is_writer(scan_find_pso(s->pso),rt))return;
    DescMeta src;memset(&src,0,sizeof(src));
    if(!table_srv_meta(s,17,0,&src)||!src.resource||!src.has_resource_desc||
       src.resource_desc.Width!=REAR_W||src.resource_desc.Height!=REAR_H||
       src.resource_desc.Format!=DXGI_FORMAT_R11G11B10_FLOAT){
        return;
    }
    rear_eval_core(cl,s,src.resource);
}
/* FM5: the mirrors read a second texture that the game fills from the raw rear render (rear_scene) by a copy or
   compute pass we do not see as a draw. Run the rear NGX on the raw render at the moment the game ends rendering
   into it (its RENDER_TARGET -> anything barrier), before that copy, so both the cockpit mirrors and the bonnet/bumper
   mirror rectangle read the anti-aliased image. Called from hook_ResourceBarrier before the barrier executes. */
static void rear_fm5_on_barrier(ID3D12GraphicsCommandList *cl,const D3D12_RESOURCE_BARRIER *b,UINT n){
    if(!cl||!b||!rear_active()||InterlockedCompareExchange(&rear_scene_busy,0,0)||
       InterlockedCompareExchange(&rear_scene_failed,0,0))return;
    ID3D12Resource *raw=rear_scene;
    if(!raw)return;
    for(UINT i=0;i<n;++i){
        if(b[i].Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION||b[i].Transition.pResource!=raw)continue;
        if(b[i].Transition.StateBefore!=D3D12_RESOURCE_STATE_RENDER_TARGET||
           b[i].Transition.StateAfter==D3D12_RESOURCE_STATE_RENDER_TARGET)continue;
        if(b[i].Flags&D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)continue;
        LONG64 rs=InterlockedCompareExchange64(&resolve_seq,0,0);
        if(rs<=0||InterlockedCompareExchange64(&rear_scene_eval_resolve,0,0)==rs)return;
        /* Only on a graphics (DIRECT) command list: the rear NGX records draws and an NGX evaluation. */
        if(cl->lpVtbl->GetType(cl)!=D3D12_COMMAND_LIST_TYPE_DIRECT){
            static LONG64 skipped;
            if(++skipped<=5)log_msg("FM5 [rear] barrier on non-graphics command list type=%d skipped",(int)cl->lpVtbl->GetType(cl));
            return;
        }
        ListState *st=state_for(cl);
        if(!st||!st->pso)return;
        static LONG64 cnt;
        if(++cnt<=5)log_msg("FM5 [rear] barrier-triggered rear NGX on raw rear render %p (RT -> 0x%x) rs=%lld",
                            (void*)raw,(unsigned)b[i].Transition.StateAfter,rs);
        rear_eval_core(cl,st,raw);
        return;
    }
}
static void rear_eval_core(ID3D12GraphicsCommandList *cl,const ListState *s,ID3D12Resource *src_resource){
    LONG64 rs=InterlockedCompareExchange64(&resolve_seq,0,0);
    if(rs<=0||InterlockedCompareExchange64(&rear_scene_eval_resolve,0,0)==rs)return;
    if(InterlockedCompareExchange(&rear_scene_busy,1,0)!=0)return;
    ID3D12Resource *color=NULL,*depth=NULL;
    D3D12_RESOURCE_STATES cs=0,ds=0;
    float current[16],prev[16],org[3],prevorg[3],inv[16],gpu[40];
    int reset=1,valid=0;
    AcquireSRWLockExclusive(&rear_scene_lock);
    if(rear_scene==src_resource&&rear_scene_depth&&rear_scene_resolve==rs){
        color=rear_scene;depth=rear_scene_depth;cs=rear_scene_state;ds=rear_scene_depth_state;
        memcpy(current,rear_scene_clip,sizeof(current));memcpy(org,rear_scene_origin,sizeof(org));
        reset=!(rear_scene_prev_valid&&rear_scene_prev==color&&rear_scene_prev_resolve==rs-1);
        if(!reset){memcpy(prev,rear_scene_prev_clip,sizeof(prev));memcpy(prevorg,rear_scene_prev_origin,sizeof(prevorg));}
        valid=1;
    }
    ReleaseSRWLockExclusive(&rear_scene_lock);
    if(!valid){
        LONG64 n=InterlockedIncrement64(&rear_scene_misses);
        if(n<=5||(n%300)==0)log_msg("FM5 [camera detect] REAR SOURCE WAIT n=%lld rs=%lld",n,rs);
        InterlockedExchange(&rear_scene_busy,0);return;
    }
    D3D12_RESOURCE_DESC dd;depth->lpVtbl->GetDesc(depth,&dd);
    if((dd.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)||
       dd.Format!=DXGI_FORMAT_R32G8X24_TYPELESS||dd.SampleDesc.Count!=1){
        log_msg("FM5 [camera detect] REAR DEPTH UNSUPPORTED fmt=%u flags=%u",(UINT)dd.Format,(UINT)dd.Flags);
        InterlockedExchange(&rear_scene_failed,1);InterlockedExchange(&rear_scene_busy,0);return;
    }
    double invd[16];if(!self_mat4_inverse_double(current,invd)){
        InterlockedExchange(&rear_scene_busy,0);return;
    }
    for(UINT i=0;i<16;++i)inv[i]=(float)invd[i];
    if(!reset){
        double delta=0;for(UINT k=0;k<3;++k){double v=(double)org[k]-(double)prevorg[k];delta+=v*v;}
        if(delta>100.0)reset=1;
        for(UINT i=0;i<16;++i)if(fabsf(prev[i]-current[i])>1.0f)reset=1;
    }
    float jcur[2]={0},jprev[2]={0};
    int jittered=rear_jitter_jittered_resolve==rs&&rear_jitter_jittered_color==color;
    if(jittered){
        rear_jitter_for_resolve(rs,&jcur[0],&jcur[1]);
        if(!reset&&rear_jitter_used_resolve==rs-1)rear_jitter_for_resolve(rs-1,&jprev[0],&jprev[1]);
        else reset=1;
    }else{
        reset=1;
    }
    /* mode 9 tests post-writer sampling without rear raster jitter.
       Camera matrices and previous-frame MVs remain live. */
    if(reset){memcpy(prev,current,sizeof(prev));memcpy(prevorg,org,sizeof(prevorg));
              jprev[0]=jcur[0];jprev[1]=jcur[1];}
    memcpy(gpu,prev,sizeof(prev));memcpy(gpu+16,inv,sizeof(inv));
    for(UINT k=0;k<3;++k)gpu[32+k]=org[k]-prevorg[k];
    /* compare three fundamentally different velocity conventions using
       the SAME verified RAW handoff and identical direct NGX pixels.
       -2: cancel raster phase delta from MV (baseline NGX contract).
       -0.5: retain phase delta inside MV, for sign/convention isolation.
        1: force zero MV without discarding the NGX history.
       The shader's DeltaReset.w test implements these contracts; NO object
       replay is activated (native object MV replacement PSOs remain quarantined). */
    gpu[35]=reset?1.0f:-2.0f;
    gpu[36]=jcur[0]/(float)REAR_W;gpu[37]=jcur[1]/(float)REAR_H;
    gpu[38]=jprev[0]/(float)REAR_W;gpu[39]=jprev[1]/(float)REAR_H;
    if(!rear_scene_pipeline()){InterlockedExchange(&rear_scene_busy,0);return;}
    D3D12_SHADER_RESOURCE_VIEW_DESC sv;memset(&sv,0,sizeof(sv));
    sv.Format=DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    sv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels=1;
    if(rear_scene_srv_resource!=depth){
        if(rear_scene_srv_resource){
            D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
            hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=1;
            hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            ID3D12DescriptorHeap *new_heap=NULL;
            if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&new_heap))||!new_heap){
                InterlockedExchange(&rear_scene_failed,1);InterlockedExchange(&rear_scene_busy,0);return;
            }
            rear_scene_srv_heap=new_heap; /* retain the old heap while GPU can still read it */
        }
        ID3D12Device_CreateShaderResourceView(g_device,depth,&sv,cpu_handle(rear_scene_srv_heap,0,0));
        rear_scene_srv_resource=depth;
    }
    rear_scene_depth_transition(cl,depth,ds,REAR_READ);
    transition(cl,rear_scene_mv,REAR_READ,D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap *heap=rear_scene_srv_heap;
    real_SetDescriptorHeaps(cl,1,&heap);
    real_SetGraphicsRootSignature(cl,rear_scene_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(heap,0,0));
    real_SetGraphicsRoot32BitConstants(cl,1,40,gpu,0);
    real_SetPipelineState(cl,rear_scene_pso);
    real_OMSetRenderTargets(cl,1,&rear_scene_mv_rtv,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)REAR_W,(float)REAR_H,0,1};
    D3D12_RECT rect={0,0,(LONG)REAR_W,(LONG)REAR_H};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&rect);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    real_DrawInstanced(cl,3,1,0,0);
    transition(cl,rear_scene_mv,D3D12_RESOURCE_STATE_RENDER_TARGET,REAR_READ);
    LONG selected_mode=InterlockedCompareExchange(&rear_mode,0,0);
    ID3D12Resource *flow_mv=NULL;
    if(selected_mode==208 &&
       !InterlockedCompareExchange(&flow_failed_eval,0,0) &&
       selected_mode==InterlockedCompareExchange(&rear_mode,0,0))
        flow_mv=flow_build_mv(cl,s,color,depth,cs,rs,selected_mode,jcur[0],jcur[1],reset);
    restore_game_graphics_state(cl,s);
    if(selected_mode==178){
        static volatile LONG64 flow_eval_seen;
        LONG64 n=InterlockedIncrement64(&flow_eval_seen);
        if(n<=8 || n%180==0)
            log_msg("FM5 SELECT n=%lld rs=%lld mode=%ld world=134 rear=%s auto_view=%s jitter=%d reset_policy=%s",
                n,rs,selected_mode,"INDEPENDENT_SAMEFRAME_NGX",
                view_name(view_current()),jittered,"NORMAL");
    }
    int staged=0,feedback=0;
    if(selected_mode==70||selected_mode==178||selected_mode==208){
        if(selected_mode==208&&selected_mode!=InterlockedCompareExchange(&rear_mode,0,0)){
            static volatile LONG64 mid_switch_skips;
            LONG64 n=InterlockedIncrement64(&mid_switch_skips);
            if(n<=12||n%120==0)log_msg("FM5 SAFE SWITCH SKIP n=%lld old=%ld current=%ld rs=%lld",n,selected_mode,InterlockedCompareExchange(&rear_mode,0,0),rs);
        }else{
            if(flow_mv)InterlockedIncrement64(&flow_field_passed);
            (void)rear_eval_same_frame(cl,s,color,depth,cs,REAR_READ,rs,
                          selected_mode,jcur[0],jcur[1],reset,flow_mv);
        }
        /* No previous-frame delivery, no raw jitter recenter and NO private
           staging in these modes. Evaluate is recorded this exact resolve. */
    }
    rear_scene_depth_transition(cl,depth,REAR_READ,ds);
    restore_game_graphics_state(cl,s);
    if(s->compute_rs && !(selected_mode==70||selected_mode==178||selected_mode==208))
        real_SetComputeRootSignature(cl,s->compute_rs);
    AcquireSRWLockExclusive(&rear_scene_lock);
    memcpy(rear_scene_prev_clip,current,sizeof(current));memcpy(rear_scene_prev_origin,org,sizeof(org));
    rear_scene_prev=color;rear_scene_prev_resolve=rs;rear_scene_prev_valid=1;
    rear_jitter_used_resolve=jittered?rs:-1;
    InterlockedExchange64(&rear_scene_eval_resolve,rs);
    ReleaseSRWLockExclusive(&rear_scene_lock);
    LONG64 n=InterlockedIncrement64(&rear_scene_evals);
    if(n<=10||(n%300)==0)
        log_msg("FM5 [object marker] REAR n=%lld rs=%lld view=%ld preset=%s native=3072x1024 jitter=%d staged=%d feedback=%d inlineNGX=%d objectMV=%d replay=%u",
                n,rs,view_current(),dlss_preset_name(),jittered,staged,feedback,feedback==2,0,0u);
    InterlockedExchange(&rear_scene_busy,0);
}

/* pixel ownership: inline NGX may only replace native rear pixels that
   have valid depth and a plausible nonzero result. This is NOT an AA filter:
   each pixel is either exact NGX output or exact game source, unblended. */
static ID3D12DescriptorHeap *rear_compose_comp_rtvs,*rear_compose_comp_srvs;
static D3D12_CPU_DESCRIPTOR_HANDLE rear_compose_comp_rtv;
static ID3D12PipelineState *rear_compose_comp_pso;
static ID3D12RootSignature *rear_compose_comp_rs;
static ID3D12Resource *rear_compose_bound_color,*rear_compose_bound_depth,*rear_compose_bound_out;
static UINT rear_compose_comp_inc;
static volatile LONG rear_compose_comp_failed;
static int rear_compose_ready(void){
    if(rear_compose_comp_pso&&rear_compose_comp_tex&&rear_compose_comp_rs)return 1;
    if(InterlockedCompareExchange(&rear_compose_comp_failed,0,0)||!g_device)return 0;
    /* Shader and PSO work runs in rear's existing post-gameplay worker. */
    HMODULE cm=LoadLibraryW(L"d3dcompiler_47.dll"),dm=GetModuleHandleW(L"d3d12.dll");
    PfnD3DCompile compile=NULL;PfnD3D12SerializeRootSignature ser=NULL;
    if(cm)*(FARPROC*)&compile=GetProcAddress(cm,"D3DCompile");
    if(dm)*(FARPROC*)&ser=GetProcAddress(dm,"D3D12SerializeRootSignature");
    ID3DBlob *vs=NULL,*ps=NULL,*sig=NULL,*err=NULL;
    HRESULT hr=E_FAIL;
    if(!compile||!ser)goto fail;
    static const char vert[]="float4 main(uint id:SV_VertexID):SV_POSITION{float2 p=float2((id<<1)&2,id&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    static const char frag[]=
      "Texture2D<float3> Native:register(t0);Texture2D<float3> NGX:register(t1);Texture2D<float> Z:register(t2);"
      "cbuffer Options:register(b0){uint Mode;};"
      "float3 main(float4 p:SV_POSITION):SV_Target{uint2 q=(uint2)p.xy;"
      "float3 orig=Native.Load(int3(q,0));float3 aa=NGX.Load(int3(q,0));"
      "if(any(aa!=aa))return orig;"
      "if(Mode==6||Mode==70||(Mode>=178&&Mode<=192)||(Mode>=206&&Mode<=212)||(Mode>=72&&Mode<=75)||Mode==78||Mode==79||Mode==91||Mode==92)return aa;" /* direct output, to prove whether NGX is corrupt */
      "float z=Z.Load(int3(q,0));if(z<=1.e-7||z!=z)return orig;"
      "float src=dot(orig,float3(.2126,.7152,.0722));"
      "float dst=dot(aa,float3(.2126,.7152,.0722));"
      "if(dst<.00004 && src>.0001)return orig;"
      "if(src>.001 && dst<src*.35)return orig;"
      "return aa;}";
    hr=compile(vert,sizeof(vert)-1,"G1X_VS",NULL,NULL,"main","vs_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&vs,&err);
    if(FAILED(hr)||!vs)goto fail;
    if(err){err->lpVtbl->Release(err);err=NULL;}
    hr=compile(frag,sizeof(frag)-1,"G1X_PS",NULL,NULL,"main","ps_5_1",D3DCOMPILE_OPTIMIZATION_LEVEL1,0,&ps,&err);
    if(FAILED(hr)||!ps)goto fail;
    D3D12_DESCRIPTOR_RANGE rng;memset(&rng,0,sizeof(rng));rng.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;rng.NumDescriptors=3;
    D3D12_ROOT_PARAMETER rp[2];memset(rp,0,sizeof(rp));rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;rp[0].DescriptorTable.NumDescriptorRanges=1;rp[0].DescriptorTable.pDescriptorRanges=&rng;
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;rp[1].Constants.ShaderRegister=0;
    rp[1].Constants.Num32BitValues=1;
    D3D12_ROOT_SIGNATURE_DESC rd;memset(&rd,0,sizeof(rd));rd.NumParameters=2;rd.pParameters=rp;
    rd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    hr=ser(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,NULL);if(FAILED(hr)||!sig)goto fail;
    hr=ID3D12Device_CreateRootSignature(g_device,0,sig->lpVtbl->GetBufferPointer(sig),sig->lpVtbl->GetBufferSize(sig),&IID_ID3D12RootSignature,(void**)&rear_compose_comp_rs);
    if(FAILED(hr)||!rear_compose_comp_rs)goto fail;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;memset(&pd,0,sizeof(pd));
    pd.pRootSignature=rear_compose_comp_rs;pd.VS.pShaderBytecode=vs->lpVtbl->GetBufferPointer(vs);pd.VS.BytecodeLength=vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode=ps->lpVtbl->GetBufferPointer(ps);pd.PS.BytecodeLength=ps->lpVtbl->GetBufferSize(ps);
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable=TRUE;pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R11G11B10_FLOAT;
    pd.SampleDesc.Count=1;pd.SampleMask=UINT_MAX;pd.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    hr=ID3D12Device_CreateGraphicsPipelineState(g_device,&pd,&IID_ID3D12PipelineState,(void**)&rear_compose_comp_pso);
    if(FAILED(hr)||!rear_compose_comp_pso)goto fail;
    D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=1;
    hr=ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&rear_compose_comp_rtvs);
    if(FAILED(hr)||!rear_compose_comp_rtvs)goto fail;
    rear_compose_comp_rtv=cpu_handle(rear_compose_comp_rtvs,0,0);
    rear_compose_comp_inc=ID3D12Device_GetDescriptorHandleIncrementSize(g_device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_HEAP_PROPERTIES hp;memset(&hp,0,sizeof(hp));hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td;memset(&td,0,sizeof(td));td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width=REAR_W;td.Height=REAR_H;td.DepthOrArraySize=1;td.MipLevels=1;td.Format=DXGI_FORMAT_R11G11B10_FLOAT;
    td.SampleDesc.Count=1;td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    hr=ID3D12Device_CreateCommittedResource(g_device,&hp,D3D12_HEAP_FLAG_NONE,&td,REAR_READ,NULL,&IID_ID3D12Resource,(void**)&rear_compose_comp_tex);
    if(FAILED(hr)||!rear_compose_comp_tex)goto fail;
    ID3D12Device_CreateRenderTargetView(g_device,rear_compose_comp_tex,NULL,rear_compose_comp_rtv);
    log_msg("FM5 post-writer compositor prepared after gameplay (no AA filter)");
    return 1;
fail:
    if(err){const char *s=(const char*)err->lpVtbl->GetBufferPointer(err);if(s)log_msg("FM5 [rear compose] COMP COMPILE ERROR: %.400s",s);err->lpVtbl->Release(err);}
    InterlockedExchange(&rear_compose_comp_failed,1);
    log_msg("FM5 [rear compose] output compositor init FAILED hr=0x%08lx",(unsigned long)hr);
    return 0;
}
/* Input and output are separate; all three SRVs are bound only for this draw. */
static int rear_compose_ngx(ID3D12GraphicsCommandList *cl,const ListState *s,
                          ID3D12Resource *color,ID3D12Resource *depth,ID3D12Resource *out,
                          D3D12_RESOURCE_STATES original_color_state,LONG mode){
    if(!rear_compose_comp_tex||!rear_compose_comp_pso||!rear_compose_comp_rs||!out)return 0;
    if(!rear_compose_comp_srvs||rear_compose_bound_color!=color||rear_compose_bound_depth!=depth||rear_compose_bound_out!=out){
        /* Descriptor tables may still be referenced by submitted GPU work.
           Allocate a fresh immutable heap on identity changes only. Never
           overwrite a descriptor while a prior frame might be using it. */
        D3D12_DESCRIPTOR_HEAP_DESC hd;memset(&hd,0,sizeof(hd));
        hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=3;
        hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ID3D12DescriptorHeap *fresh=NULL;
        if(FAILED(ID3D12Device_CreateDescriptorHeap(g_device,&hd,&IID_ID3D12DescriptorHeap,(void**)&fresh))||!fresh)return 0;
        D3D12_SHADER_RESOURCE_VIEW_DESC v;memset(&v,0,sizeof(v));
        v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;
        v.Format=DXGI_FORMAT_R11G11B10_FLOAT;
        ID3D12Device_CreateShaderResourceView(g_device,color,&v,cpu_handle(fresh,0,rear_compose_comp_inc));
        ID3D12Device_CreateShaderResourceView(g_device,out,&v,cpu_handle(fresh,1,rear_compose_comp_inc));
        v.Format=DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        ID3D12Device_CreateShaderResourceView(g_device,depth,&v,cpu_handle(fresh,2,rear_compose_comp_inc));
        /* Previous heap intentionally retained until device retirement. */
        rear_compose_comp_srvs=fresh;
        rear_compose_bound_color=color;rear_compose_bound_out=out;rear_compose_bound_depth=depth;
    }
    /* The game's native writer has FINISHED before this runs. The post
       destination is RENDER_TARGET; the original live panorama stays intact. */
    if(original_color_state!=REAR_READ)transition(cl,color,original_color_state,REAR_READ);
    transition(cl,out,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,REAR_READ);
    transition(cl,rear_compose_comp_tex,REAR_READ,D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap *heap=rear_compose_comp_srvs;
    real_SetDescriptorHeaps(cl,1,&heap);real_SetGraphicsRootSignature(cl,rear_compose_comp_rs);
    real_SetGraphicsRootDescriptorTable(cl,0,gpu_handle(heap,0,rear_compose_comp_inc));
    real_SetGraphicsRoot32BitConstant(cl,1,(UINT)mode,0);
    real_SetPipelineState(cl,rear_compose_comp_pso);real_OMSetRenderTargets(cl,1,&rear_compose_comp_rtv,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)REAR_W,(float)REAR_H,0,1};D3D12_RECT rect={0,0,(LONG)REAR_W,(LONG)REAR_H};
    real_RSSetViewports(cl,1,&vp);real_RSSetScissorRects(cl,1,&rect);
    real_IASetPrimitiveTopology(cl,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);real_DrawInstanced(cl,3,1,0,0);
    transition(cl,rear_compose_comp_tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(cl,color,REAR_READ,D3D12_RESOURCE_STATE_COPY_DEST);
    cl->lpVtbl->CopyResource(cl,color,rear_compose_comp_tex);
    transition(cl,color,D3D12_RESOURCE_STATE_COPY_DEST,original_color_state);
    transition(cl,rear_compose_comp_tex,D3D12_RESOURCE_STATE_COPY_SOURCE,REAR_READ);
    transition(cl,out,REAR_READ,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    restore_game_graphics_state(cl,s);
    return 1;
}

static void rear_prebuild(void){
    if(InterlockedCompareExchange(&rear_ready,1,0)!=0)return;
    /* Expensive driver resources are prepared after the race started, in mirror view's
       existing low-priority worker, and never initialized by the loading hook. */
    ULONGLONG start=GetTickCount64();
    int ok=rear_scene_pipeline();
    /* Independent deferred setup; absence keeps AX88 fully usable. */
    (void)rear_compose_ready();
    (void)objmv_prepare(); /* optional, post-gameplay worker, not at native writer */
    InterlockedExchange(&rear_ready,ok?2:3);
    log_msg("FM5 [camera detect] NATIVE REAR PREWARM %s elapsed=%llums; AX88 isolated queue, [mirror view] AA fallback until first output",
            ok?"READY":"FAILED",(unsigned long long)(GetTickCount64()-start));
}
