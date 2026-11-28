#pragma once

#include <cstdint>

struct DxRes;

bool dx_rt_supported(void);
bool dx_rt_is_active(void);
void dx_rt_init(void);
void dx_rt_shutdown(void);
void dx_rt_begin_frame(void);
void dx_rt_on_rt_resize(void);
void dx_rt_invalidate_history(void);
void dx_rt_record_draw(uint32_t prim_type, uint32_t prim_count, bool indexed,
                       const void *idx_data, bool idx32, uint32_t start_v_or_i, int32_t base_vertex,
                       const uint8_t *vtx_streams[16], const uint32_t strides[16], const uint32_t vtx_sizes[16],
                       int rhw, uint32_t vs_handle);
void dx_rt_execute_on_scene(DxRes *scene_rt);
