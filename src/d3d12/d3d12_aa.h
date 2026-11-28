#pragma once

#include <cstdint>

struct DxRes;

void dx_aa_init(void);
void dx_aa_shutdown(void);
void dx_aa_on_rt_resize(void);
void dx_aa_on_sc_resize(void);
void dx_aa_begin_frame(void);

uint32_t dx_aa_msaa_samples(void);
bool dx_aa_is_msaa_bound(void);
uint32_t dx_aa_bound_sample_count(void);

#ifdef __d3d12_h__
bool dx_aa_try_bind_msaa(DxRes *rt, DxRes *ds, bool bind_mvec,
                         D3D12_CPU_DESCRIPTOR_HANDLE *out_rtv0,
                         D3D12_CPU_DESCRIPTOR_HANDLE *out_rtv1,
                         D3D12_CPU_DESCRIPTOR_HANDLE *out_dsv);
void dx_aa_clear_msaa(uint32_t flags, const float rgba[4], float z, uint8_t stencil,
                      UINT nrects, const D3D12_RECT *rects);
void dx_aa_resolve_msaa_if_needed(void);
int dx_aa_apply_post_aa(int src_srv_cpu_slot, uint32_t w, uint32_t h);
#endif
