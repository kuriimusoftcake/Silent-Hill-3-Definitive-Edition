#include "d3d12_backend.h"
#include "d3d12_raytracing.h"
#include "d3d12_upscaler.h"
#include "../game/definitive_edition.h"
#include "../game/definitive_ui.h"

#include "rt_trace_cs_dxil.h"
#include "rt_denoise_cs_dxil.h"
#include "rt_composite_cs_dxil.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

bool shader_eval_vs_clip_pos(uint32_t vs_handle, const float vsc[96][4],
                             const uint8_t *vtx_streams[16], const uint32_t strides[16],
                             uint32_t vtx_idx, float out_clip[4]);

namespace {

static constexpr uint32_t kRtMaxSolidTris  = 48000u;
static constexpr uint32_t kRtMaxCutoutTris = 12000u;
static constexpr uint32_t kRtVertCacheCap  = 65536u;

struct RtTriMeta {
    float normalFlags[4];
    float albedoEmissive[4];
};

struct alignas(256) RtConstants {
    float invViewProj[16];
    float viewProj[16];
    float camPosNear[4];
    float camUpFar[4];
    float flashPosInt[4];
    float flashDirCone[4];
    float flashColorInner[4];
    float fogColorMode[4];
    float fogParams[4];
    float extraLightPos[4][4];
    float extraLightCol[4][4];
    uint32_t dimsFlags[4];
    uint32_t sceneDims[4];
    uint32_t mvecDims[4];
    float strengths[4];
};

struct RtGpuTex {
    ID3D12Resource *res = nullptr;
    D3D12MA::Allocation *alloc = nullptr;
    int srv = -1;
    int uav = -1;
    uint32_t w = 0;
    uint32_t h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct RtGpuBuf {
    ID3D12Resource *res = nullptr;
    D3D12MA::Allocation *alloc = nullptr;
    void *mapped = nullptr;
    uint64_t bytes = 0;
};

struct RtSceneLightSnap {
    float pos[3] = {};
    float range = 0.0f;
    float col[3] = {};
    bool valid = false;
};

struct RtState {
    bool supported = false;
    bool initialized = false;
    uint32_t tier = 0;

    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> trace_pso;
    ComPtr<ID3D12PipelineState> denoise_pso;
    ComPtr<ID3D12PipelineState> comp_pso;
    ComPtr<ID3D12PipelineState> copy_bgra_pso;
    ComPtr<ID3D12PipelineState> copy_rgba_pso;

    RtGpuBuf vb_up[DX12_FRAMES];
    RtGpuBuf meta_up[DX12_FRAMES];
    RtGpuBuf inst_up[DX12_FRAMES];
    RtGpuBuf cb_up[DX12_FRAMES];

    RtGpuBuf blas_solid_buf;
    RtGpuBuf blas_cutout_buf;
    RtGpuBuf tlas_buf;
    RtGpuBuf scratch_buf;

    RtGpuTex raw_direct;
    RtGpuTex raw_rad;
    RtGpuTex hist_direct[2];
    RtGpuTex hist_rad[2];
    RtGpuTex comp_out;
    int hist_idx = 0;
    bool hist_valid = false;
    uint32_t hist_w = 0;
    uint32_t hist_h = 0;
    uint64_t executed_serial = 0;

    std::vector<float> solid_verts;
    std::vector<RtTriMeta> solid_metas;
    std::vector<float> cutout_verts;
    std::vector<RtTriMeta> cutout_metas;
    std::vector<uint32_t> vcache_gen;
    std::vector<uint8_t> vcache_ok;
    std::vector<float> vcache_pos;
    uint32_t vcache_cur_gen = 1;
    uint32_t draw_count = 0;
    uint32_t solid_tri_count = 0;
    uint32_t cutout_tri_count = 0;
    uint64_t last_run_serial = 0;

    bool inv_vp_valid = false;
    uint64_t inv_vp_serial = 0;
    float inv_vp[16] = {};

    bool fog_captured = false;
    float snap_fog_color[3] = {};
    float snap_fog_mode = 0.0f;
    float snap_fog_params[3] = {1000.0f, 16000.0f, 0.0001f};
    RtSceneLightSnap snap_lights[4] = {};
    int snap_light_count = 0;
};

static RtState g_rt;

static bool mat_inv_d_rt(double inv[16], const double m[16]) {
    double r[16];
    r[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    r[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    r[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    r[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    r[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    r[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    r[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    r[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    r[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    r[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    r[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    r[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    r[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    r[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    r[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    r[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
    double det = m[0]*r[0] + m[1]*r[4] + m[2]*r[8] + m[3]*r[12];
    if (!std::isfinite(det) || fabs(det) < 1e-18) return false;
    double id = 1.0 / det;
    for (int i = 0; i < 16; i++) inv[i] = r[i] * id;
    return true;
}

static void free_rt_buf(RtGpuBuf &b, bool defer) {
    if (!b.res) return;
    if (defer && g_dx.initialized) {
        dx_defer_release({b.res, b.alloc, -1, -1, -1});
    } else {
        b.res->Release();
        if (b.alloc) b.alloc->Release();
    }
    b.res = nullptr;
    b.alloc = nullptr;
    b.mapped = nullptr;
    b.bytes = 0;
}

static bool ensure_rt_buf(RtGpuBuf &b, uint64_t req_bytes, D3D12_HEAP_TYPE heap,
                          D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init_state) {
    if (req_bytes < 256u) req_bytes = 256u;
    req_bytes = (req_bytes + 255u) & ~255ULL;
    if (b.res && b.bytes >= req_bytes) return true;
    uint64_t alloc_sz = std::max(req_bytes, b.bytes * 2u);
    free_rt_buf(b, true);

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = alloc_sz;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = heap;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, init_state, nullptr, &b.alloc, IID_PPV_ARGS(&b.res));
    if (FAILED(hr)) {
        rt_log("DXR buffer alloc failed (%llu bytes, hr=0x%08X)", static_cast<unsigned long long>(alloc_sz), static_cast<unsigned>(hr));
        return false;
    }
    b.bytes = alloc_sz;
    if (heap == D3D12_HEAP_TYPE_UPLOAD) {
        D3D12_RANGE nr{0, 0};
        b.res->Map(0, &nr, &b.mapped);
    }
    return true;
}

static void free_rt_tex(RtGpuTex &t, bool defer) {
    if (!t.res) return;
    if (defer && g_dx.initialized) {
        dx_defer_release({t.res, t.alloc, -1, -1, t.srv});
        if (t.uav >= 0) dx_defer_release({nullptr, nullptr, -1, -1, t.uav});
    } else {
        t.res->Release();
        if (t.alloc) t.alloc->Release();
    }
    t.res = nullptr;
    t.alloc = nullptr;
    t.srv = -1;
    t.uav = -1;
    t.w = 0;
    t.h = 0;
    t.fmt = DXGI_FORMAT_UNKNOWN;
    t.state = D3D12_RESOURCE_STATE_COMMON;
}

static bool ensure_rt_tex(RtGpuTex &t, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
    if (w == 0 || h == 0) return false;
    if (t.res && t.w == w && t.h == h && t.fmt == fmt) return true;
    free_rt_tex(t, true);

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                nullptr, &t.alloc, IID_PPV_ARGS(&t.res));
    if (FAILED(hr)) {
        rt_log("DXR tex alloc failed (%ux%u fmt=%u hr=0x%08X)", w, h, static_cast<unsigned>(fmt), static_cast<unsigned>(hr));
        return false;
    }
    t.w = w;
    t.h = h;
    t.fmt = fmt;
    t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    t.srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = fmt;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(t.res, &srvd, dx_srv_cpu(t.srv));

    t.uav = dx_alloc_srv_cpu_slot();
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = fmt;
    uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dx.device->CreateUnorderedAccessView(t.res, nullptr, &uavd, dx_srv_cpu(t.uav));
    return true;
}

static bool get_scene_depth_for_rt(ID3D12Resource **out_res, D3D12_RESOURCE_STATES **out_state,
                                   int *out_srv, uint32_t *out_w, uint32_t *out_h) {
    if (g_dx.scene_depth_serial != g_dx.frame_serial) return false;
    if (g_dx.scene_depth_is_spare && g_dx.spare_ds && g_dx.spare_ds_srv >= 0) {
        *out_res = g_dx.spare_ds;
        *out_state = &g_dx.spare_ds_state;
        *out_srv = g_dx.spare_ds_srv;
        *out_w = g_dx.spare_ds_w;
        *out_h = g_dx.spare_ds_h;
        return true;
    }
    if (g_dx.scene_depth_res) {
        DxRes *o = g_dx.scene_depth_res->parent ? g_dx.scene_depth_res->parent : g_dx.scene_depth_res;
        if (o->gpu_res && o->srv_cpu_slot >= 0) {
            *out_res = o->gpu_res;
            *out_state = &o->cur_state;
            *out_srv = o->srv_cpu_slot;
            *out_w = o->w;
            *out_h = o->h;
            return true;
        }
    }
    return false;
}

static void uav_barrier(ID3D12Resource *res) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    g_dx.cmd->ResourceBarrier(1, &b);
}

static void ensure_inv_vp(void) {
    if (g_rt.inv_vp_serial == g_dx.frame_serial && g_rt.inv_vp_valid) return;
    g_rt.inv_vp_serial = g_dx.frame_serial;
    double m[16], inv[16];
    for (int i = 0; i < 16; i++) m[i] = g_dx.temporal.cur_vp[i];
    if (mat_inv_d_rt(inv, m)) {
        for (int i = 0; i < 16; i++) g_rt.inv_vp[i] = static_cast<float>(inv[i]);
        g_rt.inv_vp_valid = true;
    } else {
        g_rt.inv_vp_valid = false;
    }
}

static void push_world_tri(bool is_cutout, const float a[3], const float b[3], const float c[3],
                           const float albedo[3], float emissive, float flags_f) {
    uint32_t &cnt = is_cutout ? g_rt.cutout_tri_count : g_rt.solid_tri_count;
    uint32_t cap = is_cutout ? kRtMaxCutoutTris : kRtMaxSolidTris;
    if (cnt >= cap) return;

    float e1x = b[0] - a[0], e1y = b[1] - a[1], e1z = b[2] - a[2];
    float e2x = c[0] - a[0], e2y = c[1] - a[1], e2z = c[2] - a[2];
    float l1sq = e1x*e1x + e1y*e1y + e1z*e1z;
    float l2sq = e2x*e2x + e2y*e2y + e2z*e2z;
    if (!(l1sq <= 1.0e11f) || !(l2sq <= 1.0e11f)) return;

    float nx = e1y * e2z - e1z * e2y;
    float ny = e1z * e2x - e1x * e2z;
    float nz = e1x * e2y - e1y * e2x;
    float nl2 = nx*nx + ny*ny + nz*nz;
    if (!(nl2 >= 1e-6f)) return;
    float inl = 1.0f / sqrtf(nl2);
    nx *= inl; ny *= inl; nz *= inl;

    float *vp = (is_cutout ? g_rt.cutout_verts.data() : g_rt.solid_verts.data()) + static_cast<size_t>(cnt) * 9u;
    vp[0] = a[0]; vp[1] = a[1]; vp[2] = a[2];
    vp[3] = b[0]; vp[4] = b[1]; vp[5] = b[2];
    vp[6] = c[0]; vp[7] = c[1]; vp[8] = c[2];

    RtTriMeta &tm = (is_cutout ? g_rt.cutout_metas : g_rt.solid_metas)[cnt];
    tm.normalFlags[0] = nx;
    tm.normalFlags[1] = ny;
    tm.normalFlags[2] = nz;
    tm.normalFlags[3] = flags_f;
    tm.albedoEmissive[0] = albedo[0];
    tm.albedoEmissive[1] = albedo[1];
    tm.albedoEmissive[2] = albedo[2];
    tm.albedoEmissive[3] = emissive;
    cnt++;
}

static void estimate_draw_albedo(float out_rgb[3], float *out_emissive) {
    out_rgb[0] = 0.24f;
    out_rgb[1] = 0.22f;
    out_rgb[2] = 0.20f;
    *out_emissive = 0.0f;
    if (!g_dev) return;

    float mr = g_dev->material[0], mg = g_dev->material[1], mb = g_dev->material[2];
    if (mr + mg + mb > 0.05f && mr <= 2.0f && mg <= 2.0f && mb <= 2.0f) {
        out_rgb[0] = std::clamp(mr * 0.42f, 0.04f, 0.72f);
        out_rgb[1] = std::clamp(mg * 0.42f, 0.04f, 0.72f);
        out_rgb[2] = std::clamp(mb * 0.42f, 0.04f, 0.72f);
    }
    float er = g_dev->material[12], eg = g_dev->material[13], eb = g_dev->material[14];
    float em = std::max(er, std::max(eg, eb));
    if (em > 0.25f && em <= 2.0f && g_dev->rs[137] != 0u) {
        *out_emissive = std::clamp((em - 0.20f) * 0.85f, 0.0f, 1.0f);
        out_rgb[0] = std::clamp(std::max(out_rgb[0], er * 0.75f), 0.04f, 0.95f);
        out_rgb[1] = std::clamp(std::max(out_rgb[1], eg * 0.75f), 0.04f, 0.95f);
        out_rgb[2] = std::clamp(std::max(out_rgb[2], eb * 0.75f), 0.04f, 0.95f);
    }
}

static void capture_scene_env_from_draw(void) {
    if (!g_dev) return;
    if (!g_rt.fog_captured && g_dev->rs[28] != 0u) {
        uint32_t fog_argb = g_dev->rs[34];
        g_rt.snap_fog_color[0] = ((fog_argb >> 16) & 255u) / 255.0f;
        g_rt.snap_fog_color[1] = ((fog_argb >> 8) & 255u) / 255.0f;
        g_rt.snap_fog_color[2] = (fog_argb & 255u) / 255.0f;
        g_rt.snap_fog_mode = static_cast<float>(g_dev->rs[35] ? g_dev->rs[35] : 3u);
        auto rsf_rt = [](uint32_t idx) -> float {
            float f = 0.0f;
            memcpy(&f, &g_dev->rs[idx], 4);
            return f;
        };
        float fs = rsf_rt(36);
        float fe = rsf_rt(37);
        float fd = rsf_rt(38);
        if (!std::isfinite(fs)) fs = 500.0f;
        if (!std::isfinite(fe) || fe <= fs + 50.0f) fe = fs + 12000.0f;
        if (!std::isfinite(fd) || fd < 0.0f) fd = 0.0001f;
        g_rt.snap_fog_params[0] = fs;
        g_rt.snap_fog_params[1] = fe;
        g_rt.snap_fog_params[2] = fd;
        g_rt.fog_captured = true;
    }

    if (g_rt.snap_light_count < 4 && g_dev->rs[137] != 0u) {
        for (int li = 0; li < 8 && g_rt.snap_light_count < 4; li++) {
            if (!g_dev->light_on[li]) continue;
            const D3d8Light &l = g_dev->light[li];
            if (l.type != 1u && l.type != 2u) continue;
            if (!std::isfinite(l.pos[0]) || !std::isfinite(l.pos[1]) || !std::isfinite(l.pos[2])) continue;
            float col_mag = l.diffuse[0] + l.diffuse[1] + l.diffuse[2];
            if (col_mag < 0.08f) continue;

            bool dup = false;
            for (int k = 0; k < g_rt.snap_light_count; k++) {
                float dx = g_rt.snap_lights[k].pos[0] - l.pos[0];
                float dy = g_rt.snap_lights[k].pos[1] - l.pos[1];
                float dz = g_rt.snap_lights[k].pos[2] - l.pos[2];
                if (dx*dx + dy*dy + dz*dz < 10000.0f) { dup = true; break; }
            }
            if (dup) continue;

            RtSceneLightSnap &dst = g_rt.snap_lights[g_rt.snap_light_count++];
            dst.pos[0] = l.pos[0];
            dst.pos[1] = l.pos[1];
            dst.pos[2] = l.pos[2];
            dst.range = (l.range > 50.0f && l.range < 100000.0f) ? l.range : 5500.0f;
            dst.col[0] = std::clamp(l.diffuse[0], 0.0f, 1.5f);
            dst.col[1] = std::clamp(l.diffuse[1], 0.0f, 1.5f);
            dst.col[2] = std::clamp(l.diffuse[2], 0.0f, 1.5f);
            dst.valid = true;
        }
    }
}

static bool proj_matches_main_cam(const float p[16]) {
    const float *cp = g_dx.temporal.cur_proj;
    if (fabsf(p[0]) < 1e-4f || fabsf(p[5]) < 1e-4f || fabsf(p[11]) < 0.5f || fabsf(p[15]) > 0.5f) {
        return false;
    }
    float dy = fabsf(p[5] - cp[5]) / std::max(fabsf(cp[5]), 0.1f);
    float dx = fabsf(p[0] - cp[0]) / std::max(fabsf(cp[0]), 0.1f);
    return (dy < 0.25f && dx < 0.35f);
}

static void read_sh3_flashlight(float pos[3], float dir[3], float *out_int, float *out_outer_cos, float *out_inner_cos) {
    pos[0] = pos[1] = pos[2] = 0.0f;
    dir[0] = 0.0f; dir[1] = 0.0f; dir[2] = 1.0f;
    *out_int = 0.0f;
    *out_outer_cos = 0.68f;
    *out_inner_cos = 0.92f;
    if (!g_xbox_mem_offset) return;

    uint32_t fl_ptr = MEM32(0x00848AF4u);
    if (fl_ptr < 0x00400000u || fl_ptr >= 0xF0000000u) {
        fl_ptr = MEM32(0x00848AF0u);
    }
    if (fl_ptr < 0x00400000u || fl_ptr >= 0xF0000000u) return;

    uint16_t fl_on  = MEM16(fl_ptr + 0x00u);
    uint16_t fl_lit = MEM16(fl_ptr + 0x02u);
    float raw_int   = MEMF(fl_ptr + 0x10u);
    if (fl_on == 0u || fl_lit == 0u || !std::isfinite(raw_int) || raw_int <= 0.02f) {
        return;
    }

    float px = MEMF(fl_ptr + 0x60u);
    float py = MEMF(fl_ptr + 0x64u);
    float pz = MEMF(fl_ptr + 0x68u);
    float dx = MEMF(fl_ptr + 0x70u);
    float dy = MEMF(fl_ptr + 0x74u);
    float dz = MEMF(fl_ptr + 0x78u);
    if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz) ||
        !std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) {
        px = MEMF(0x008983E0u); py = MEMF(0x008983E4u); pz = MEMF(0x008983E8u);
        dx = MEMF(0x008983D0u); dy = MEMF(0x008983D4u); dz = MEMF(0x008983D8u);
    }
    float dl = sqrtf(dx*dx + dy*dy + dz*dz);
    if (!std::isfinite(dl) || dl < 1e-4f) return;

    pos[0] = px; pos[1] = py; pos[2] = pz;
    dir[0] = dx / dl; dir[1] = dy / dl; dir[2] = dz / dl;
    *out_int = std::clamp(raw_int * g_sh3_config.dx12_flashlight_boost, 0.0f, 2.5f);

    float c_out = MEMF(fl_ptr + 0x34u);
    float c_in  = MEMF(fl_ptr + 0x3Cu);
    if (std::isfinite(c_out) && c_out > 0.25f && c_out < 0.98f) {
        *out_outer_cos = std::clamp(c_out, 0.35f, 0.92f);
    }
    if (std::isfinite(c_in) && c_in > *out_outer_cos + 0.04f && c_in <= 0.995f) {
        *out_inner_cos = c_in;
    } else {
        *out_inner_cos = std::min(0.96f, *out_outer_cos + 0.20f);
    }
}

}

bool dx_rt_supported(void) {
    return g_rt.supported;
}

bool dx_rt_is_active(void) {
    if (!g_rt.supported || !g_rt.initialized) return false;
    return g_sh3_config.dx12_rt_shadows || g_sh3_config.dx12_rt_ao ||
           g_sh3_config.dx12_rt_reflections || g_sh3_config.dx12_rt_pathtracing;
}

void dx_rt_init(void) {
    g_rt.supported = false;
    g_rt.initialized = false;
    g_rt.tier = 0;

    if (!g_dx.device || !g_dx.cmd) return;
    if (FAILED(g_dx.device.As(&g_dx.device5)) || !g_dx.device5) {
        rt_log("DXR 1.1: ID3D12Device5 unavailable; Ray Tracing disabled");
        return;
    }
    if (FAILED(g_dx.cmd.As(&g_dx.cmd4)) || !g_dx.cmd4) {
        rt_log("DXR 1.1: ID3D12GraphicsCommandList4 unavailable; Ray Tracing disabled");
        return;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    if (FAILED(g_dx.device5->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
        rt_log("DXR 1.1: CheckFeatureSupport(OPTIONS5) failed; Ray Tracing disabled");
        return;
    }
    g_rt.tier = static_cast<uint32_t>(opts5.RaytracingTier);
    g_sh3_config.stats.dxr_tier = g_rt.tier;
    if (opts5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
        rt_log("DXR 1.1 unsupported on %s (tier=%u); Ray Tracing auto-disabled",
               g_sh3_config.stats.adapter_name, g_rt.tier);
        g_sh3_config.dx12_rt_shadows = false;
        g_sh3_config.dx12_rt_ao = false;
        g_sh3_config.dx12_rt_reflections = false;
        g_sh3_config.dx12_rt_pathtracing = false;
        return;
    }

    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 7;
    srv_range.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE uav_range{};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.NumDescriptors = 2;
    uav_range.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uav_range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 3;
    rsd.pParameters = params;

    ComPtr<ID3DBlob> sig, err;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) {
        rt_log("DXR 1.1 root signature serialize failed (hr=0x%08X)", static_cast<unsigned>(hr));
        return;
    }
    hr = g_dx.device5->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_rt.rs));
    if (FAILED(hr)) {
        rt_log("DXR 1.1 CreateRootSignature failed (hr=0x%08X)", static_cast<unsigned>(hr));
        return;
    }

    auto make_cs_pso = [&](const unsigned char *bc, size_t sz, ComPtr<ID3D12PipelineState> &out) -> bool {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = g_rt.rs.Get();
        cpd.CS = {bc, sz};
        HRESULT phr = g_dx.device5->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&out));
        if (FAILED(phr)) {
            rt_log("DXR 1.1 CreateComputePipelineState failed (hr=0x%08X)", static_cast<unsigned>(phr));
            return false;
        }
        return true;
    };

    if (!make_cs_pso(kRtTraceCsDxil, sizeof(kRtTraceCsDxil), g_rt.trace_pso) ||
        !make_cs_pso(kRtDenoiseCsDxil, sizeof(kRtDenoiseCsDxil), g_rt.denoise_pso) ||
        !make_cs_pso(kRtCompositeCsDxil, sizeof(kRtCompositeCsDxil), g_rt.comp_pso)) {
        return;
    }

    static const char *kRtCopyHlsl = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
Texture2D gTex : register(t0);
SamplerState gSamp : register(s0);
float4 ps_main(VSOut inp) : SV_Target {
    return gTex.Sample(gSamp, inp.uv);
}
)";
    ComPtr<ID3DBlob> cvs, cps;
    if (SUCCEEDED(D3DCompile(kRtCopyHlsl, strlen(kRtCopyHlsl), "rt_copy.hlsl", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &cvs, &err)) &&
        SUCCEEDED(D3DCompile(kRtCopyHlsl, strlen(kRtCopyHlsl), "rt_copy.hlsl", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &cps, &err))) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
        gpd.pRootSignature = g_dx.blit_rs.Get();
        gpd.VS = {cvs->GetBufferPointer(), cvs->GetBufferSize()};
        gpd.PS = {cps->GetBufferPointer(), cps->GetBufferSize()};
        gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpd.SampleMask = UINT_MAX;
        gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpd.NumRenderTargets = 1;
        gpd.SampleDesc.Count = 1;
        gpd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
        g_dx.device5->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&g_rt.copy_bgra_pso));
        gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        g_dx.device5->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&g_rt.copy_rgba_pso));
    }

    g_rt.solid_verts.resize(static_cast<size_t>(kRtMaxSolidTris) * 9u);
    g_rt.solid_metas.resize(kRtMaxSolidTris);
    g_rt.cutout_verts.resize(static_cast<size_t>(kRtMaxCutoutTris) * 9u);
    g_rt.cutout_metas.resize(kRtMaxCutoutTris);
    g_rt.vcache_gen.assign(kRtVertCacheCap, 0u);
    g_rt.vcache_ok.assign(kRtVertCacheCap, 0u);
    g_rt.vcache_pos.resize(static_cast<size_t>(kRtVertCacheCap) * 3u);
    g_rt.vcache_cur_gen = 1u;
    g_rt.supported = true;
    g_rt.initialized = true;
    g_sh3_config.stats.dxr_supported = true;
    rt_log("Stage C Hybrid DXR 1.1 Ray Tracing ready (ID3D12Device5, Tier 1.1 inline RayQuery)");
}

void dx_rt_shutdown(void) {
    for (uint32_t i = 0; i < DX12_FRAMES; i++) {
        free_rt_buf(g_rt.vb_up[i], false);
        free_rt_buf(g_rt.meta_up[i], false);
        free_rt_buf(g_rt.inst_up[i], false);
        free_rt_buf(g_rt.cb_up[i], false);
    }
    free_rt_buf(g_rt.blas_solid_buf, false);
    free_rt_buf(g_rt.blas_cutout_buf, false);
    free_rt_buf(g_rt.tlas_buf, false);
    free_rt_buf(g_rt.scratch_buf, false);
    free_rt_tex(g_rt.raw_direct, false);
    free_rt_tex(g_rt.raw_rad, false);
    free_rt_tex(g_rt.hist_direct[0], false);
    free_rt_tex(g_rt.hist_direct[1], false);
    free_rt_tex(g_rt.hist_rad[0], false);
    free_rt_tex(g_rt.hist_rad[1], false);
    free_rt_tex(g_rt.comp_out, false);
    g_rt.trace_pso.Reset();
    g_rt.denoise_pso.Reset();
    g_rt.comp_pso.Reset();
    g_rt.copy_bgra_pso.Reset();
    g_rt.copy_rgba_pso.Reset();
    g_rt.rs.Reset();
    g_rt.solid_verts.clear();
    g_rt.solid_metas.clear();
    g_rt.cutout_verts.clear();
    g_rt.cutout_metas.clear();
    g_rt.vcache_gen.clear();
    g_rt.vcache_ok.clear();
    g_rt.vcache_pos.clear();
    g_rt.initialized = false;
    g_rt.supported = false;
}

void dx_rt_begin_frame(void) {
    g_rt.draw_count = 0;
    g_rt.solid_tri_count = 0;
    g_rt.cutout_tri_count = 0;
    g_rt.inv_vp_valid = false;
    g_rt.fog_captured = false;
    g_rt.snap_light_count = 0;
    for (int i = 0; i < 4; i++) g_rt.snap_lights[i].valid = false;
    g_sh3_config.stats.dxr_active = false;
    g_sh3_config.stats.dxr_tri_count = 0;
    g_sh3_config.stats.dxr_draw_count = 0;
}

void dx_rt_invalidate_history(void) {
    g_rt.hist_valid = false;
    g_rt.last_run_serial = 0;
}

void dx_rt_on_rt_resize(void) {
    g_rt.hist_valid = false;
    g_rt.hist_w = 0;
    g_rt.hist_h = 0;
    g_rt.executed_serial = 0;
    g_rt.last_run_serial = 0;
}

void dx_rt_record_draw(uint32_t prim_type, uint32_t prim_count, bool indexed,
                       const void *idx_data, bool idx32, uint32_t start_v_or_i, int32_t base_vertex,
                       const uint8_t *vtx_streams[16], const uint32_t strides[16], const uint32_t vtx_sizes[16],
                       int rhw, uint32_t vs_handle) {
    if (!dx_rt_is_active() || rhw || prim_type < 4u || prim_count == 0u) return;
    if (!g_dev || g_dx.in_portrait_render || !g_dx.temporal.cur_cam_valid || !dx_is_scene_3d_eligible()) return;

    uint32_t *rs = g_dev->rs;
    if ((rs[168] & 0xFu) == 0u) return;
    bool zenable = (rs[7] != 0u);
    bool zwrite  = (rs[14] != 0u);
    bool blend   = (rs[27] != 0u);
    if (!zenable || !zwrite || blend) return;

    bool alphatest = (rs[15] != 0u && rs[25] != 8u && (rs[24] & 0xFFu) > 0u);
    bool is_cutout = alphatest;
    if (!is_cutout && g_rt.solid_tri_count >= kRtMaxSolidTris) return;
    if (is_cutout && g_rt.cutout_tri_count >= kRtMaxCutoutTris) return;

    bool is_vs_func = shader_vs_has_func(vs_handle);
    bool fast_m4 = false;
    uint32_t fm_stream = 0u, fm_offset = 0u, fm_cbase = 0u;
    int fm_type = 0;
    float fm_mat[4][4] = {};
    uint16_t pos_in_mask = 0u;
    if (!is_vs_func) {
        if (!vtx_streams[0] || strides[0] < 12u || vtx_sizes[0] < 12u) return;
        if (!proj_matches_main_cam(g_dev->proj)) return;
    } else {
        ensure_inv_vp();
        if (!g_rt.inv_vp_valid) return;
        if (shader_vs_get_fast_mat4(vs_handle, &fm_stream, &fm_offset, &fm_type, &fm_cbase)) {
            if (fm_stream < 16u && vtx_streams[fm_stream] && strides[fm_stream] >= fm_offset + (fm_type == 3 ? 16u : 12u)) {
                const float *r0 = g_dev->vsc[fm_cbase + 0u];
                const float *r1 = g_dev->vsc[fm_cbase + 1u];
                const float *r2 = g_dev->vsc[fm_cbase + 2u];
                const float *r3 = g_dev->vsc[fm_cbase + 3u];
                const float *I = g_rt.inv_vp;
                for (int k = 0; k < 4; k++) {
                    for (int c = 0; c < 4; c++) {
                        fm_mat[k][c] = r0[k]*I[0 + c] + r1[k]*I[4 + c] + r2[k]*I[8 + c] + r3[k]*I[12 + c];
                    }
                }
                fast_m4 = true;
            }
        }
        pos_in_mask = shader_vs_pos_input_mask(vs_handle);
    }

    capture_scene_env_from_draw();

    float albedo[3], emissive = 0.0f;
    estimate_draw_albedo(albedo, &emissive);
    float flags_f = (is_vs_func ? 1.0f : 0.0f) + (is_cutout ? 2.0f : 0.0f);

    auto read_idx = [&](uint32_t k) -> int32_t {
        if (!indexed) return static_cast<int32_t>(start_v_or_i + k);
        uint32_t raw = idx32
            ? static_cast<const uint32_t *>(idx_data)[start_v_or_i + k]
            : static_cast<const uint16_t *>(idx_data)[start_v_or_i + k];
        return static_cast<int32_t>(raw) + base_vertex;
    };

    const float *W0 = g_dev->world[0];
    uint32_t vblend = (!is_vs_func && rs[151] <= 3u && vs_handle < 0xF0000000u && ((vs_handle & 0xEu) >= 6u))
        ? rs[151] : 0u;
    const VsInput *vs_in = is_vs_func ? shader_vs_inputs(vs_handle) : nullptr;

    uint32_t cur_gen = ++g_rt.vcache_cur_gen;
    if (cur_gen == 0u) {
        std::fill(g_rt.vcache_gen.begin(), g_rt.vcache_gen.end(), 0u);
        cur_gen = g_rt.vcache_cur_gen = 1u;
    }
    uint32_t *vc_gen = g_rt.vcache_gen.data();
    uint8_t *vc_ok = g_rt.vcache_ok.data();
    float *vc_pos = g_rt.vcache_pos.data();

    auto eval_world_uncached = [&](uint32_t uvi, float out_w[3]) -> bool {
        if (!is_vs_func) {
            size_t off = static_cast<size_t>(uvi) * strides[0];
            size_t need = 12u + (vblend > 0u ? static_cast<size_t>(vblend) * 4u : 0u);
            if (off + need > vtx_sizes[0]) return false;
            const float *p = reinterpret_cast<const float *>(vtx_streams[0] + off);
            float x = p[0], y = p[1], z = p[2];
            if (vblend > 0u) {
                const float *bw = p + 3;
                float wx = 0.0f, wy = 0.0f, wz = 0.0f, wl = 1.0f;
                for (uint32_t b = 0; b < vblend; b++) {
                    const float *Wb = g_dev->world[b];
                    float w = bw[b];
                    wx += w * (x * Wb[0] + y * Wb[4] + z * Wb[8]  + Wb[12]);
                    wy += w * (x * Wb[1] + y * Wb[5] + z * Wb[9]  + Wb[13]);
                    wz += w * (x * Wb[2] + y * Wb[6] + z * Wb[10] + Wb[14]);
                    wl -= w;
                }
                const float *Wl = g_dev->world[vblend];
                wx += wl * (x * Wl[0] + y * Wl[4] + z * Wl[8]  + Wl[12]);
                wy += wl * (x * Wl[1] + y * Wl[5] + z * Wl[9]  + Wl[13]);
                wz += wl * (x * Wl[2] + y * Wl[6] + z * Wl[10] + Wl[14]);
                out_w[0] = wx; out_w[1] = wy; out_w[2] = wz;
            } else {
                out_w[0] = x * W0[0] + y * W0[4] + z * W0[8]  + W0[12];
                out_w[1] = x * W0[1] + y * W0[5] + z * W0[9]  + W0[13];
                out_w[2] = x * W0[2] + y * W0[6] + z * W0[10] + W0[14];
            }
            return std::isfinite(out_w[0]) && std::isfinite(out_w[1]) && std::isfinite(out_w[2]);
        }
        if (fast_m4) {
            size_t need = (fm_type == 3) ? 16u : 12u;
            size_t off = static_cast<size_t>(uvi) * strides[fm_stream] + fm_offset;
            if (off + need > vtx_sizes[fm_stream]) return false;
            const float *p = reinterpret_cast<const float *>(vtx_streams[fm_stream] + off);
            float vx = p[0], vy = p[1], vz = p[2], vw = (fm_type == 3) ? p[3] : 1.0f;
            float wx = vx*fm_mat[0][0] + vy*fm_mat[1][0] + vz*fm_mat[2][0] + vw*fm_mat[3][0];
            float wy = vx*fm_mat[0][1] + vy*fm_mat[1][1] + vz*fm_mat[2][1] + vw*fm_mat[3][1];
            float wz = vx*fm_mat[0][2] + vy*fm_mat[1][2] + vz*fm_mat[2][2] + vw*fm_mat[3][2];
            float ww = vx*fm_mat[0][3] + vy*fm_mat[1][3] + vz*fm_mat[2][3] + vw*fm_mat[3][3];
            if (!std::isfinite(ww) || fabsf(ww - 1.0f) > 0.30f) return false;
            float iw = 1.0f / ww;
            out_w[0] = wx * iw;
            out_w[1] = wy * iw;
            out_w[2] = wz * iw;
            return std::isfinite(out_w[0]) && std::isfinite(out_w[1]) && std::isfinite(out_w[2]);
        }
        if (vs_in) {
            static const uint32_t kElemBytes[8] = {4u, 8u, 12u, 16u, 4u, 4u, 4u, 8u};
            uint16_t m = pos_in_mask;
            while (m) {
                int r = 0;
                uint16_t bit = m & static_cast<uint16_t>(-static_cast<int16_t>(m));
                while ((bit >> r) > 1u) r++;
                m ^= bit;
                int st = vs_in[r].stream;
                if (st < 0 || st >= 16 || !vtx_streams[st] || strides[st] == 0u) continue;
                size_t end_off = static_cast<size_t>(uvi) * strides[st] +
                                 static_cast<size_t>(vs_in[r].offset) +
                                 kElemBytes[vs_in[r].type & 7u];
                if (end_off > vtx_sizes[st]) return false;
            }
        }
        float clip[4];
        if (!shader_eval_vs_clip_pos(vs_handle, g_dev->vsc, vtx_streams, strides, uvi, clip)) return false;
        const float *I = g_rt.inv_vp;
        float wx = clip[0]*I[0] + clip[1]*I[4] + clip[2]*I[8]  + clip[3]*I[12];
        float wy = clip[0]*I[1] + clip[1]*I[5] + clip[2]*I[9]  + clip[3]*I[13];
        float wz = clip[0]*I[2] + clip[1]*I[6] + clip[2]*I[10] + clip[3]*I[14];
        float ww = clip[0]*I[3] + clip[1]*I[7] + clip[2]*I[11] + clip[3]*I[15];
        if (!std::isfinite(ww) || fabsf(ww - 1.0f) > 0.30f) return false;
        float iw = 1.0f / ww;
        out_w[0] = wx * iw;
        out_w[1] = wy * iw;
        out_w[2] = wz * iw;
        return std::isfinite(out_w[0]) && std::isfinite(out_w[1]) && std::isfinite(out_w[2]);
    };

    auto eval_world = [&](int32_t vi, float out_w[3]) -> bool {
        if (vi < 0) return false;
        uint32_t uvi = static_cast<uint32_t>(vi);
        if (uvi < kRtVertCacheCap) {
            if (vc_gen[uvi] == cur_gen) {
                if (!vc_ok[uvi]) return false;
                const float *cp = vc_pos + static_cast<size_t>(uvi) * 3u;
                out_w[0] = cp[0]; out_w[1] = cp[1]; out_w[2] = cp[2];
                return true;
            }
            bool ok = eval_world_uncached(uvi, out_w);
            vc_gen[uvi] = cur_gen;
            vc_ok[uvi] = ok ? 1u : 0u;
            if (ok) {
                float *cp = vc_pos + static_cast<size_t>(uvi) * 3u;
                cp[0] = out_w[0]; cp[1] = out_w[1]; cp[2] = out_w[2];
            }
            return ok;
        }
        return eval_world_uncached(uvi, out_w);
    };

    uint32_t before = g_rt.solid_tri_count + g_rt.cutout_tri_count;
    uint32_t cap = is_cutout ? kRtMaxCutoutTris : kRtMaxSolidTris;
    uint32_t &cur_cnt = is_cutout ? g_rt.cutout_tri_count : g_rt.solid_tri_count;
    for (uint32_t t = 0; t < prim_count && cur_cnt < cap; t++) {
        int32_t i0 = 0, i1 = 0, i2 = 0;
        if (prim_type == 4u) {
            i0 = read_idx(t * 3u + 0u);
            i1 = read_idx(t * 3u + 1u);
            i2 = read_idx(t * 3u + 2u);
        } else if (prim_type == 5u) {
            if (t & 1u) {
                i0 = read_idx(t + 1u);
                i1 = read_idx(t + 0u);
                i2 = read_idx(t + 2u);
            } else {
                i0 = read_idx(t + 0u);
                i1 = read_idx(t + 1u);
                i2 = read_idx(t + 2u);
            }
        } else if (prim_type == 6u) {
            i0 = read_idx(0u);
            i1 = read_idx(t + 1u);
            i2 = read_idx(t + 2u);
        } else {
            break;
        }
        if (i0 == i1 || i1 == i2 || i0 == i2) continue;
        float p0[3], p1[3], p2[3];
        if (!eval_world(i0, p0) || !eval_world(i1, p1) || !eval_world(i2, p2)) continue;
        push_world_tri(is_cutout, p0, p1, p2, albedo, emissive, flags_f);
    }
    if ((g_rt.solid_tri_count + g_rt.cutout_tri_count) > before) g_rt.draw_count++;
}

void dx_rt_execute_on_scene(DxRes *scene_rt) {
    if (!dx_rt_is_active() || !scene_rt || !g_dx.device5 || !g_dx.cmd4) return;
    if (g_rt.executed_serial == g_dx.frame_serial) return;
    if (!dx_is_scene_3d_eligible() || g_dx.temporal.frame_mv_draws < 3u) return;
    uint32_t total_tris = g_rt.solid_tri_count + g_rt.cutout_tri_count;
    if (total_tris < 12u || !g_dx.temporal.cur_cam_valid) return;

    DxRes *owner = scene_rt->parent ? scene_rt->parent : scene_rt;
    res_ensure_gpu(owner);
    if (!owner->gpu_res || owner->srv_cpu_slot < 0) return;

    ID3D12Resource *depth_res = nullptr;
    D3D12_RESOURCE_STATES *depth_state = nullptr;
    int depth_srv = -1;
    uint32_t raw_dw = 0u, raw_dh = 0u;
    if (!get_scene_depth_for_rt(&depth_res, &depth_state, &depth_srv, &raw_dw, &raw_dh)) return;

    uint32_t scene_w = owner->w;
    uint32_t scene_h = owner->h;
    if (scene_w < 64u || scene_h < 64u || raw_dw < 64u || raw_dh < 64u) return;

    uint32_t depth_w = std::min(raw_dw, scene_w);
    uint32_t depth_h = std::min(raw_dh, scene_h);

    uint32_t base_w = std::min(scene_w, std::max(g_dx.sc_w, 960u));
    uint32_t base_h = std::min(scene_h, std::max(g_dx.sc_h, 540u));
    uint32_t trace_w = std::clamp(base_w / 2u, 480u, 1280u);
    uint32_t trace_h = std::clamp(base_h / 2u, 270u, 720u);
    if (trace_w > scene_w) trace_w = scene_w;
    if (trace_h > scene_h) trace_h = scene_h;
    if (trace_w < 64u || trace_h < 64u) return;

    ensure_inv_vp();
    if (!g_rt.inv_vp_valid) return;

    if (g_rt.hist_w != trace_w || g_rt.hist_h != trace_h) {
        g_rt.hist_valid = false;
        g_rt.hist_w = trace_w;
        g_rt.hist_h = trace_h;
    }

    if (!ensure_rt_tex(g_rt.raw_direct, trace_w, trace_h, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_rt_tex(g_rt.raw_rad, trace_w, trace_h, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_rt_tex(g_rt.hist_direct[0], trace_w, trace_h, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_rt_tex(g_rt.hist_direct[1], trace_w, trace_h, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_rt_tex(g_rt.hist_rad[0], trace_w, trace_h, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_rt_tex(g_rt.hist_rad[1], trace_w, trace_h, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_rt_tex(g_rt.comp_out, scene_w, scene_h, DXGI_FORMAT_R8G8B8A8_UNORM)) {
        return;
    }

    uint32_t fi = g_dx.frame_idx % DX12_FRAMES;
    uint64_t solid_vb_bytes  = static_cast<uint64_t>(g_rt.solid_tri_count) * 3u * 12u;
    uint64_t cutout_vb_bytes = static_cast<uint64_t>(g_rt.cutout_tri_count) * 3u * 12u;
    uint64_t solid_vb_aligned = (solid_vb_bytes + 15u) & ~15ULL;
    uint64_t total_vb_bytes  = solid_vb_aligned + cutout_vb_bytes;
    uint64_t meta_bytes      = static_cast<uint64_t>(total_tris) * sizeof(RtTriMeta);

    if (!ensure_rt_buf(g_rt.vb_up[fi], total_vb_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ) ||
        !ensure_rt_buf(g_rt.meta_up[fi], meta_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ) ||
        !ensure_rt_buf(g_rt.inst_up[fi], 2u * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ) ||
        !ensure_rt_buf(g_rt.cb_up[fi], sizeof(RtConstants), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ)) {
        return;
    }

    uint8_t *vb_dst = static_cast<uint8_t *>(g_rt.vb_up[fi].mapped);
    uint8_t *meta_dst = static_cast<uint8_t *>(g_rt.meta_up[fi].mapped);
    if (g_rt.solid_tri_count > 0u) {
        memcpy(vb_dst, g_rt.solid_verts.data(), static_cast<size_t>(solid_vb_bytes));
        memcpy(meta_dst, g_rt.solid_metas.data(), static_cast<size_t>(g_rt.solid_tri_count) * sizeof(RtTriMeta));
    }
    if (g_rt.cutout_tri_count > 0u) {
        memcpy(vb_dst + solid_vb_aligned, g_rt.cutout_verts.data(), static_cast<size_t>(cutout_vb_bytes));
        memcpy(meta_dst + static_cast<size_t>(g_rt.solid_tri_count) * sizeof(RtTriMeta),
               g_rt.cutout_metas.data(), static_cast<size_t>(g_rt.cutout_tri_count) * sizeof(RtTriMeta));
    }

    D3D12_GPU_VIRTUAL_ADDRESS vb_gpu_base = g_rt.vb_up[fi].res->GetGPUVirtualAddress();
    D3D12_RAYTRACING_GEOMETRY_DESC gd_solid{};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blas_solid_in{};
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blas_solid_info{};
    if (g_rt.solid_tri_count > 0u) {
        gd_solid.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        gd_solid.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        gd_solid.Triangles.VertexBuffer.StartAddress = vb_gpu_base;
        gd_solid.Triangles.VertexBuffer.StrideInBytes = 12u;
        gd_solid.Triangles.VertexCount = g_rt.solid_tri_count * 3u;
        gd_solid.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;

        blas_solid_in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        blas_solid_in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        blas_solid_in.NumDescs = 1u;
        blas_solid_in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        blas_solid_in.pGeometryDescs = &gd_solid;
        g_dx.device5->GetRaytracingAccelerationStructurePrebuildInfo(&blas_solid_in, &blas_solid_info);
    }

    D3D12_RAYTRACING_GEOMETRY_DESC gd_cutout{};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blas_cutout_in{};
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blas_cutout_info{};
    if (g_rt.cutout_tri_count > 0u) {
        gd_cutout.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        gd_cutout.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        gd_cutout.Triangles.VertexBuffer.StartAddress = vb_gpu_base + solid_vb_aligned;
        gd_cutout.Triangles.VertexBuffer.StrideInBytes = 12u;
        gd_cutout.Triangles.VertexCount = g_rt.cutout_tri_count * 3u;
        gd_cutout.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;

        blas_cutout_in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        blas_cutout_in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        blas_cutout_in.NumDescs = 1u;
        blas_cutout_in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        blas_cutout_in.pGeometryDescs = &gd_cutout;
        g_dx.device5->GetRaytracingAccelerationStructurePrebuildInfo(&blas_cutout_in, &blas_cutout_info);
    }

    uint32_t num_inst = (g_rt.solid_tri_count > 0u ? 1u : 0u) + (g_rt.cutout_tri_count > 0u ? 1u : 0u);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas_in{};
    tlas_in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlas_in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    tlas_in.NumDescs = num_inst;
    tlas_in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlas_info{};
    g_dx.device5->GetRaytracingAccelerationStructurePrebuildInfo(&tlas_in, &tlas_info);

    uint64_t solid_scratch_aligned = (blas_solid_info.ScratchDataSizeInBytes + 255ULL) & ~255ULL;
    uint64_t blas_scratch_total = solid_scratch_aligned + blas_cutout_info.ScratchDataSizeInBytes;
    uint64_t scratch_req = std::max(tlas_info.ScratchDataSizeInBytes, blas_scratch_total);
    if (g_rt.solid_tri_count > 0u) {
        if (!ensure_rt_buf(g_rt.blas_solid_buf, blas_solid_info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) {
            return;
        }
    }
    if (g_rt.cutout_tri_count > 0u) {
        if (!ensure_rt_buf(g_rt.blas_cutout_buf, blas_cutout_info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) {
            return;
        }
    }
    if (!ensure_rt_buf(g_rt.tlas_buf, tlas_info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) ||
        !ensure_rt_buf(g_rt.scratch_buf, scratch_req, D3D12_HEAP_TYPE_DEFAULT,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
        return;
    }

    D3D12_RAYTRACING_INSTANCE_DESC insts[2] = {};
    uint32_t inst_idx = 0u;
    D3D12_GPU_VIRTUAL_ADDRESS scratch_va = g_rt.scratch_buf.res->GetGPUVirtualAddress();
    D3D12_RESOURCE_BARRIER blas_barriers[3] = {};
    UINT num_blas_barriers = 0u;
    if (g_rt.solid_tri_count > 0u) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd{};
        bd.DestAccelerationStructureData = g_rt.blas_solid_buf.res->GetGPUVirtualAddress();
        bd.Inputs = blas_solid_in;
        bd.ScratchAccelerationStructureData = scratch_va;
        g_dx.cmd4->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
        blas_barriers[num_blas_barriers].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        blas_barriers[num_blas_barriers].UAV.pResource = g_rt.blas_solid_buf.res;
        num_blas_barriers++;

        insts[inst_idx].Transform[0][0] = 1.0f;
        insts[inst_idx].Transform[1][1] = 1.0f;
        insts[inst_idx].Transform[2][2] = 1.0f;
        insts[inst_idx].InstanceID = 0u;
        insts[inst_idx].InstanceMask = 0x01u;
        insts[inst_idx].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        insts[inst_idx].AccelerationStructure = g_rt.blas_solid_buf.res->GetGPUVirtualAddress();
        inst_idx++;
    }
    if (g_rt.cutout_tri_count > 0u) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd{};
        bd.DestAccelerationStructureData = g_rt.blas_cutout_buf.res->GetGPUVirtualAddress();
        bd.Inputs = blas_cutout_in;
        bd.ScratchAccelerationStructureData = scratch_va + solid_scratch_aligned;
        g_dx.cmd4->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
        blas_barriers[num_blas_barriers].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        blas_barriers[num_blas_barriers].UAV.pResource = g_rt.blas_cutout_buf.res;
        num_blas_barriers++;

        insts[inst_idx].Transform[0][0] = 1.0f;
        insts[inst_idx].Transform[1][1] = 1.0f;
        insts[inst_idx].Transform[2][2] = 1.0f;
        insts[inst_idx].InstanceID = g_rt.solid_tri_count;
        insts[inst_idx].InstanceMask = 0x02u;
        insts[inst_idx].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        insts[inst_idx].AccelerationStructure = g_rt.blas_cutout_buf.res->GetGPUVirtualAddress();
        inst_idx++;
    }
    blas_barriers[num_blas_barriers].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    blas_barriers[num_blas_barriers].UAV.pResource = g_rt.scratch_buf.res;
    num_blas_barriers++;
    g_dx.cmd->ResourceBarrier(num_blas_barriers, blas_barriers);

    memcpy(g_rt.inst_up[fi].mapped, insts, sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * inst_idx);
    tlas_in.InstanceDescs = g_rt.inst_up[fi].res->GetGPUVirtualAddress();

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlas_desc{};
    tlas_desc.DestAccelerationStructureData = g_rt.tlas_buf.res->GetGPUVirtualAddress();
    tlas_desc.Inputs = tlas_in;
    tlas_desc.ScratchAccelerationStructureData = scratch_va;
    g_dx.cmd4->BuildRaytracingAccelerationStructure(&tlas_desc, 0, nullptr);
    uav_barrier(g_rt.tlas_buf.res);

    RtConstants cb{};
    memcpy(cb.invViewProj, g_rt.inv_vp, 64);
    memcpy(cb.viewProj, g_dx.temporal.cur_vp, 64);

    const float *V = g_dx.temporal.cur_view;
    cb.camPosNear[0] = -(V[12]*V[0] + V[13]*V[1] + V[14]*V[2]);
    cb.camPosNear[1] = -(V[12]*V[4] + V[13]*V[5] + V[14]*V[6]);
    cb.camPosNear[2] = -(V[12]*V[8] + V[13]*V[9] + V[14]*V[10]);
    cb.camPosNear[3] = g_dx.temporal.cam_near;

    cb.camUpFar[0] = 0.0f;
    cb.camUpFar[1] = -1.0f;
    cb.camUpFar[2] = 0.0f;
    cb.camUpFar[3] = g_dx.temporal.cam_far;

    float fl_pos[3], fl_dir[3], fl_int = 0.0f, fl_outer = 0.68f, fl_inner = 0.92f;
    read_sh3_flashlight(fl_pos, fl_dir, &fl_int, &fl_outer, &fl_inner);
    cb.flashPosInt[0] = fl_pos[0];
    cb.flashPosInt[1] = fl_pos[1];
    cb.flashPosInt[2] = fl_pos[2];
    cb.flashPosInt[3] = fl_int;
    cb.flashDirCone[0] = fl_dir[0];
    cb.flashDirCone[1] = fl_dir[1];
    cb.flashDirCone[2] = fl_dir[2];
    cb.flashDirCone[3] = fl_outer;
    cb.flashColorInner[0] = 1.0f;
    cb.flashColorInner[1] = 0.93f;
    cb.flashColorInner[2] = 0.80f;
    cb.flashColorInner[3] = fl_inner;

    if (g_rt.fog_captured) {
        cb.fogColorMode[0] = g_rt.snap_fog_color[0];
        cb.fogColorMode[1] = g_rt.snap_fog_color[1];
        cb.fogColorMode[2] = g_rt.snap_fog_color[2];
        cb.fogColorMode[3] = g_rt.snap_fog_mode;
        cb.fogParams[0] = g_rt.snap_fog_params[0];
        cb.fogParams[1] = g_rt.snap_fog_params[1];
        cb.fogParams[2] = g_rt.snap_fog_params[2];
    } else {
        cb.fogColorMode[0] = 0.04f;
        cb.fogColorMode[1] = 0.04f;
        cb.fogColorMode[2] = 0.04f;
        cb.fogColorMode[3] = 0.0f;
        cb.fogParams[0] = 1500.0f;
        cb.fogParams[1] = 18000.0f;
        cb.fogParams[2] = 0.0001f;
    }
    cb.fogParams[3] = static_cast<float>(g_dx.frame_serial & 0xFFFFu);

    for (int i = 0; i < g_rt.snap_light_count && i < 4; i++) {
        if (!g_rt.snap_lights[i].valid) continue;
        cb.extraLightPos[i][0] = g_rt.snap_lights[i].pos[0];
        cb.extraLightPos[i][1] = g_rt.snap_lights[i].pos[1];
        cb.extraLightPos[i][2] = g_rt.snap_lights[i].pos[2];
        cb.extraLightPos[i][3] = g_rt.snap_lights[i].range;
        cb.extraLightCol[i][0] = g_rt.snap_lights[i].col[0];
        cb.extraLightCol[i][1] = g_rt.snap_lights[i].col[1];
        cb.extraLightCol[i][2] = g_rt.snap_lights[i].col[2];
        cb.extraLightCol[i][3] = 1.0f;
    }

    uint32_t fbits = 0u;
    if (g_sh3_config.dx12_rt_shadows) fbits |= 1u;
    if (g_sh3_config.dx12_rt_ao) fbits |= 2u;
    if (g_sh3_config.dx12_rt_reflections) fbits |= 4u;
    if (g_sh3_config.dx12_rt_pathtracing) fbits |= 8u;
    bool frame_gap_cut = (g_rt.last_run_serial + 1u != g_dx.frame_serial);
    if (g_dx.temporal.camera_cut || !g_rt.hist_valid || frame_gap_cut) fbits |= 16u;
    fbits |= (static_cast<uint32_t>(std::clamp(g_sh3_config.dx12_rt_debug, 0, 3)) << 8u);

    bool has_mv = (g_dx.mvec_rt != nullptr && g_dx.mvec_rt_srv >= 0 &&
                   g_dx.mvec_rt_w >= 64u && g_dx.mvec_rt_h >= 64u &&
                   g_dx.mvec_written_serial == g_dx.frame_serial);
    uint32_t mv_w = has_mv ? g_dx.mvec_rt_w : trace_w;
    uint32_t mv_h = has_mv ? g_dx.mvec_rt_h : trace_h;
    if (!has_mv) fbits |= 16u;

    cb.dimsFlags[0] = trace_w;
    cb.dimsFlags[1] = trace_h;
    cb.dimsFlags[2] = static_cast<uint32_t>(g_dx.frame_serial);
    cb.dimsFlags[3] = fbits;
    cb.sceneDims[0] = scene_w;
    cb.sceneDims[1] = scene_h;
    cb.sceneDims[2] = depth_w;
    cb.sceneDims[3] = depth_h;
    cb.mvecDims[0]  = mv_w;
    cb.mvecDims[1]  = mv_h;
    cb.mvecDims[2]  = g_rt.solid_tri_count;
    cb.mvecDims[3]  = total_tris;
    cb.strengths[0] = g_sh3_config.dx12_rt_shadow_strength;
    cb.strengths[1] = g_sh3_config.dx12_rt_ao_strength;
    cb.strengths[2] = g_sh3_config.dx12_rt_refl_strength;
    cb.strengths[3] = static_cast<float>(total_tris);
    memcpy(g_rt.cb_up[fi].mapped, &cb, sizeof(cb));

    int cur_h = g_rt.hist_idx;
    int prev_h = 1 - cur_h;

    dx_transition(owner->gpu_res, &owner->cur_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx_transition(depth_res, depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (has_mv) dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx_transition(g_rt.raw_direct.res, &g_rt.raw_direct.state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dx_transition(g_rt.raw_rad.res, &g_rt.raw_rad.state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dx_transition(g_rt.hist_direct[prev_h].res, &g_rt.hist_direct[prev_h].state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx_transition(g_rt.hist_rad[prev_h].res, &g_rt.hist_rad[prev_h].state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx_transition(g_rt.hist_direct[cur_h].res, &g_rt.hist_direct[cur_h].state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dx_transition(g_rt.hist_rad[cur_h].res, &g_rt.hist_rad[cur_h].state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dx_transition(g_rt.comp_out.res, &g_rt.comp_out.state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);
    g_dx.cmd->SetComputeRootSignature(g_rt.rs.Get());
    g_dx.cmd->SetComputeRootConstantBufferView(0, g_rt.cb_up[fi].res->GetGPUVirtualAddress());

    uint32_t mv_srv = has_mv ? static_cast<uint32_t>(g_dx.mvec_rt_srv) : static_cast<uint32_t>(g_dx.dummy_2d_srv);
    uint32_t tgx = (trace_w + 7u) / 8u;
    uint32_t tgy = (trace_h + 7u) / 8u;
    uint32_t cgx = (scene_w + 7u) / 8u;
    uint32_t cgy = (scene_h + 7u) / 8u;

    {
        uint32_t b = dx_alloc_frame_srv_block(9);
        D3D12_SHADER_RESOURCE_VIEW_DESC tlas_srv{};
        tlas_srv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        tlas_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        tlas_srv.RaytracingAccelerationStructure.Location = g_rt.tlas_buf.res->GetGPUVirtualAddress();
        g_dx.device5->CreateShaderResourceView(nullptr, &tlas_srv, dx_srv_gpu_cpu(b + 0));

        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 1), dx_srv_cpu(owner->srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 2), dx_srv_cpu(depth_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 3), dx_srv_cpu(static_cast<int>(mv_srv)), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_SHADER_RESOURCE_VIEW_DESC meta_srv{};
        meta_srv.Format = DXGI_FORMAT_UNKNOWN;
        meta_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        meta_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        meta_srv.Buffer.NumElements = total_tris;
        meta_srv.Buffer.StructureByteStride = sizeof(RtTriMeta);
        g_dx.device5->CreateShaderResourceView(g_rt.meta_up[fi].res, &meta_srv, dx_srv_gpu_cpu(b + 4));

        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 5), dx_srv_cpu(g_rt.hist_direct[prev_h].srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 6), dx_srv_cpu(g_rt.hist_rad[prev_h].srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 7), dx_srv_cpu(g_rt.raw_direct.uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 8), dx_srv_cpu(g_rt.raw_rad.uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        g_dx.cmd->SetPipelineState(g_rt.trace_pso.Get());
        g_dx.cmd->SetComputeRootDescriptorTable(1, dx_srv_gpu_gpu(b));
        g_dx.cmd->SetComputeRootDescriptorTable(2, dx_srv_gpu_gpu(b + 7));
        g_dx.cmd->Dispatch(tgx, tgy, 1u);
    }

    dx_transition(g_rt.raw_direct.res, &g_rt.raw_direct.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx_transition(g_rt.raw_rad.res, &g_rt.raw_rad.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    {
        uint32_t b = dx_alloc_frame_srv_block(9);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 0), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 1), dx_srv_cpu(g_rt.raw_direct.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 2), dx_srv_cpu(depth_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 3), dx_srv_cpu(static_cast<int>(mv_srv)), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 4), dx_srv_cpu(g_rt.raw_rad.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 5), dx_srv_cpu(g_rt.hist_direct[prev_h].srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 6), dx_srv_cpu(g_rt.hist_rad[prev_h].srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 7), dx_srv_cpu(g_rt.hist_direct[cur_h].uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 8), dx_srv_cpu(g_rt.hist_rad[cur_h].uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        g_dx.cmd->SetPipelineState(g_rt.denoise_pso.Get());
        g_dx.cmd->SetComputeRootDescriptorTable(1, dx_srv_gpu_gpu(b));
        g_dx.cmd->SetComputeRootDescriptorTable(2, dx_srv_gpu_gpu(b + 7));
        g_dx.cmd->Dispatch(tgx, tgy, 1u);
    }

    dx_transition(g_rt.hist_direct[cur_h].res, &g_rt.hist_direct[cur_h].state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx_transition(g_rt.hist_rad[cur_h].res, &g_rt.hist_rad[cur_h].state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    {
        uint32_t b = dx_alloc_frame_srv_block(9);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 0), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 1), dx_srv_cpu(owner->srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 2), dx_srv_cpu(depth_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 3), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 4), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 5), dx_srv_cpu(g_rt.hist_direct[cur_h].srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 6), dx_srv_cpu(g_rt.hist_rad[cur_h].srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 7), dx_srv_cpu(g_rt.comp_out.uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(b + 8), dx_srv_cpu(g_rt.comp_out.uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        g_dx.cmd->SetPipelineState(g_rt.comp_pso.Get());
        g_dx.cmd->SetComputeRootDescriptorTable(1, dx_srv_gpu_gpu(b));
        g_dx.cmd->SetComputeRootDescriptorTable(2, dx_srv_gpu_gpu(b + 7));
        g_dx.cmd->Dispatch(cgx, cgy, 1u);
    }

    if (owner->dxgi_fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
        dx_transition(g_rt.comp_out.res, &g_rt.comp_out.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        dx_transition(owner->gpu_res, &owner->cur_state, D3D12_RESOURCE_STATE_COPY_DEST);
        g_dx.cmd->CopyResource(owner->gpu_res, g_rt.comp_out.res);
        dx_transition(owner->gpu_res, &owner->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    } else {
        ID3D12PipelineState *copy_pso = (owner->dxgi_fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
            ? g_rt.copy_bgra_pso.Get() : g_rt.copy_rgba_pso.Get();
        if (copy_pso) {
            dx_transition(g_rt.comp_out.res, &g_rt.comp_out.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            dx_transition(owner->gpu_res, &owner->cur_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = res_get_rtv(owner);
            g_dx.cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(scene_w), static_cast<float>(scene_h), 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, static_cast<LONG>(scene_w), static_cast<LONG>(scene_h)};
            g_dx.cmd->RSSetViewports(1, &vp);
            g_dx.cmd->RSSetScissorRects(1, &sc);
            uint32_t cb_slot = dx_alloc_frame_srv_block(1);
            g_dx.device5->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(cb_slot), dx_srv_cpu(g_rt.comp_out.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
            g_dx.cmd->SetPipelineState(copy_pso);
            g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(cb_slot));
            g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_dx.cmd->DrawInstanced(3, 1, 0, 0);
            dx_transition(owner->gpu_res, &owner->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
    }

    g_dx.cmd->SetGraphicsRootSignature(g_dx.game_rs.Get());
    g_dx.rt_dirty = true;

    g_rt.hist_idx = 1 - g_rt.hist_idx;
    g_rt.hist_valid = true;
    g_rt.executed_serial = g_dx.frame_serial;
    g_rt.last_run_serial = g_dx.frame_serial;
    g_sh3_config.stats.dxr_active = true;
    g_sh3_config.stats.dxr_tri_count = total_tris;
    g_sh3_config.stats.dxr_draw_count = g_rt.draw_count;
}
