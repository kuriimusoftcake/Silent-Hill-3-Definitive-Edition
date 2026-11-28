#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "D3D12MemAlloc.h"

#include "../runtime/rt.h"
#include "../game/game_config.h"

#include <cstdint>
#include <vector>

using Microsoft::WRL::ComPtr;

enum D3d8Fmt : uint32_t {
    FMT_R8G8B8 = 20,
    FMT_A8R8G8B8 = 21,
    FMT_X8R8G8B8 = 22,
    FMT_R5G6B5 = 23,
    FMT_X1R5G5B5 = 24,
    FMT_A1R5G5B5 = 25,
    FMT_A4R4G4B4 = 26,
    FMT_A8 = 28,
    FMT_X4R4G4B4 = 30,
    FMT_P8 = 41,
    FMT_L8 = 50,
    FMT_A8L8 = 51,
    FMT_A4L4 = 52,
    FMT_V8U8 = 60,
    FMT_D16_LOCKABLE = 70,
    FMT_D32 = 71,
    FMT_D15S1 = 73,
    FMT_D24S8 = 75,
    FMT_D24X8 = 77,
    FMT_D24X4S4 = 79,
    FMT_D16 = 80,
    FMT_VERTEXDATA = 100,
    FMT_INDEX16 = 101,
    FMT_INDEX32 = 102,
    FMT_DXT1 = 0x31545844u,
    FMT_DXT2 = 0x32545844u,
    FMT_DXT3 = 0x33545844u,
    FMT_DXT4 = 0x34545844u,
    FMT_DXT5 = 0x35545844u,
};

static constexpr uint32_t SH3_D3DERR_INVALIDCALL = 0x8876086Cu;
static constexpr uint32_t SH3_D3DERR_NOTAVAILABLE = 0x8876086Au;
static constexpr uint32_t SH3_D3DERR_NOTFOUND = 0x88760870u;
static constexpr uint32_t SH3_E_NOINTERFACE = 0x80004002u;

static constexpr uint32_t DX12_FRAMES = 3;
static constexpr uint32_t RS_COUNT = 256;
static constexpr uint32_t TSS_COUNT = 32;
static constexpr uint32_t MAX_STAGES = 8;

struct DxUploadRing {
    ComPtr<ID3D12Resource> buf;
    D3D12MA::Allocation *alloc = nullptr;
    uint8_t *cpu_base = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu_base = 0;
    uint32_t capacity = 0;
    uint32_t head = 0;

    bool alloc_slice(uint32_t bytes, uint32_t align, uint8_t **out_cpu, D3D12_GPU_VIRTUAL_ADDRESS *out_gpu, uint32_t *out_off = nullptr) {
        uint32_t off = (head + align - 1u) & ~(align - 1u);
        if (off + bytes > capacity) return false;
        head = off + bytes;
        if (out_cpu) *out_cpu = cpu_base + off;
        if (out_gpu) *out_gpu = gpu_base + off;
        if (out_off) *out_off = off;
        return true;
    }
    void reset() { head = 0; }
};

struct DeferredRelease {
    ID3D12Resource *res = nullptr;
    D3D12MA::Allocation *alloc = nullptr;
    int rtv_slot = -1;
    int dsv_slot = -1;
    int srv_cpu_slot = -1;
    uint64_t fence_val = 0;
};

struct DxFrameCtx {
    ComPtr<ID3D12CommandAllocator> cmd_alloc;
    uint64_t fence_value = 0;
    DxUploadRing geo_ring;
    DxUploadRing cbv_ring;
    uint32_t srv_cursor = 0;
};

enum ResKind { RES_TEXTURE = 1, RES_CUBE = 2, RES_SURFACE = 3, RES_VB = 4, RES_IB = 5 };

struct DxRes {
    int kind = 0;
    uint32_t obj = 0;
    uint32_t refs = 1;
    uint32_t fmt = 0;
    uint32_t usage = 0;
    uint32_t pool = 0;
    uint32_t w = 0, h = 0, levels = 1;
    uint32_t surf[6][14] = {};
    DxRes *parent = nullptr;
    int level = 0, face = 0;

    uint32_t mem = 0;
    uint32_t size = 0;
    uint32_t pitch = 0;
    bool dirty = false;
    bool is_depth = false;
    bool is_rt = false;

    uint32_t pal_idx = 0xFFFFFFFFu;
    uint32_t pal_ver = 0;

    ID3D12Resource *gpu_res = nullptr;
    D3D12MA::Allocation *gpu_alloc = nullptr;
    DXGI_FORMAT dxgi_fmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES cur_state = D3D12_RESOURCE_STATE_COMMON;
    int srv_cpu_slot = -1;
    int rtv_slot = -1;
    int dsv_slot = -1;

    uint64_t upload_frame = 0;
    D3D12_GPU_VIRTUAL_ADDRESS upload_gpu_va = 0;
    uint32_t upload_gen = 0;
    uint32_t dirty_gen = 1;
};

struct D3d8Light {
    uint32_t type;
    float diffuse[4], specular[4], ambient[4];
    float pos[3], dir[3];
    float range, falloff, att0, att1, att2, theta, phi;
};

struct VsInput {
    int stream = -1;
    int offset = 0;
    int type = 0;
};

struct D3d8Dev {
    uint32_t obj = 0;
    uint32_t rs[RS_COUNT] = {};
    uint32_t tss[MAX_STAGES][TSS_COUNT] = {};
    float world[4][16] = {};
    float view[16] = {};
    float proj[16] = {};
    float texm[MAX_STAGES][16] = {};
    float vp_x = 0, vp_y = 0, vp_w = 640, vp_h = 480, vp_minz = 0, vp_maxz = 1;
    float material[17] = {};
    D3d8Light light[8] = {};
    int light_on[8] = {};
    uint32_t tex[MAX_STAGES] = {};
    uint32_t stream[16] = {};
    uint32_t stride[16] = {};
    uint32_t ib = 0, base_vertex = 0;
    uint32_t vs = 0, ps = 0;
    float vsc[96][4] = {};
    float psc[8][4] = {};
    uint32_t rt = 0, ds = 0;
    uint32_t backbuffer = 0, autodepth = 0;
    uint32_t bb_w = 0, bb_h = 0;
    uint32_t *palette[65536] = {};
    uint32_t pal_version[65536] = {};
    uint32_t cur_palette = 0;
};

struct Dx12Core {
    bool initialized = false;
    bool in_frame = false;
    bool tearing_supported = false;

    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Device5> device5;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swapchain;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12GraphicsCommandList4> cmd4;
    D3D12MA::Allocator *allocator = nullptr;

    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event = nullptr;
    uint64_t next_fence = 1;
    uint64_t frame_serial = 1;
    uint32_t frame_idx = 0;
    DxFrameCtx frames[DX12_FRAMES];
    std::vector<DeferredRelease> deferred_releases;

    ComPtr<ID3D12Resource> sc_buffers[DX12_FRAMES];
    D3D12_CPU_DESCRIPTOR_HANDLE sc_rtvs[DX12_FRAMES] = {};
    uint32_t sc_w = 1280, sc_h = 720;

    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12DescriptorHeap> dsv_heap;
    ComPtr<ID3D12DescriptorHeap> srv_cpu_heap;
    ComPtr<ID3D12DescriptorHeap> srv_gpu_heap;
    ComPtr<ID3D12DescriptorHeap> sampler_heap;

    uint32_t rtv_inc = 0, dsv_inc = 0, srv_inc = 0, sampler_inc = 0;

    ComPtr<ID3D12RootSignature> game_rs;
    ComPtr<ID3D12RootSignature> blit_rs;
    ComPtr<ID3D12RootSignature> mvec_debug_rs;
    ComPtr<ID3D12PipelineState> blit_pso;
    ComPtr<ID3D12PipelineState> pause_blur_pso;
    ComPtr<ID3D12PipelineState> pause_blur_bgra_pso;
    ComPtr<ID3D12PipelineState> inv_portrait_pso;
    ComPtr<ID3D12PipelineState> mvec_debug_pso;

    ID3D12Resource *mvec_rt = nullptr;
    D3D12MA::Allocation *mvec_rt_alloc = nullptr;
    int mvec_rt_rtv = -1;
    int mvec_rt_srv = -1;
    uint32_t mvec_rt_w = 0, mvec_rt_h = 0;
    D3D12_RESOURCE_STATES mvec_rt_state = D3D12_RESOURCE_STATE_COMMON;
    bool mvec_rt_bound = false;
    uint64_t mvec_cleared_serial = 0;
    uint64_t mvec_written_serial = 0;
    bool mvec_has_frame_data = false;

    ID3D12Resource *pause_rt = nullptr;
    D3D12MA::Allocation *pause_rt_alloc = nullptr;
    int pause_rt_rtv = -1;
    int pause_rt_srv = -1;
    uint32_t pause_rt_w = 0, pause_rt_h = 0;
    D3D12_RESOURCE_STATES pause_rt_state = D3D12_RESOURCE_STATE_COMMON;

    ID3D12Resource *world_snap_rt = nullptr;
    D3D12MA::Allocation *world_snap_alloc = nullptr;
    int world_snap_srv = -1;
    D3D12_CPU_DESCRIPTOR_HANDLE world_snap_imgui_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE world_snap_imgui_gpu{};
    bool world_snap_imgui_alloc = false;
    uint32_t world_snap_w = 0, world_snap_h = 0;
    DXGI_FORMAT world_snap_fmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES world_snap_state = D3D12_RESOURCE_STATE_COMMON;
    bool world_snap_valid = false;
    uint64_t inv_bg_drawn_serial = 0;

    uint32_t inv_portrait_raw_surf = 0;
    uint32_t inv_portrait_ds_surf = 0;
    ID3D12Resource *inv_portrait_rt = nullptr;
    D3D12MA::Allocation *inv_portrait_alloc = nullptr;
    int inv_portrait_rtv = -1;
    D3D12_CPU_DESCRIPTOR_HANDLE inv_portrait_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE inv_portrait_srv_gpu{};
    uint32_t inv_portrait_w = 0, inv_portrait_h = 0;
    D3D12_RESOURCE_STATES inv_portrait_state = D3D12_RESOURCE_STATE_COMMON;
    bool inv_portrait_valid = false;
    bool in_portrait_render = false;
    float portrait_key_dir[3]  = {0.0f, 0.0f, 1.0f};
    float portrait_fill_dir[3] = {0.0f, 0.0f, 1.0f};
    float portrait_rim_dir[3]  = {0.0f, 0.0f, -1.0f};

    ID3D12Resource *pause_logo_tex = nullptr;
    D3D12MA::Allocation *pause_logo_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE pause_logo_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE pause_logo_srv_gpu{};
    uint32_t pause_logo_w = 0, pause_logo_h = 0;

    ID3D12Resource *title_bg_tex = nullptr;
    D3D12MA::Allocation *title_bg_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE title_bg_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE title_bg_srv_gpu{};
    uint32_t title_bg_w = 0, title_bg_h = 0;

    ID3D12Resource *options_bg_tex = nullptr;
    D3D12MA::Allocation *options_bg_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE options_bg_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE options_bg_srv_gpu{};
    uint32_t options_bg_w = 0, options_bg_h = 0;

    ID3D12Resource *save_bg_tex = nullptr;
    D3D12MA::Allocation *save_bg_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE save_bg_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE save_bg_srv_gpu{};
    uint32_t save_bg_w = 0, save_bg_h = 0;

    ID3D12Resource *save_portrait_tex = nullptr;
    D3D12MA::Allocation *save_portrait_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE save_portrait_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE save_portrait_srv_gpu{};
    uint32_t save_portrait_w = 0, save_portrait_h = 0;

    ID3D12Resource *xbox_ctrl_tex = nullptr;
    D3D12MA::Allocation *xbox_ctrl_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE xbox_ctrl_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE xbox_ctrl_srv_gpu{};
    uint32_t xbox_ctrl_w = 0, xbox_ctrl_h = 0;

    ID3D12Resource *ps_ctrl_tex = nullptr;
    D3D12MA::Allocation *ps_ctrl_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE ps_ctrl_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE ps_ctrl_srv_gpu{};
    uint32_t ps_ctrl_w = 0, ps_ctrl_h = 0;

    ID3D12Resource *pause_glow_tex = nullptr;
    D3D12MA::Allocation *pause_glow_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE pause_glow_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE pause_glow_srv_gpu{};

    ID3D12Resource *boot_konami_tex = nullptr;
    D3D12MA::Allocation *boot_konami_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE boot_konami_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE boot_konami_srv_gpu{};
    uint32_t boot_konami_w = 0, boot_konami_h = 0;

    ID3D12Resource *boot_kcet_tex = nullptr;
    D3D12MA::Allocation *boot_kcet_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE boot_kcet_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE boot_kcet_srv_gpu{};
    uint32_t boot_kcet_w = 0, boot_kcet_h = 0;

    ID3D12Resource *boot_definitive_tex = nullptr;
    D3D12MA::Allocation *boot_definitive_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE boot_definitive_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE boot_definitive_srv_gpu{};
    uint32_t boot_definitive_w = 0, boot_definitive_h = 0;

    ID3D12Resource *warning_bg_tex = nullptr;
    D3D12MA::Allocation *warning_bg_alloc = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE warning_bg_srv_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE warning_bg_srv_gpu{};
    uint32_t warning_bg_w = 0, warning_bg_h = 0;

    ID3D12Resource *dummy_2d = nullptr;
    D3D12MA::Allocation *dummy_2d_alloc = nullptr;
    int dummy_2d_srv = -1;
    ID3D12Resource *dummy_cube = nullptr;
    D3D12MA::Allocation *dummy_cube_alloc = nullptr;
    int dummy_cube_srv = -1;

    ID3D12Resource *front_tex = nullptr;
    D3D12MA::Allocation *front_alloc = nullptr;
    uint32_t front_w = 0, front_h = 0;
    D3D12_RESOURCE_STATES front_state = D3D12_RESOURCE_STATE_COMMON;

    ID3D12Resource *spare_ds = nullptr;
    D3D12MA::Allocation *spare_ds_alloc = nullptr;
    int spare_ds_dsv = -1;
    int spare_ds_srv = -1;
    uint32_t spare_ds_w = 0, spare_ds_h = 0;
    D3D12_RESOURCE_STATES spare_ds_state = D3D12_RESOURCE_STATE_COMMON;

    DxRes *scene_color_res = nullptr;
    uint64_t scene_color_serial = 0;

    DxRes *scene_depth_res = nullptr;
    bool scene_depth_is_spare = false;
    uint64_t scene_depth_serial = 0;

    DxRes *bound_rt = nullptr;
    DxRes *bound_ds = nullptr;
    bool using_spare_ds = false;
    bool rt_dirty = true;

    struct TemporalState {
        bool prev_cam_valid = false;
        bool cur_cam_valid = false;
        bool camera_cut = false;
        uint64_t cur_cam_serial = 0;
        float cur_view[16] = {};
        float cur_proj[16] = {};
        float cur_vp[16] = {};
        float prev_view[16] = {};
        float prev_proj[16] = {};
        float prev_vp[16] = {};
        float clip_to_prev_clip[16] = {};
        float cam_near = 10.0f;
        float cam_far = 100000.0f;
        float cam_fov_y = 0.785398f;
        float jitter_px_x = 0.0f;
        float jitter_px_y = 0.0f;
        float jitter_ndc_x = 0.0f;
        float jitter_ndc_y = 0.0f;
        uint32_t jitter_index = 0;
        uint32_t jitter_phase = 16;
        uint32_t frame_mv_draws = 0;
        uint32_t frame_mv_matched = 0;
        uint32_t frame_mv_fallback = 0;
        uint32_t prev_room_id = 0xFFFFFFFFu;
        uint8_t prev_stage_id = 0xFFu;
        uint32_t prev_game_state = 0xFFFFFFFFu;
        uint32_t prev_ui_mask = 0xFFFFFFFFu;
        uint32_t prev_cam_type = 0xFFFFFFFFu;
        int prev_cam_cfg = -1;
        bool prev_fade_opaque = false;
    } temporal;

    uint32_t cur_draws = 0;
    uint32_t cur_tris = 0;
};

struct DrawMotionInfo {
    uint32_t vb0_key = 0;
    uint32_t ib_key = 0;
    uint32_t start_v_or_i = 0;
    uint32_t base_vertex = 0;
    uint32_t prim_count = 0;
};

extern Dx12Core g_dx;
extern D3d8Dev *g_dev;

void dx_init_core(void);
void dx_begin_frame_if_needed(void);
void dx_flush_gpu(void);
void dx_flush_and_reopen_cmd(void);
void dx_transition(ID3D12Resource *res, D3D12_RESOURCE_STATES *cur_state, D3D12_RESOURCE_STATES target);
void dx_defer_release(const DeferredRelease &dr);
int dx_alloc_rtv_slot(void);
void dx_free_rtv_slot(int slot);
int dx_alloc_dsv_slot(void);
void dx_free_dsv_slot(int slot);
int dx_alloc_srv_cpu_slot(void);
void dx_free_srv_cpu_slot(int slot);
D3D12_CPU_DESCRIPTOR_HANDLE dx_rtv_cpu(int slot);
D3D12_CPU_DESCRIPTOR_HANDLE dx_dsv_cpu(int slot);
D3D12_CPU_DESCRIPTOR_HANDLE dx_srv_cpu(int slot);
D3D12_CPU_DESCRIPTOR_HANDLE dx_srv_gpu_cpu(uint32_t slot);
D3D12_GPU_DESCRIPTOR_HANDLE dx_srv_gpu_gpu(uint32_t slot);
uint32_t dx_alloc_frame_srv_block(uint32_t count);
void dx_present_frame(void);
void dx_rebuild_swapchain_rtvs(void);
void dx_clear_targets(uint32_t nrects, uint32_t rects_va, uint32_t flags, uint32_t color, float z, uint32_t stencil);
void dx_bind_render_targets(void);
void dx_apply_viewport(void);

void res_init_vtables(void);
DxRes *res_of(uint32_t obj);
void res_addref(uint32_t obj);
void res_release(uint32_t obj);
uint32_t res_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, int cube);
uint32_t res_surface(uint32_t w, uint32_t h, uint32_t fmt, int is_rt, int is_depth);
uint32_t res_buffer(int kind, uint32_t size, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool);
void res_ensure_gpu(DxRes *t);
void res_upload_dirty(DxRes *t);
D3D12_CPU_DESCRIPTOR_HANDLE res_get_rtv(DxRes *s);
D3D12_CPU_DESCRIPTOR_HANDLE res_get_dsv(DxRes *s);
ID3D12Resource *res_gpu_resource(DxRes *s, D3D12_RESOURCE_STATES **out_state);
uint32_t res_copy_rects(uint32_t src_o, uint32_t rects, uint32_t n, uint32_t dst_o, uint32_t points);
void res_snapshot_front(void);
uint32_t res_read_front(uint32_t dst_o);
uint32_t res_active_texture_count(void);

uint32_t shader_create_vs(uint32_t decl, uint32_t func);
uint32_t shader_create_ps(uint32_t func);
void shader_delete_vs(uint32_t h);
void shader_delete_ps(uint32_t h);
const VsInput *shader_vs_inputs(uint32_t h);
bool shader_vs_has_func(uint32_t h);
uint16_t shader_vs_pos_input_mask(uint32_t h);
bool shader_vs_get_fast_mat4(uint32_t h, uint32_t *out_stream, uint32_t *out_offset, int *out_type, uint32_t *out_cbase);
void shader_init_cache(void);
void shader_shutdown(void);
D3D12_GPU_DESCRIPTOR_HANDLE dx_get_sampler_for_stage(int stage);

void dx_draw_primitive(uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count);
void dx_draw_indexed_primitive(uint32_t prim_type, uint32_t min_idx, uint32_t num_verts, uint32_t start_idx, uint32_t prim_count);
void dx_draw_primitive_up(uint32_t prim_type, uint32_t prim_count, uint32_t data_va, uint32_t stride);
void dx_draw_indexed_primitive_up(uint32_t prim_type, uint32_t min_idx, uint32_t num_verts, uint32_t prim_count,
                                  uint32_t idx_va, uint32_t idx_fmt, uint32_t vtx_va, uint32_t stride);
bool dx_is_scene_3d_eligible(void);
bool dx_mvec_pass_enabled(void);
bool dx_jitter_enabled(void);
void dx_temporal_reset_history(void);
void dx_temporal_update_camera_if_needed(uint32_t rt_w, uint32_t rt_h);
void dx_temporal_end_frame(void);

ID3D12PipelineState *shader_bind_and_get_pso(
    int rhw,
    uint32_t vs_handle,
    const int *present,
    const D3D12_INPUT_ELEMENT_DESC *elems,
    uint32_t num_elems,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topo_type,
    DXGI_FORMAT rtv_fmt,
    DXGI_FORMAT dsv_fmt,
    bool mvec_bound,
    const DrawMotionInfo *mv_info,
    D3D12_GPU_VIRTUAL_ADDRESS *out_cbv_va);
