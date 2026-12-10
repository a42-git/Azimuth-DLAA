#include "fm5_names.h"
/* Shared between hooks.c and dlss.c. */
#pragma once
#include <windows.h>
#include <d3d12.h>

void log_msg(const char *fmt, ...);

/* Legacy transition barrier issued through the unhooked ResourceBarrier. */
void hooks_transition(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES from,
                      D3D12_RESOURCE_STATES to);

/* dlss.c */
void dlss_init(ID3D12Device *device);
void dlss_preinit(void);
int dlss_enabled(void);
void dlss_toggle(void);
/* Reset DLSS temporal history and restart the generated jitter sequence. */
void dlss_reset_history(void);
/* Current generated jitter values without changing temporal state; diagnostics only. */
void dlss_debug_jitter(float *x, float *y);
void dlss_frame_jitter(float *x, float *y);
/* FM5 diagnostic: cycle explicit DLAA render preset requests (K/E/F/J). */
void dlss_cycle_preset(void);
int dlss_preset_value(void);
const char *dlss_preset_name(void);
/* 0 K, 1 M1, 2 M2, 3 M3 (see dlss.c). */
int dlss_preset_step(void);
/* Preset for the mirror NGX features (rear inline, chase housing). */
int dlss_aux_preset(void);
/* 1 when the preset-M policies apply: native shadows, no chase mirror split. */
int dlss_m_policy(void);
int dlss_cnn_preset(void);
/* Jitter for the frame currently being recorded, in render pixels. Returns 0 when off. */
int dlss_jitter(float *x, float *y);
/* Runs DLAA on `color` in place (through an internal output texture and a copy).
   States are the resources' current legacy states; they are left unchanged. */
int dlss_run(ID3D12GraphicsCommandList *cl, ID3D12Resource *color, D3D12_RESOURCE_STATES color_state,
             ID3D12Resource *depth, D3D12_RESOURCE_STATES depth_state, ID3D12Resource *motion,
             D3D12_RESOURCE_STATES motion_state, ID3D12Resource *responsivity,
             D3D12_RESOURCE_STATES responsivity_state, ID3D12Resource *animated_texture_mask,
             D3D12_RESOURCE_STATES animated_texture_state, ID3D12Resource *reflection_motion,
             D3D12_RESOURCE_STATES reflection_motion_state, int depth_inverted);
/* Updates temporal jitter/reset state after a DLAA attempt. */
void dlss_end_frame(int ran);

/* optional independent mirror region NGX context (requires rebuilt bridge). */
void dlss_housing_reset(void);
ID3D12Resource *dlss_housing_output(void);
ID3D12Resource *dlss_car_output(void);
void dlss_car_reset(void);
int dlss_car_available(void);
int dlss_run_car(ID3D12GraphicsCommandList *cl,ID3D12Resource *color,ID3D12Resource *depth,ID3D12Resource *motion,
    UINT w,UINT h,int depth_inverted,int preset);
int dlss_run_housing(ID3D12GraphicsCommandList *, ID3D12Resource *, ID3D12Resource *,
                     ID3D12Resource *, UINT, UINT, int);

int dlss_rear_bridge_available(void);

/* independent native rear NGX handle and GPU output (game queue only). */
int dlss_rear_inline_available(void);
ID3D12Resource *dlss_rear_inline_output(void);
void dlss_rear_inline_reset(void);
int dlss_run_rear_inline(ID3D12GraphicsCommandList *,ID3D12Resource *,ID3D12Resource *,
                         ID3D12Resource *,UINT,UINT,int,float,float);
