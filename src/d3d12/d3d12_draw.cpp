#include "d3d12_backend.h"
#include "d3d12_upscaler.h"
#include "d3d12_raytracing.h"
#include "d3d12_aa.h"

#include <cstring>

static uint32_t prim_verts(uint32_t t, uint32_t n) {
    switch (t) {
    case 1: return n;
    case 2: return n * 2u;
    case 3: return n + 1u;
    case 4: return n * 3u;
    default: return n + 2u;
    }
}

static D3D_PRIMITIVE_TOPOLOGY map_topology(uint32_t t) {
    switch (t) {
    case 1: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case 2: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case 3: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case 4: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    case 5: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case 6: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    default: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}

static D3D12_PRIMITIVE_TOPOLOGY_TYPE map_topology_type(uint32_t t) {
    if (t == 1) return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    if (t == 2 || t == 3) return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
}

static DXGI_FORMAT vsdt_to_dxgi(int type) {
    switch (type) {
    case 0: return DXGI_FORMAT_R32_FLOAT;
    case 1: return DXGI_FORMAT_R32G32_FLOAT;
    case 2: return DXGI_FORMAT_R32G32B32_FLOAT;
    case 3: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 4: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case 5: return DXGI_FORMAT_R8G8B8A8_UINT;
    case 6: return DXGI_FORMAT_R16G16_SINT;
    case 7: return DXGI_FORMAT_R16G16B16A16_SINT;
    default: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    }
}

static D3D12_GPU_VIRTUAL_ADDRESS upload_ring_copy(const void *src, uint32_t bytes, uint32_t align = 16u) {
    if (!bytes) bytes = 16u;
    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    uint8_t *cpu = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    if (!fc.geo_ring.alloc_slice(bytes, align, &cpu, &gpu)) {
        dx_flush_and_reopen_cmd();
        if (!fc.geo_ring.alloc_slice(bytes, align, &cpu, &gpu)) {
            rt_fatal("DX12 geometry upload ring exhausted (%u bytes)", bytes);
        }
    }
    memcpy(cpu, src, bytes);
    return gpu;
}

static D3D12_GPU_VIRTUAL_ADDRESS get_buffer_gpu_va(DxRes *b) {
    if (!b || !b->mem) return 0;
    if (b->upload_frame == g_dx.frame_serial && b->upload_gen == b->dirty_gen && b->upload_gpu_va != 0) {
        return b->upload_gpu_va;
    }
    b->upload_gpu_va = upload_ring_copy(GPTR(b->mem), b->size, 16u);
    b->upload_frame = g_dx.frame_serial;
    b->upload_gen = b->dirty_gen;
    b->dirty = false;
    return b->upload_gpu_va;
}

static int build_input_layout(D3D12_INPUT_ELEMENT_DESC out_elems[16], uint32_t *out_num,
                              int present[16], bool has_stream[16]) {
    memset(present, 0, sizeof(int) * 16);
    uint32_t n = 0;
    auto add_elem = [&](UINT sem_idx, int vsdt_type, UINT slot, UINT offset) {
        if (n >= 16) return;
        D3D12_INPUT_ELEMENT_DESC &e = out_elems[n++];
        e.SemanticName = "TEXCOORD";
        e.SemanticIndex = sem_idx;
        e.Format = vsdt_to_dxgi(vsdt_type);
        e.InputSlot = slot;
        e.AlignedByteOffset = offset;
        e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        e.InstanceDataStepRate = 0;
        present[sem_idx] = 1;
    };

    if (g_dev->vs < 0xF0000000u) {
        if (!has_stream[0]) { *out_num = 0; return 0; }
        uint32_t fvf = g_dev->vs, off = 0;
        uint32_t pos = fvf & 0xEu;
        int rhw = (pos == 4) ? 1 : 0;
        add_elem(0, rhw ? 3 : 2, 0, 0);
        off = rhw ? 16u : 12u;
        if (pos >= 6 && pos <= 0xEu) {
            int nb = static_cast<int>((pos - 4) / 2);
            if (fvf & 0x1000u) nb--;
            if (nb > 0) { add_elem(1, nb - 1, 0, off); off += 4u * static_cast<uint32_t>(nb); }
            if (fvf & 0x1000u) { add_elem(2, 5, 0, off); off += 4u; }
        }
        if (fvf & 0x10u) { add_elem(3, 2, 0, off); off += 12u; }
        if (fvf & 0x20u) { add_elem(4, 0, 0, off); off += 4u; }
        if (fvf & 0x40u) { add_elem(5, 4, 0, off); off += 4u; }
        if (fvf & 0x80u) { add_elem(6, 4, 0, off); off += 4u; }
        int ntex = static_cast<int>((fvf >> 8) & 0xFu);
        static const int kSz[4] = {2, 3, 4, 1};
        for (int t = 0; t < ntex && t < 8; t++) {
            int comps = kSz[(fvf >> (16 + 2 * t)) & 3u];
            add_elem(static_cast<UINT>(7 + t), comps - 1, 0, off);
            off += 4u * static_cast<uint32_t>(comps);
        }
        *out_num = n;
        return rhw;
    }

    const VsInput *in = shader_vs_inputs(g_dev->vs);
    for (int r = 0; r < 16; r++) {
        if (in[r].stream < 0 || in[r].stream >= 16 || !has_stream[in[r].stream]) continue;
        add_elem(static_cast<UINT>(r), in[r].type, static_cast<UINT>(in[r].stream), static_cast<UINT>(in[r].offset));
    }
    *out_num = n;
    return 0;
}

static bool prepare_draw(uint32_t prim_type, const D3D12_VERTEX_BUFFER_VIEW vbvs[16], const bool has_stream[16],
                         const DrawMotionInfo *mv_info, int *out_rhw = nullptr) {
    dx_begin_frame_if_needed();

    DxRes *bound_tex[MAX_STAGES] = {};
    uint32_t scene_a = g_xbox_mem_offset ? MEM32(0x0072BFC0u) : 0u;
    uint32_t scene_b = g_xbox_mem_offset ? MEM32(0x0072BFC4u) : 0u;
    DxRes *cur_rt_raw = g_dev ? res_of(g_dev->rt) : nullptr;
    DxRes *cur_rt_owner = cur_rt_raw ? (cur_rt_raw->parent ? cur_rt_raw->parent : cur_rt_raw) : nullptr;
    bool rt_ran_now = false;
    bool scene_3d_ok = dx_is_scene_3d_eligible();
    for (int s = 0; s < static_cast<int>(MAX_STAGES); s++) {
        uint32_t to = g_dev->tex[s];
        if (to && (to == scene_a || to == scene_b)) {
            dx_aa_resolve_msaa_if_needed();
        }
        DxRes *t = res_of(to);
        if (t && !t->is_depth) {
            res_upload_dirty(t);
            bound_tex[s] = t;
            if (!rt_ran_now && scene_3d_ok && dx_rt_is_active() &&
                g_dx.scene_color_res && g_dx.scene_color_serial == g_dx.frame_serial &&
                g_dx.temporal.frame_mv_draws >= 3u) {
                DxRes *to_owner = t->parent ? t->parent : t;
                if (to_owner == g_dx.scene_color_res && to_owner != cur_rt_owner) {
                    dx_aa_resolve_msaa_if_needed();
                    dx_rt_execute_on_scene(to_owner);
                    rt_ran_now = true;
                }
            }
        }
    }

    dx_bind_render_targets();
    DxRes *rt = g_dx.bound_rt;
    if (!rt) return false;
    DxRes *ds = g_dx.bound_ds;

    for (int s = 0; s < static_cast<int>(MAX_STAGES); s++) {
        if (bound_tex[s] && (bound_tex[s] == rt || bound_tex[s] == rt->parent)) {
            bound_tex[s] = nullptr;
        }
    }

    int upscaled_srv_override = -1;
    int tex1_srv_override = -1;
    bool noise_pass_redirect = false;
    uint32_t noise_w = 0u, noise_h = 0u;
    DxRes *bb_res = g_dev ? res_of(g_dev->backbuffer) : nullptr;

    if (bound_tex[0] && g_dev && rt == bb_res && g_xbox_mem_offset && scene_3d_ok) {
        DxRes *t0_owner = bound_tex[0]->parent ? bound_tex[0]->parent : bound_tex[0];
        if (g_dx.scene_color_res && g_dx.scene_color_serial == g_dx.frame_serial &&
            t0_owner == g_dx.scene_color_res) {
            dx_aa_resolve_msaa_if_needed();
            if (g_dx.temporal.frame_mv_draws >= 3u) {
                dx_rt_execute_on_scene(t0_owner);
            }
            if (g_dx.mvec_written_serial == g_dx.frame_serial && g_dx.temporal.frame_mv_draws >= 3u) {
                upscaled_srv_override = dx_upscaler_on_scene_composite(t0_owner);
            }
            if (g_dx.rt_dirty) {
                dx_bind_render_targets();
                rt = g_dx.bound_rt;
                ds = g_dx.bound_ds;
                if (!rt) return false;
            }
        }
    }

    if (g_dev && bound_tex[1] && g_xbox_mem_offset && scene_3d_ok) {
        if (rt != bb_res) {
            D3D12_CPU_DESCRIPTOR_HANDLE noise_rtv{};
            if (dx_upscaler_begin_post_noise_pass(rt, g_dev->tex[0], g_dev->tex[1], &noise_rtv, &noise_w, &noise_h, &tex1_srv_override)) {
                g_dx.cmd->OMSetRenderTargets(1, &noise_rtv, FALSE, nullptr);
                g_dx.mvec_rt_bound = false;
                g_dx.rt_dirty = true;
                noise_pass_redirect = true;
            }
        } else {
            tex1_srv_override = dx_upscaler_get_post_noise_srv(g_dev->tex[1]);
        }
    }

    if (noise_pass_redirect) {
        D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(noise_w), static_cast<float>(noise_h), 0.0f, 1.0f};
        D3D12_RECT sc{0, 0, static_cast<LONG>(noise_w), static_cast<LONG>(noise_h)};
        g_dx.cmd->RSSetViewports(1, &vp);
        g_dx.cmd->RSSetScissorRects(1, &sc);
    } else {
        dx_apply_viewport();
    }

    D3D12_INPUT_ELEMENT_DESC elems[16];
    uint32_t num_elems = 0;
    int present[16];
    bool hs_copy[16];
    memcpy(hs_copy, has_stream, sizeof(hs_copy));
    int rhw = build_input_layout(elems, &num_elems, present, hs_copy);
    if (out_rhw) *out_rhw = rhw;

    DxRes *rt_owner = rt->parent ? rt->parent : rt;
    DXGI_FORMAT rtv_fmt = noise_pass_redirect ? DXGI_FORMAT_R8G8B8A8_UNORM : rt_owner->dxgi_fmt;
    DXGI_FORMAT dsv_fmt = DXGI_FORMAT_UNKNOWN;
    if (!noise_pass_redirect && ds) {
        if (dx_aa_is_msaa_bound() || g_dx.using_spare_ds) {
            dsv_fmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        } else {
            dsv_fmt = ds->parent ? ds->parent->dxgi_fmt : ds->dxgi_fmt;
        }
    }

    if ((g_dx.mvec_rt_bound || dx_aa_is_msaa_bound()) && !rhw) {
        dx_temporal_update_camera_if_needed(rt->w, rt->h);
    }

    D3D12_GPU_VIRTUAL_ADDRESS cbv_va = 0;
    ID3D12PipelineState *pso = shader_bind_and_get_pso(
        rhw, g_dev->vs, present, elems, num_elems, map_topology_type(prim_type), rtv_fmt, dsv_fmt,
        g_dx.mvec_rt_bound, mv_info, &cbv_va);

    uint32_t srv_base = dx_alloc_frame_srv_block(16);
    for (int s = 0; s < 8; s++) {
        int cpu_2d = g_dx.dummy_2d_srv;
        int cpu_cube = g_dx.dummy_cube_srv;
        if (s == 0 && upscaled_srv_override >= 0) {
            cpu_2d = upscaled_srv_override;
        } else if (s == 1 && tex1_srv_override >= 0) {
            cpu_2d = tex1_srv_override;
        } else if (bound_tex[s] && bound_tex[s]->srv_cpu_slot >= 0) {
            if (bound_tex[s]->kind == RES_CUBE) cpu_cube = bound_tex[s]->srv_cpu_slot;
            else cpu_2d = bound_tex[s]->srv_cpu_slot;
        }
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(srv_base + s), dx_srv_cpu(cpu_2d), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(srv_base + 8 + s), dx_srv_cpu(cpu_cube), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    g_dx.cmd->SetGraphicsRootSignature(g_dx.game_rs.Get());
    g_dx.cmd->SetPipelineState(pso);
    g_dx.cmd->SetGraphicsRootConstantBufferView(0, cbv_va);
    g_dx.cmd->SetGraphicsRootDescriptorTable(1, dx_srv_gpu_gpu(srv_base));
    g_dx.cmd->SetGraphicsRootDescriptorTable(2, dx_srv_gpu_gpu(srv_base + 8));
    for (int s = 0; s < 8; s++) {
        g_dx.cmd->SetGraphicsRootDescriptorTable(3u + static_cast<UINT>(s), dx_get_sampler_for_stage(s));
    }
    g_dx.cmd->OMSetStencilRef(g_dev->rs[57] & 0xFFu);
    g_dx.cmd->IASetPrimitiveTopology(map_topology(prim_type));

    for (UINT s = 0; s < 16; s++) {
        if (has_stream[s]) {
            g_dx.cmd->IASetVertexBuffers(s, 1, &vbvs[s]);
        }
    }
    return true;
}

static void bind_bound_streams(D3D12_VERTEX_BUFFER_VIEW vbvs[16], bool has_stream[16]) {
    memset(vbvs, 0, sizeof(D3D12_VERTEX_BUFFER_VIEW) * 16);
    memset(has_stream, 0, sizeof(bool) * 16);
    for (int s = 0; s < 16; s++) {
        DxRes *vb = res_of(g_dev->stream[s]);
        if (!vb || !vb->size) continue;
        vbvs[s].BufferLocation = get_buffer_gpu_va(vb);
        vbvs[s].SizeInBytes = vb->size;
        vbvs[s].StrideInBytes = g_dev->stride[s];
        has_stream[s] = true;
    }
}

static void draw_fan_nonindexed(uint32_t start_vertex, uint32_t prim_count) {
    uint32_t nidx = prim_count * 3u;
    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    uint8_t *cpu = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    if (!fc.geo_ring.alloc_slice(nidx * 4u, 16u, &cpu, &gpu)) {
        dx_flush_and_reopen_cmd();
        if (!fc.geo_ring.alloc_slice(nidx * 4u, 16u, &cpu, &gpu)) return;
    }
    uint32_t *idx = reinterpret_cast<uint32_t *>(cpu);
    for (uint32_t i = 0; i < prim_count; i++) {
        idx[3 * i + 0] = start_vertex;
        idx[3 * i + 1] = start_vertex + i + 1u;
        idx[3 * i + 2] = start_vertex + i + 2u;
    }
    D3D12_INDEX_BUFFER_VIEW ibv{gpu, nidx * 4u, DXGI_FORMAT_R32_UINT};
    g_dx.cmd->IASetIndexBuffer(&ibv);
    g_dx.cmd->DrawIndexedInstanced(nidx, 1, 0, 0, 0);
}

static void draw_fan_indexed(const void *src_indices, bool is32, uint32_t start_idx, uint32_t prim_count, int32_t base_vertex) {
    uint32_t nidx = prim_count * 3u;
    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    uint8_t *cpu = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    if (!fc.geo_ring.alloc_slice(nidx * 4u, 16u, &cpu, &gpu)) {
        dx_flush_and_reopen_cmd();
        if (!fc.geo_ring.alloc_slice(nidx * 4u, 16u, &cpu, &gpu)) return;
    }
    uint32_t *out = reinterpret_cast<uint32_t *>(cpu);
    auto rd = [&](uint32_t k) -> uint32_t {
        if (is32) return static_cast<const uint32_t *>(src_indices)[start_idx + k];
        return static_cast<const uint16_t *>(src_indices)[start_idx + k];
    };
    uint32_t i0 = rd(0);
    for (uint32_t i = 0; i < prim_count; i++) {
        out[3 * i + 0] = i0;
        out[3 * i + 1] = rd(i + 1u);
        out[3 * i + 2] = rd(i + 2u);
    }
    D3D12_INDEX_BUFFER_VIEW ibv{gpu, nidx * 4u, DXGI_FORMAT_R32_UINT};
    g_dx.cmd->IASetIndexBuffer(&ibv);
    g_dx.cmd->DrawIndexedInstanced(nidx, 1, 0, base_vertex, 0);
}

static void maybe_flush_diag(const char *tag, uint32_t prim_type, uint32_t prim_count) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("SH3_FLUSH_EACH") ? 1 : 0;
    if (!enabled) return;
    rt_log("DIAG flush before %s(prim=%u count=%u vs=0x%X ps=0x%X rt=%ux%u ds=%p tex0=%X)",
           tag, prim_type, prim_count, g_dev->vs, g_dev->ps,
           g_dx.bound_rt ? g_dx.bound_rt->w : 0, g_dx.bound_rt ? g_dx.bound_rt->h : 0,
           static_cast<void *>(g_dx.bound_ds), g_dev->tex[0]);
    dx_flush_and_reopen_cmd();
}

static void collect_bound_stream_ptrs(const uint8_t *ptrs[16], uint32_t strides[16], uint32_t sizes[16]) {
    for (int s = 0; s < 16; s++) {
        DxRes *vb = res_of(g_dev->stream[s]);
        ptrs[s] = (vb && vb->mem) ? static_cast<const uint8_t *>(GPTR(vb->mem)) : nullptr;
        strides[s] = g_dev->stride[s];
        sizes[s] = (vb && vb->mem) ? vb->size : 0u;
    }
}

void dx_draw_primitive(uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count) {
    if (!prim_count) return;
    dx_begin_frame_if_needed();
    D3D12_VERTEX_BUFFER_VIEW vbvs[16];
    bool has_stream[16];
    bind_bound_streams(vbvs, has_stream);
    DrawMotionInfo mvi{g_dev->stream[0], 0u, start_vertex, 0u, prim_count};
    int rhw = 0;
    if (!prepare_draw(prim_type, vbvs, has_stream, &mvi, &rhw)) return;

    if ((g_dx.mvec_rt_bound || dx_aa_is_msaa_bound()) && dx_rt_is_active() && dx_is_scene_3d_eligible()) {
        const uint8_t *ptrs[16];
        uint32_t strides[16];
        uint32_t sizes[16];
        collect_bound_stream_ptrs(ptrs, strides, sizes);
        dx_rt_record_draw(prim_type, prim_count, false, nullptr, false, start_vertex, 0, ptrs, strides, sizes, rhw, g_dev->vs);
    }

    if (prim_type == 6) {
        draw_fan_nonindexed(start_vertex, prim_count);
    } else {
        g_dx.cmd->DrawInstanced(prim_verts(prim_type, prim_count), 1, start_vertex, 0);
    }
    maybe_flush_diag("DP", prim_type, prim_count);
    g_dx.cur_draws++;
    if (prim_type >= 4) g_dx.cur_tris += prim_count;
}

void dx_draw_indexed_primitive(uint32_t prim_type, uint32_t, uint32_t, uint32_t start_idx, uint32_t prim_count) {
    if (!prim_count) return;
    DxRes *ib = res_of(g_dev->ib);
    if (!ib || !ib->mem) return;
    dx_begin_frame_if_needed();
    D3D12_VERTEX_BUFFER_VIEW vbvs[16];
    bool has_stream[16];
    bind_bound_streams(vbvs, has_stream);
    DrawMotionInfo mvi{g_dev->stream[0], g_dev->ib, start_idx, g_dev->base_vertex, prim_count};
    int rhw = 0;
    if (!prepare_draw(prim_type, vbvs, has_stream, &mvi, &rhw)) return;

    bool is32 = (ib->fmt == FMT_INDEX32);
    if ((g_dx.mvec_rt_bound || dx_aa_is_msaa_bound()) && dx_rt_is_active() && dx_is_scene_3d_eligible()) {
        const uint8_t *ptrs[16];
        uint32_t strides[16];
        uint32_t sizes[16];
        collect_bound_stream_ptrs(ptrs, strides, sizes);
        dx_rt_record_draw(prim_type, prim_count, true, GPTR(ib->mem), is32, start_idx,
                          static_cast<int32_t>(g_dev->base_vertex), ptrs, strides, sizes, rhw, g_dev->vs);
    }

    if (prim_type == 6) {
        draw_fan_indexed(GPTR(ib->mem), is32, start_idx, prim_count, static_cast<int32_t>(g_dev->base_vertex));
    } else {
        D3D12_INDEX_BUFFER_VIEW ibv{};
        ibv.BufferLocation = get_buffer_gpu_va(ib);
        ibv.SizeInBytes = ib->size;
        ibv.Format = is32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
        g_dx.cmd->IASetIndexBuffer(&ibv);
        g_dx.cmd->DrawIndexedInstanced(prim_verts(prim_type, prim_count), 1, start_idx, static_cast<INT>(g_dev->base_vertex), 0);
    }
    maybe_flush_diag("DIP", prim_type, prim_count);
    g_dx.cur_draws++;
    if (prim_type >= 4) g_dx.cur_tris += prim_count;
}

void dx_draw_primitive_up(uint32_t prim_type, uint32_t prim_count, uint32_t data_va, uint32_t stride) {
    if (!prim_count || !data_va || !stride) return;
    dx_begin_frame_if_needed();
    uint32_t nverts = prim_verts(prim_type, prim_count);
    uint32_t bytes = nverts * stride;

    D3D12_VERTEX_BUFFER_VIEW vbvs[16] = {};
    bool has_stream[16] = {};
    vbvs[0].BufferLocation = upload_ring_copy(GPTR(data_va), bytes, 16u);
    vbvs[0].SizeInBytes = bytes;
    vbvs[0].StrideInBytes = stride;
    has_stream[0] = true;

    DrawMotionInfo mvi{data_va | 0x80000000u, 0u, 0u, stride, prim_count};
    int rhw = 0;
    if (prepare_draw(prim_type, vbvs, has_stream, &mvi, &rhw)) {
        if ((g_dx.mvec_rt_bound || dx_aa_is_msaa_bound()) && dx_rt_is_active() && dx_is_scene_3d_eligible()) {
            const uint8_t *ptrs[16] = {};
            uint32_t strides[16] = {};
            uint32_t sizes[16] = {};
            ptrs[0] = static_cast<const uint8_t *>(GPTR(data_va));
            strides[0] = stride;
            sizes[0] = bytes;
            dx_rt_record_draw(prim_type, prim_count, false, nullptr, false, 0, 0, ptrs, strides, sizes, rhw, g_dev->vs);
        }
        if (prim_type == 6) {
            draw_fan_nonindexed(0, prim_count);
        } else {
            g_dx.cmd->DrawInstanced(nverts, 1, 0, 0);
        }
        maybe_flush_diag("DPUP", prim_type, prim_count);
        g_dx.cur_draws++;
        if (prim_type >= 4) g_dx.cur_tris += prim_count;
    }
    if (g_dev->stream[0]) res_release(g_dev->stream[0]);
    g_dev->stream[0] = 0;
}

void dx_draw_indexed_primitive_up(uint32_t prim_type, uint32_t min_idx, uint32_t num_verts, uint32_t prim_count,
                                  uint32_t idx_va, uint32_t idx_fmt, uint32_t vtx_va, uint32_t stride) {
    if (!prim_count || !idx_va || !vtx_va || !stride) return;
    dx_begin_frame_if_needed();
    uint32_t nidx = prim_verts(prim_type, prim_count);
    bool is32 = (idx_fmt == FMT_INDEX32);
    uint32_t isz = is32 ? 4u : 2u;
    uint32_t vbytes = (min_idx + num_verts) * stride;

    D3D12_VERTEX_BUFFER_VIEW vbvs[16] = {};
    bool has_stream[16] = {};
    vbvs[0].BufferLocation = upload_ring_copy(GPTR(vtx_va), vbytes, 16u);
    vbvs[0].SizeInBytes = vbytes;
    vbvs[0].StrideInBytes = stride;
    has_stream[0] = true;

    DrawMotionInfo mvi{vtx_va | 0x80000000u, idx_va | 0x80000000u, min_idx, num_verts, prim_count};
    int rhw = 0;
    if (prepare_draw(prim_type, vbvs, has_stream, &mvi, &rhw)) {
        if ((g_dx.mvec_rt_bound || dx_aa_is_msaa_bound()) && dx_rt_is_active() && dx_is_scene_3d_eligible()) {
            const uint8_t *ptrs[16] = {};
            uint32_t strides[16] = {};
            uint32_t sizes[16] = {};
            ptrs[0] = static_cast<const uint8_t *>(GPTR(vtx_va));
            strides[0] = stride;
            sizes[0] = vbytes;
            dx_rt_record_draw(prim_type, prim_count, true, GPTR(idx_va), is32, 0, 0, ptrs, strides, sizes, rhw, g_dev->vs);
        }
        if (prim_type == 6) {
            draw_fan_indexed(GPTR(idx_va), is32, 0, prim_count, 0);
        } else {
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = upload_ring_copy(GPTR(idx_va), nidx * isz, 16u);
            ibv.SizeInBytes = nidx * isz;
            ibv.Format = is32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
            g_dx.cmd->IASetIndexBuffer(&ibv);
            g_dx.cmd->DrawIndexedInstanced(nidx, 1, 0, 0, 0);
        }
        maybe_flush_diag("DIPUP", prim_type, prim_count);
        g_dx.cur_draws++;
        if (prim_type >= 4) g_dx.cur_tris += prim_count;
    }
    if (g_dev->stream[0]) res_release(g_dev->stream[0]);
    g_dev->stream[0] = 0;
    if (g_dev->ib) res_release(g_dev->ib);
    g_dev->ib = 0;
}
