/* Shared between hooks.c and dlss.c. */
#pragma once
#include <windows.h>
#include <d3d12.h>

void log_msg(const char *fmt, ...);
/* Optional per-game debug log (fh2_dlaa.log / fh3_dlaa.log, see hooks.c); no-op when it is off. */
void fh_log(const char *fmt, ...);

/* Legacy transition barrier issued through the unhooked ResourceBarrier. */
void hooks_transition(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES from,
                      D3D12_RESOURCE_STATES to);

/* dlss.c */
void dlss_init(ID3D12Device *device);
int dlss_enabled(void);
void dlss_toggle(void);
/* Ctrl+Shift+F7: next DLAA render preset. */
void dlss_cycle_preset(void);
const char *dlss_preset_name(void);
/* Jitter for the frame currently being recorded, in render pixels. Returns 0 when off. */
int dlss_jitter(float *x, float *y);
/* Runs DLAA on `color` in place (through an internal output texture and a copy).
   States are the resources' current legacy states; they are left unchanged. */
int dlss_run(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, D3D12_RESOURCE_STATES color_state,
             ID3D12Resource *depth, D3D12_RESOURCE_STATES depth_state, ID3D12Resource *motion,
             D3D12_RESOURCE_STATES motion_state, int depth_inverted, ID3D12Resource *responsivity);
/* Optional (FH3 mirrors): called after a successful world evaluation, before the output is copied back into colour.
   colour is in PIXEL|NON_PIXEL_SHADER_RESOURCE, out in UNORDERED_ACCESS; compute state may be changed.
   jitter_x/y: the sub-pixel offset (pixels) the scene colour was rendered with. */
void dlss_set_post_eval(void (*fn)(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, ID3D12Resource *out, unsigned w, unsigned h,
                                   float jitter_x, float jitter_y));
/* FH3 mirror DLAA: a second NGX feature with its own history (bridge export azngx_evaluate_rear_inline). */
int dlss_mirror_available(void);
int dlss_run_mirror(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, D3D12_RESOURCE_STATES color_state,
                    ID3D12Resource *depth, D3D12_RESOURCE_STATES depth_state, ID3D12Resource *motion,
                    float jx, float jy, int reset, int depth_inverted);
/* Updates temporal jitter/reset state after a DLAA attempt. */
void dlss_end_frame(int ran);
