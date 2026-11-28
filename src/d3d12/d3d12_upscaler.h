#pragma once

#include <cstdint>

struct DxRes;

void dx_upscaler_early_init(void);
void dx_upscaler_pre_resize(void);
void dx_upscaler_post_resize(uint32_t new_w, uint32_t new_h);
void dx_upscaler_sync_swapchain_if_needed(void);
void dx_upscaler_on_rt_resize(void);

bool dx_upscaler_wants_mvec(void);
bool dx_upscaler_wants_jitter(void);
bool dx_upscaler_is_scaling_active(void);
bool dx_upscaler_get_target_render_res(uint32_t display_w, uint32_t display_h, uint32_t *out_w, uint32_t *out_h);
uint32_t dx_upscaler_get_jitter_phase_count(uint32_t render_w, uint32_t display_w);
float dx_upscaler_get_mip_lod_bias(uint32_t render_w, uint32_t display_w);

void dx_upscaler_begin_frame(void);
int dx_upscaler_on_scene_composite(DxRes *scene_rt);
int dx_upscaler_get_frame_upscaled_srv(void);
void dx_upscaler_prepare_present(float vp_x, float vp_y, float vp_w, float vp_h, const float blit_consts[12]);
bool dx_upscaler_force_vsync_off(void);
void dx_upscaler_pre_present(void);
void dx_upscaler_post_present(void);
void dx_upscaler_shutdown(void);

bool dx_upscaler_dlss_available(void);
bool dx_upscaler_dlssg_available(void);
bool dx_upscaler_reflex_available(void);
bool dx_upscaler_fsr_available(void);
bool dx_upscaler_fsr_fg_available(void);
bool dx_upscaler_fg_any_available(void);
const char *dx_upscaler_fg_resolved_label(void);

#ifdef __d3d12_h__
HRESULT dx_upscaler_create_factory(UINT flags, IDXGIFactory6 **out_factory);
void dx_upscaler_probe_adapter(IDXGIAdapter1 *adapter);
HRESULT dx_upscaler_create_device(IDXGIAdapter1 *adapter, ID3D12Device **out_device);
void dx_upscaler_post_device_init(ID3D12Device *device, ID3D12CommandQueue *queue);
ID3D12Device *dx_upscaler_native_device(void);
HRESULT dx_upscaler_create_swapchain(HWND hwnd, uint32_t w, uint32_t h, IDXGISwapChain3 **out_sc);
bool dx_upscaler_begin_post_noise_pass(DxRes *target_rt, uint32_t tex0_obj, uint32_t tex1_obj,
                                       D3D12_CPU_DESCRIPTOR_HANDLE *out_rtv, uint32_t *out_w, uint32_t *out_h,
                                       int *out_tex1_srv);
int dx_upscaler_get_post_noise_srv(uint32_t tex_obj);
#endif
