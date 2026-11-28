#include "d3d12_backend.h"
#include "d3d12_upscaler.h"
#include "d3d12_raytracing.h"
#include "d3d12_aa.h"
#include "../game/definitive_edition.h"
#include "../game/definitive_ui.h"

#include <SDL3/SDL.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_dx12.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

void sh3_link_d3d12(void) {}
void rt_set_imgui_sdl_ready(bool ready);

Dx12Core g_dx;
D3d8Dev *g_dev = nullptr;
static uint32_t g_d3d8_obj = 0;

static bool g_rtv_used[512] = {};
static bool g_dsv_used[128] = {};
static bool g_srv_cpu_used[8192] = {};
static bool g_imgui_srv_used[64] = {};
static ImFont *g_ui_serif_font = nullptr;
static ImFont *g_ui_sans_font = nullptr;

ImFont *d3d12_get_serif_font(void) {
    return g_ui_serif_font ? g_ui_serif_font : ImGui::GetFont();
}

ImFont *d3d12_get_sans_font(void) {
    return g_ui_sans_font ? g_ui_sans_font : ImGui::GetFont();
}

uint64_t d3d12_get_pause_logo_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.pause_logo_w;
    if (out_h) *out_h = g_dx.pause_logo_h;
    return g_dx.pause_logo_tex ? static_cast<uint64_t>(g_dx.pause_logo_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_title_bg_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.title_bg_w;
    if (out_h) *out_h = g_dx.title_bg_h;
    return g_dx.title_bg_tex ? static_cast<uint64_t>(g_dx.title_bg_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_options_bg_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.options_bg_w;
    if (out_h) *out_h = g_dx.options_bg_h;
    return g_dx.options_bg_tex ? static_cast<uint64_t>(g_dx.options_bg_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_save_bg_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.save_bg_w;
    if (out_h) *out_h = g_dx.save_bg_h;
    return g_dx.save_bg_tex ? static_cast<uint64_t>(g_dx.save_bg_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_save_portrait_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.save_portrait_w;
    if (out_h) *out_h = g_dx.save_portrait_h;
    return g_dx.save_portrait_tex ? static_cast<uint64_t>(g_dx.save_portrait_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_xbox_ctrl_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.xbox_ctrl_w;
    if (out_h) *out_h = g_dx.xbox_ctrl_h;
    return g_dx.xbox_ctrl_tex ? static_cast<uint64_t>(g_dx.xbox_ctrl_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_ps_ctrl_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.ps_ctrl_w;
    if (out_h) *out_h = g_dx.ps_ctrl_h;
    return g_dx.ps_ctrl_tex ? static_cast<uint64_t>(g_dx.ps_ctrl_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_boot_konami_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.boot_konami_w;
    if (out_h) *out_h = g_dx.boot_konami_h;
    return g_dx.boot_konami_tex ? static_cast<uint64_t>(g_dx.boot_konami_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_boot_kcet_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.boot_kcet_w;
    if (out_h) *out_h = g_dx.boot_kcet_h;
    return g_dx.boot_kcet_tex ? static_cast<uint64_t>(g_dx.boot_kcet_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_boot_definitive_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.boot_definitive_w;
    if (out_h) *out_h = g_dx.boot_definitive_h;
    return g_dx.boot_definitive_tex ? static_cast<uint64_t>(g_dx.boot_definitive_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_warning_bg_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.warning_bg_w;
    if (out_h) *out_h = g_dx.warning_bg_h;
    return g_dx.warning_bg_tex ? static_cast<uint64_t>(g_dx.warning_bg_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_pause_glow_tex(void) {
    return g_dx.pause_glow_tex ? static_cast<uint64_t>(g_dx.pause_glow_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_inv_portrait_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.inv_portrait_w;
    if (out_h) *out_h = g_dx.inv_portrait_h;
    return (g_dx.inv_portrait_rt && g_dx.inv_portrait_valid)
         ? static_cast<uint64_t>(g_dx.inv_portrait_srv_gpu.ptr) : 0ull;
}

uint64_t d3d12_get_world_preview_tex(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_dx.world_snap_w;
    if (out_h) *out_h = g_dx.world_snap_h;
    return (g_dx.world_snap_rt && g_dx.world_snap_valid && g_dx.world_snap_imgui_alloc)
         ? static_cast<uint64_t>(g_dx.world_snap_imgui_gpu.ptr) : 0ull;
}

bool d3d12_get_vram_usage_gb(float *out_used_gb, float *out_budget_gb) {
    static Uint64 last_q_ms = 0u;
    static float cached_used = 0.0f;
    static float cached_budget = 0.0f;
    static bool cached_ok = false;
    Uint64 now_ms = SDL_GetTicks();
    if (!cached_ok || now_ms >= last_q_ms + 250u) {
        last_q_ms = now_ms;
        if (g_dx.adapter) {
            ComPtr<IDXGIAdapter3> a3;
            if (SUCCEEDED(g_dx.adapter.As(&a3)) && a3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
                if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi)) && vmi.Budget > 0u) {
                    const double kGiB = 1024.0 * 1024.0 * 1024.0;
                    cached_used = static_cast<float>(static_cast<double>(vmi.CurrentUsage) / kGiB);
                    cached_budget = static_cast<float>(static_cast<double>(vmi.Budget) / kGiB);
                    cached_ok = true;
                }
            }
            if (!cached_ok) {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(g_dx.adapter->GetDesc1(&desc)) && desc.DedicatedVideoMemory > 0u) {
                    const double kGiB = 1024.0 * 1024.0 * 1024.0;
                    cached_budget = static_cast<float>(static_cast<double>(desc.DedicatedVideoMemory) / kGiB);
                    cached_used = std::min(cached_budget * 0.25f, 0.85f);
                    cached_ok = true;
                }
            }
        }
    }
    if (!cached_ok) return false;
    if (out_used_gb) *out_used_gb = cached_used;
    if (out_budget_gb) *out_budget_gb = cached_budget;
    return true;
}

bool d3d12_in_portrait_render(void) {
    return g_dx.in_portrait_render;
}

int dx_alloc_rtv_slot(void) {
    for (int i = static_cast<int>(DX12_FRAMES); i < 512; i++) {
        if (!g_rtv_used[i]) { g_rtv_used[i] = true; return i; }
    }
    rt_fatal("DX12 RTV descriptor heap exhausted");
}
void dx_free_rtv_slot(int slot) { if (slot >= static_cast<int>(DX12_FRAMES) && slot < 512) g_rtv_used[slot] = false; }

int dx_alloc_dsv_slot(void) {
    for (int i = 0; i < 128; i++) {
        if (!g_dsv_used[i]) { g_dsv_used[i] = true; return i; }
    }
    rt_fatal("DX12 DSV descriptor heap exhausted");
}
void dx_free_dsv_slot(int slot) { if (slot >= 0 && slot < 128) g_dsv_used[slot] = false; }

int dx_alloc_srv_cpu_slot(void) {
    for (int i = 0; i < 8192; i++) {
        if (!g_srv_cpu_used[i]) { g_srv_cpu_used[i] = true; return i; }
    }
    rt_fatal("DX12 CPU SRV descriptor heap exhausted");
}
void dx_free_srv_cpu_slot(int slot) { if (slot >= 0 && slot < 8192) g_srv_cpu_used[slot] = false; }

D3D12_CPU_DESCRIPTOR_HANDLE dx_rtv_cpu(int slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_dx.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * g_dx.rtv_inc;
    return h;
}
D3D12_CPU_DESCRIPTOR_HANDLE dx_dsv_cpu(int slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_dx.dsv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * g_dx.dsv_inc;
    return h;
}
D3D12_CPU_DESCRIPTOR_HANDLE dx_srv_cpu(int slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_dx.srv_cpu_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * g_dx.srv_inc;
    return h;
}
D3D12_CPU_DESCRIPTOR_HANDLE dx_srv_gpu_cpu(uint32_t slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_dx.srv_gpu_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * g_dx.srv_inc;
    return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE dx_srv_gpu_gpu(uint32_t slot) {
    D3D12_GPU_DESCRIPTOR_HANDLE h = g_dx.srv_gpu_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(slot) * g_dx.srv_inc;
    return h;
}

static constexpr uint32_t SRV_FRAME_BASE = 128u;
static constexpr uint32_t SRV_PER_FRAME = 20000u;

uint32_t dx_alloc_frame_srv_block(uint32_t count) {
    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    if (fc.srv_cursor + count > SRV_PER_FRAME) {
        dx_flush_and_reopen_cmd();
        fc.srv_cursor = 0;
    }
    uint32_t base = SRV_FRAME_BASE + g_dx.frame_idx * SRV_PER_FRAME + fc.srv_cursor;
    fc.srv_cursor += count;
    return base;
}

static void imgui_srv_alloc(ImGui_ImplDX12_InitInfo *, D3D12_CPU_DESCRIPTOR_HANDLE *out_cpu, D3D12_GPU_DESCRIPTOR_HANDLE *out_gpu) {
    for (uint32_t i = 0; i < 64; i++) {
        if (!g_imgui_srv_used[i]) {
            g_imgui_srv_used[i] = true;
            *out_cpu = dx_srv_gpu_cpu(i);
            *out_gpu = dx_srv_gpu_gpu(i);
            return;
        }
    }
    rt_fatal("ImGui DX12 SRV descriptor slots exhausted");
}
static void imgui_srv_free(ImGui_ImplDX12_InitInfo *, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
    SIZE_T base = g_dx.srv_gpu_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (cpu.ptr >= base) {
        uint32_t idx = static_cast<uint32_t>((cpu.ptr - base) / g_dx.srv_inc);
        if (idx < 64) g_imgui_srv_used[idx] = false;
    }
}

static void create_upload_ring(DxUploadRing &ring, uint32_t bytes) {
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &ring.alloc, IID_PPV_ARGS(&ring.buf));
    if (FAILED(hr)) rt_fatal("DX12 upload ring alloc failed (%u bytes, hr=0x%08X)", bytes, static_cast<unsigned>(hr));
    D3D12_RANGE no_read{0, 0};
    hr = ring.buf->Map(0, &no_read, reinterpret_cast<void **>(&ring.cpu_base));
    if (FAILED(hr)) rt_fatal("DX12 upload ring Map failed (hr=0x%08X)", static_cast<unsigned>(hr));
    ring.gpu_base = ring.buf->GetGPUVirtualAddress();
    ring.capacity = bytes;
    ring.head = 0;
}

static void drain_completed_deferred(bool force_all = false) {
    if (g_dx.deferred_releases.empty()) return;
    uint64_t done = (force_all || !g_dx.fence) ? UINT64_MAX : g_dx.fence->GetCompletedValue();
    size_t keep = 0;
    for (size_t i = 0; i < g_dx.deferred_releases.size(); i++) {
        DeferredRelease &d = g_dx.deferred_releases[i];
        if (force_all || d.fence_val <= done) {
            if (d.res) d.res->Release();
            if (d.alloc) d.alloc->Release();
            if (d.rtv_slot >= 0) dx_free_rtv_slot(d.rtv_slot);
            if (d.dsv_slot >= 0) dx_free_dsv_slot(d.dsv_slot);
            if (d.srv_cpu_slot >= 0) dx_free_srv_cpu_slot(d.srv_cpu_slot);
        } else {
            if (keep != i) g_dx.deferred_releases[keep] = d;
            keep++;
        }
    }
    g_dx.deferred_releases.resize(keep);
}

void dx_defer_release(const DeferredRelease &dr) {
    if (!g_dx.initialized) return;
    DeferredRelease item = dr;
    if (g_dx.in_frame) {
        item.fence_val = g_dx.next_fence;
    } else {
        item.fence_val = (g_dx.next_fence > 1u) ? (g_dx.next_fence - 1u) : 0u;
    }
    g_dx.deferred_releases.push_back(item);
}

void dx_transition(ID3D12Resource *res, D3D12_RESOURCE_STATES *cur_state, D3D12_RESOURCE_STATES target) {
    if (!res || !cur_state || *cur_state == target) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = *cur_state;
    b.Transition.StateAfter = target;
    g_dx.cmd->ResourceBarrier(1, &b);
    *cur_state = target;
}

static void wait_for_fence(uint64_t val) {
    if (val == 0 || g_dx.fence->GetCompletedValue() >= val) return;
    g_dx.fence->SetEventOnCompletion(val, g_dx.fence_event);
    WaitForSingleObject(g_dx.fence_event, INFINITE);
}

void dx_flush_gpu(void) {
    if (!g_dx.initialized) return;
    uint64_t fv = g_dx.next_fence++;
    HRESULT hr = g_dx.queue->Signal(g_dx.fence.Get(), fv);
    if (FAILED(hr)) {
        rt_log("DX12 queue->Signal failed hr=0x%08X removed=0x%08X", static_cast<unsigned>(hr),
               static_cast<unsigned>(g_dx.device->GetDeviceRemovedReason()));
    }
    wait_for_fence(fv);
    HRESULT drr = g_dx.device->GetDeviceRemovedReason();
    if (FAILED(drr)) {
        rt_fatal("DX12 GPU Device Removed detected after flush (reason=0x%08X, frame=%d)", static_cast<unsigned>(drr), rt_frame);
    }
    drain_completed_deferred(false);
}

static void bind_frame_heaps(void) {
    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);
    g_dx.cmd->SetGraphicsRootSignature(g_dx.game_rs.Get());
}

void dx_begin_frame_if_needed(void) {
    if (g_dx.in_frame) return;
    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    wait_for_fence(fc.fence_value);
    drain_completed_deferred(false);
    fc.cmd_alloc->Reset();
    fc.geo_ring.reset();
    fc.cbv_ring.reset();
    fc.srv_cursor = 0;
    g_dx.cmd->Reset(fc.cmd_alloc.Get(), nullptr);
    bind_frame_heaps();
    g_dx.in_frame = true;
    g_dx.rt_dirty = true;
    g_dx.bound_rt = nullptr;
    g_dx.bound_ds = nullptr;
    g_dx.mvec_rt_bound = false;
    if (g_dx.initialized) {
        dx_upscaler_begin_frame();
        dx_rt_begin_frame();
        dx_aa_begin_frame();
    }
}

void dx_flush_and_reopen_cmd(void) {
    if (!g_dx.in_frame) return;
    HRESULT hr = g_dx.cmd->Close();
    if (FAILED(hr)) rt_fatal("DX12 cmd->Close failed during mid-frame flush (hr=0x%08X)", static_cast<unsigned>(hr));
    ID3D12CommandList *lists[1] = {g_dx.cmd.Get()};
    g_dx.queue->ExecuteCommandLists(1, lists);
    dx_flush_gpu();
    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    fc.cmd_alloc->Reset();
    fc.geo_ring.reset();
    fc.cbv_ring.reset();
    fc.srv_cursor = 0;
    g_dx.cmd->Reset(fc.cmd_alloc.Get(), nullptr);
    bind_frame_heaps();
    g_dx.rt_dirty = true;
}

void dx_prepare_rt_resize(uint32_t *out_prev_rt, uint32_t *out_prev_ds, uint32_t *out_prev_flag) {
    uint32_t prev_rt = g_dev ? g_dev->rt : 0u;
    uint32_t prev_ds = g_dev ? g_dev->ds : 0u;
    uint32_t prev_flag = MEM32(0x0072BFD8u);
    if (out_prev_rt) *out_prev_rt = prev_rt;
    if (out_prev_ds) *out_prev_ds = prev_ds;
    if (out_prev_flag) *out_prev_flag = prev_flag;

    if (!g_dx.initialized) return;

    if (g_dx.in_frame) dx_flush_and_reopen_cmd();
    else dx_flush_gpu();
    drain_completed_deferred(true);

    if (g_dx.spare_ds) {
        g_dx.spare_ds->Release();
        g_dx.spare_ds = nullptr;
    }
    if (g_dx.spare_ds_alloc) {
        g_dx.spare_ds_alloc->Release();
        g_dx.spare_ds_alloc = nullptr;
    }
    if (g_dx.spare_ds_dsv >= 0) {
        dx_free_dsv_slot(g_dx.spare_ds_dsv);
        g_dx.spare_ds_dsv = -1;
    }
    if (g_dx.spare_ds_srv >= 0) {
        dx_free_srv_cpu_slot(g_dx.spare_ds_srv);
        g_dx.spare_ds_srv = -1;
    }
    g_dx.spare_ds_w = 0;
    g_dx.spare_ds_h = 0;
    g_dx.using_spare_ds = false;
    g_dx.scene_color_res = nullptr;
    g_dx.scene_color_serial = 0;
    g_dx.scene_depth_res = nullptr;
    g_dx.scene_depth_is_spare = false;
    g_dx.scene_depth_serial = 0;
    g_dx.mvec_rt_bound = false;
    g_dx.mvec_has_frame_data = false;
    dx_temporal_reset_history();
    dx_upscaler_on_rt_resize();
    dx_rt_on_rt_resize();
    dx_aa_on_rt_resize();
    g_dx.bound_rt = nullptr;
    g_dx.bound_ds = nullptr;
    g_dx.rt_dirty = true;

    if (g_dev) {
        if (prev_rt && prev_rt == g_dev->backbuffer) res_addref(prev_rt);
        if (prev_ds && prev_ds == g_dev->autodepth) res_addref(prev_ds);

        uint32_t rt_tex[3] = {MEM32(0x0072BFC0u), MEM32(0x0072BFC4u), MEM32(0x0072BFC8u)};
        for (uint32_t s = 0; s < MAX_STAGES; s++) {
            uint32_t bound = g_dev->tex[s];
            if (!bound) continue;
            if (bound == rt_tex[0] || bound == rt_tex[1] || bound == rt_tex[2]) {
                res_release(bound);
                g_dev->tex[s] = 0u;
            }
        }
    }
}

void dx_finish_rt_resize(uint32_t prev_rt, uint32_t prev_ds, uint32_t prev_flag) {
    if (g_dev) {
        if (prev_flag == 0u && g_dev->backbuffer) {
            res_addref(g_dev->backbuffer);
            if (g_dev->rt) res_release(g_dev->rt);
            g_dev->rt = g_dev->backbuffer;

            if (g_dev->autodepth) res_addref(g_dev->autodepth);
            if (g_dev->ds) res_release(g_dev->ds);
            g_dev->ds = g_dev->autodepth;

            MEM32(0x0072BFD8u) = 0u;
            g_dev->vp_x = 0.0f;
            g_dev->vp_y = 0.0f;
            g_dev->vp_w = static_cast<float>(g_dev->bb_w ? g_dev->bb_w : rt_res_w);
            g_dev->vp_h = static_cast<float>(g_dev->bb_h ? g_dev->bb_h : rt_res_h);
        }
        if (prev_rt && prev_rt == g_dev->backbuffer) res_release(prev_rt);
        if (prev_ds && prev_ds == g_dev->autodepth) res_release(prev_ds);
    }
    g_dx.bound_rt = nullptr;
    g_dx.bound_ds = nullptr;
    g_dx.rt_dirty = true;
    if (g_dx.initialized) {
        drain_completed_deferred(false);
    }
}

static void create_swapchain_rtvs(void) {
    for (uint32_t i = 0; i < DX12_FRAMES; i++) {
        g_dx.sc_buffers[i].Reset();
        HRESULT hr = g_dx.swapchain->GetBuffer(i, IID_PPV_ARGS(&g_dx.sc_buffers[i]));
        if (FAILED(hr)) rt_fatal("SwapChain::GetBuffer(%u) failed (hr=0x%08X)", i, static_cast<unsigned>(hr));
        g_dx.sc_rtvs[i] = dx_rtv_cpu(static_cast<int>(i));
        g_dx.device->CreateRenderTargetView(g_dx.sc_buffers[i].Get(), nullptr, g_dx.sc_rtvs[i]);
    }
    g_sh3_config.stats.swapchain_w = g_dx.sc_w;
    g_sh3_config.stats.swapchain_h = g_dx.sc_h;
}

void dx_rebuild_swapchain_rtvs(void) {
    create_swapchain_rtvs();
}

static void resize_swapchain(uint32_t new_w, uint32_t new_h) {
    if (new_w == 0 || new_h == 0 || (new_w == g_dx.sc_w && new_h == g_dx.sc_h)) return;
    dx_flush_gpu();
    dx_upscaler_pre_resize();
    for (uint32_t i = 0; i < DX12_FRAMES; i++) g_dx.sc_buffers[i].Reset();
    UINT flags = g_dx.tearing_supported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    HRESULT hr = g_dx.swapchain->ResizeBuffers(DX12_FRAMES, new_w, new_h, DXGI_FORMAT_R8G8B8A8_UNORM, flags);
    if (FAILED(hr)) {
        rt_log("DX12 ResizeBuffers(%ux%u) failed (hr=0x%08X)", new_w, new_h, static_cast<unsigned>(hr));
        return;
    }
    g_dx.sc_w = new_w;
    g_dx.sc_h = new_h;
    g_dx.frame_idx = g_dx.swapchain->GetCurrentBackBufferIndex();
    create_swapchain_rtvs();
    dx_upscaler_post_resize(new_w, new_h);
    dx_aa_on_sc_resize();
}

static void create_root_signatures_and_blit_pso(void) {
    D3D12_DESCRIPTOR_RANGE srv2d_range{};
    srv2d_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv2d_range.NumDescriptors = 8;
    srv2d_range.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE srvcube_range{};
    srvcube_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvcube_range.NumDescriptors = 8;
    srvcube_range.BaseShaderRegister = 8;

    D3D12_DESCRIPTOR_RANGE samp_ranges[8] = {};
    for (int i = 0; i < 8; i++) {
        samp_ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        samp_ranges[i].NumDescriptors = 1;
        samp_ranges[i].BaseShaderRegister = static_cast<UINT>(i);
    }

    D3D12_ROOT_PARAMETER params[11] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv2d_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &srvcube_range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    for (int i = 0; i < 8; i++) {
        params[3 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[3 + i].DescriptorTable.pDescriptorRanges = &samp_ranges[i];
        params[3 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 11;
    rsd.pParameters = params;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> sig, err;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) rt_fatal("Serialize game root sig failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    hr = g_dx.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_dx.game_rs));
    if (FAILED(hr)) rt_fatal("CreateRootSignature(game) failed (hr=0x%08X)", static_cast<unsigned>(hr));

    D3D12_DESCRIPTOR_RANGE blit_srv{};
    blit_srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    blit_srv.NumDescriptors = 1;
    blit_srv.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER blit_params[2] = {};
    blit_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    blit_params[0].DescriptorTable.NumDescriptorRanges = 1;
    blit_params[0].DescriptorTable.pDescriptorRanges = &blit_srv;
    blit_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    blit_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    blit_params[1].Constants.ShaderRegister = 0;
    blit_params[1].Constants.RegisterSpace = 0;
    blit_params[1].Constants.Num32BitValues = 12;
    blit_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC blit_samp{};
    blit_samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    blit_samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    blit_samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    blit_samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    blit_samp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    blit_samp.MaxLOD = D3D12_FLOAT32_MAX;
    blit_samp.ShaderRegister = 0;
    blit_samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC blit_rsd{};
    blit_rsd.NumParameters = 2;
    blit_rsd.pParameters = blit_params;
    blit_rsd.NumStaticSamplers = 1;
    blit_rsd.pStaticSamplers = &blit_samp;

    sig.Reset(); err.Reset();
    hr = D3D12SerializeRootSignature(&blit_rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) rt_fatal("Serialize blit root sig failed");
    hr = g_dx.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_dx.blit_rs));
    if (FAILED(hr)) rt_fatal("CreateRootSignature(blit) failed");

    static const char *kBlitHlsl = R"(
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
cbuffer BlitParams : register(b0) {
    float4 p0;
    float4 p1;
    float4 p2;
};
float4 ps_main(VSOut inp) : SV_Target {
    float3 col = gTex.Sample(gSamp, inp.uv).rgb;
    float gamma = max(p2.x, 0.25);
    if (p0.x < 0.5) {
        if (abs(gamma - 1.0) > 0.001) {
            col = pow(max(col, 0.0), 1.0 / gamma);
        }
        return float4(saturate(col), 1.0);
    }
    if (p1.x > 0.001) {
        float2 px = p1.zw;
        float3 n = gTex.Sample(gSamp, inp.uv + float2(0.0, -px.y)).rgb;
        float3 s = gTex.Sample(gSamp, inp.uv + float2(0.0,  px.y)).rgb;
        float3 e = gTex.Sample(gSamp, inp.uv + float2( px.x, 0.0)).rgb;
        float3 w = gTex.Sample(gSamp, inp.uv + float2(-px.x, 0.0)).rgb;
        float3 mn = min(col, min(min(n, s), min(e, w)));
        float3 mx = max(col, max(max(n, s), max(e, w)));
        float3 avg = 0.25 * (n + s + e + w);
        float3 detail = col - avg;
        col = clamp(col + detail * (p1.x * 1.4), mn * 0.92, min(mx * 1.08, 1.0));
    }
    col *= p0.y;
    col = saturate((col - 0.5) * p0.z + 0.5);
    float luma = dot(col, float3(0.2126, 0.7152, 0.0722));
    col = saturate(lerp(float3(luma, luma, luma), col, p0.w));
    if (p1.y > 0.001) {
        float2 d = inp.uv * 2.0 - 1.0;
        float v = saturate(1.0 - dot(d, d) * p1.y * 0.48);
        col *= lerp(1.0, v * v, 0.75);
    }
    if (abs(gamma - 1.0) > 0.001) {
        col = pow(max(col, 0.0), 1.0 / gamma);
    }
    return float4(saturate(col), 1.0);
}
)";
    ComPtr<ID3DBlob> vs, ps;
    hr = D3DCompile(kBlitHlsl, strlen(kBlitHlsl), "blit.hlsl", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs, &err);
    if (FAILED(hr)) rt_fatal("Blit VS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    hr = D3DCompile(kBlitHlsl, strlen(kBlitHlsl), "blit.hlsl", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &ps, &err);
    if (FAILED(hr)) rt_fatal("Blit PS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = g_dx.blit_rs.Get();
    pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso.SampleDesc.Count = 1;

    hr = g_dx.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&g_dx.blit_pso));
    if (FAILED(hr)) rt_fatal("CreateGraphicsPipelineState(blit) failed (hr=0x%08X)", static_cast<unsigned>(hr));

    static const char *kPauseBlurHlsl = R"(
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
cbuffer PauseParams : register(b0) {
    float4 p0;
    float4 p1;
};
float4 ps_main(VSOut inp) : SV_Target {
    static const float w[7] = { 0.130, 0.124, 0.107, 0.084, 0.060, 0.039, 0.021 };
    float2 step_uv = p0.xy;
    float3 col = gTex.Sample(gSamp, inp.uv).rgb * w[0];
    [unroll]
    for (int i = 1; i <= 6; i++) {
        float2 off = step_uv * (float)i;
        col += gTex.Sample(gSamp, inp.uv + off).rgb * w[i];
        col += gTex.Sample(gSamp, inp.uv - off).rgb * w[i];
    }
    if (p0.w < 0.5) {
        if (p1.x > 0.5) {
            col *= p1.y;
            col = saturate((col - 0.5) * p1.z + 0.5);
            float lm = dot(col, float3(0.2126, 0.7152, 0.0722));
            col = saturate(lerp(float3(lm, lm, lm), col, p1.w));
        }
        return float4(saturate(col), 1.0);
    }
    float fx = saturate(p0.z);
    float2 d = inp.uv * 2.0 - 1.0;
    float r2 = dot(d, d);
    if (p1.x > 0.001) {
        float bv = saturate(1.0 - r2 * p1.x * 0.48);
        col *= lerp(1.0, bv * bv, 0.75 * (1.0 - fx));
    }
    float luma = dot(col, float3(0.2126, 0.7152, 0.0722));
    float3 desat = lerp(col, float3(luma, luma, luma), 0.50 * fx);
    float3 rust = float3(0.55, 0.24, 0.14);
    float3 tinted = desat * lerp(float3(1.0, 1.0, 1.0), rust * 2.20, 0.80 * fx)
                  + rust * (0.042 * fx) * (1.0 - luma * 0.45);
    tinted *= lerp(1.0, 0.80, fx);
    float pv = saturate(1.0 - r2 * 0.52);
    pv = pv * pv;
    tinted *= lerp(1.0, lerp(0.20, 1.0, pv), fx);
    float gamma = (p1.y > 0.25) ? p1.y : 1.0;
    if (abs(gamma - 1.0) > 0.001) {
        tinted = pow(max(tinted, 0.0), 1.0 / gamma);
    }
    return float4(saturate(tinted), 1.0);
}
)";
    ComPtr<ID3DBlob> pvs, pps;
    err.Reset();
    hr = D3DCompile(kPauseBlurHlsl, strlen(kPauseBlurHlsl), "pause_blur.hlsl", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &pvs, &err);
    if (FAILED(hr)) rt_fatal("Pause blur VS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    err.Reset();
    hr = D3DCompile(kPauseBlurHlsl, strlen(kPauseBlurHlsl), "pause_blur.hlsl", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &pps, &err);
    if (FAILED(hr)) rt_fatal("Pause blur PS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    pso.VS = {pvs->GetBufferPointer(), pvs->GetBufferSize()};
    pso.PS = {pps->GetBufferPointer(), pps->GetBufferSize()};
    hr = g_dx.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&g_dx.pause_blur_pso));
    if (FAILED(hr)) rt_fatal("CreateGraphicsPipelineState(pause_blur) failed (hr=0x%08X)", static_cast<unsigned>(hr));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_bgra = pso;
    pso_bgra.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    hr = g_dx.device->CreateGraphicsPipelineState(&pso_bgra, IID_PPV_ARGS(&g_dx.pause_blur_bgra_pso));
    if (FAILED(hr)) rt_fatal("CreateGraphicsPipelineState(pause_blur_bgra) failed (hr=0x%08X)", static_cast<unsigned>(hr));

    static const char *kInvPortraitHlsl = R"(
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
cbuffer PortraitParams : register(b0) {
    float4 p0;
    float4 p1;
};
float hash21(float2 p) {
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}
float vnoise(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + float2(1.0, 0.0));
    float c = hash21(i + float2(0.0, 1.0));
    float d = hash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}
float fbm(float2 p) {
    float v = 0.0;
    float amp = 0.5;
    for (int k = 0; k < 4; k++) {
        v += amp * vnoise(p);
        p = p * 2.03 + float2(17.1, 31.7);
        amp *= 0.5;
    }
    return v;
}
float ecg_shape(float u) {
    float p =  0.10 * exp(-pow((u - 0.18) / 0.042, 2.0));
    float q = -0.11 * exp(-pow((u - 0.30) / 0.015, 2.0));
    float r =  0.94 * exp(-pow((u - 0.345) / 0.014, 2.0));
    float s = -0.28 * exp(-pow((u - 0.39) / 0.017, 2.0));
    float tw = 0.22 * exp(-pow((u - 0.56) / 0.060, 2.0));
    return p + q + r + s + tw;
}
float4 ps_main(VSOut inp) : SV_Target {
    float hp = saturate(p0.x);
    float t  = p0.y;
    float2 uv = inp.uv;

    float3 c_fine = float3(0.24, 0.78, 1.00);
    float3 c_mild = float3(0.76, 0.94, 0.26);
    float3 c_caut = float3(1.00, 0.54, 0.15);
    float3 c_dang = float3(1.00, 0.16, 0.14);

    float3 ecg_col;
    if (hp >= 0.72) {
        float k = saturate((hp - 0.72) / 0.28);
        ecg_col = lerp(c_mild, c_fine, smoothstep(0.0, 1.0, k));
    } else if (hp >= 0.46) {
        float k = saturate((hp - 0.46) / 0.26);
        ecg_col = lerp(c_caut, c_mild, smoothstep(0.0, 1.0, k));
    } else if (hp >= 0.22) {
        float k = saturate((hp - 0.22) / 0.24);
        ecg_col = lerp(c_dang, c_caut, smoothstep(0.0, 1.0, k));
    } else {
        ecg_col = c_dang;
    }

    float2 px = p1.xy;
    float4 s0 = gTex.Sample(gSamp, uv);
    float4 s1 = gTex.Sample(gSamp, uv + float2( px.x,  0.0));
    float4 s2 = gTex.Sample(gSamp, uv + float2(-px.x,  0.0));
    float4 s3 = gTex.Sample(gSamp, uv + float2( 0.0,  px.y));
    float4 s4 = gTex.Sample(gSamp, uv + float2( 0.0, -px.y));
    float4 raw = s0 * 0.64 + (s1 + s2 + s3 + s4) * 0.09;

    float maxc = max(raw.r, max(raw.g, raw.b));
    float mask = saturate(max(raw.a, smoothstep(0.008, 0.025, maxc))) * p0.z;

    float3 face_rgb = float3(0.0, 0.0, 0.0);
    float face_a = 0.0;
    if (mask > 0.001) {
        face_rgb = saturate(raw.rgb / max(mask, 0.25));
        face_rgb = saturate(pow(max(face_rgb, 0.0001), 0.92) * 1.08);
        float grain_t = floor(t * 24.0);
        float fine_grain = hash21(floor(uv * float2(320.0, 240.0)) + grain_t * 13.7);
        face_rgb = saturate(face_rgb + (fine_grain - 0.5) * 0.022);
        float shoulder_fade = smoothstep(0.84, 0.66, uv.y);
        float edge_guard = smoothstep(0.02, 0.10, uv.x) * smoothstep(0.02, 0.10, 1.0 - uv.x)
                         * smoothstep(0.01, 0.06, uv.y);
        face_a = saturate(mask * shoulder_fade * edge_guard);
    }

    float x_norm = (uv.x - 0.06) / 0.88;
    float x_fade = smoothstep(0.05, 0.17, uv.x) * smoothstep(0.05, 0.17, 1.0 - uv.x);
    float ecg_a = 0.0;
    float3 ecg_rgb = ecg_col;
    if (x_fade > 0.001 && uv.y > 0.70) {
        float beats_across = lerp(2.15, 1.35, hp);
        float sweep_hz = lerp(1.05, 0.48, hp);
        float scan = frac(t * sweep_hz);
        float lag = frac(scan - saturate(x_norm));
        float trail = lerp(0.16, 1.0, pow(1.0 - lag, 1.65));
        float blank_gap = smoothstep(0.0, 0.035, 1.0 - lag);
        trail *= blank_gap;

        float u_phase = frac(x_norm * beats_across);
        float du_step = 0.0035;
        float u_next  = frac((x_norm + du_step) * beats_across);
        float amp_y = lerp(0.092, 0.078, hp);
        float base_y = 0.878;
        float y0 = base_y - ecg_shape(u_phase) * amp_y;
        float y1 = base_y - ecg_shape(u_next)  * amp_y;
        float slope = (y1 - y0) / (du_step * 0.88);
        float d_perp = abs(uv.y - y0) / sqrt(1.0 + slope * slope);

        float core = exp(-pow(d_perp / 0.0046, 2.0));
        float glow = exp(-pow(d_perp / 0.0175, 2.0)) * 0.62;
        float head_dist = length(float2((saturate(x_norm) - scan) * 0.88, uv.y - y0));
        float head_dot = exp(-pow(head_dist / 0.016, 2.0)) * 0.95;

        float trace_i = (core * 1.10 + glow) * trail + head_dot;
        ecg_a = saturate(trace_i * x_fade);
        float hot = saturate(core * 0.65 * trail + head_dot * 0.85);
        ecg_rgb = lerp(ecg_col * 1.15, float3(0.96, 0.99, 1.00), hot);
    }

    float out_a = ecg_a + face_a * (1.0 - ecg_a);
    float3 out_premul = ecg_rgb * ecg_a + face_rgb * face_a * (1.0 - ecg_a);
    float3 out_rgb = (out_a > 0.0005) ? saturate(out_premul / out_a) : float3(0.0, 0.0, 0.0);
    return float4(out_rgb, saturate(out_a));
}
)";
    ComPtr<ID3DBlob> ipvs, ipps;
    err.Reset();
    hr = D3DCompile(kInvPortraitHlsl, strlen(kInvPortraitHlsl), "inv_portrait.hlsl", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &ipvs, &err);
    if (FAILED(hr)) rt_fatal("Inv portrait VS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    err.Reset();
    hr = D3DCompile(kInvPortraitHlsl, strlen(kInvPortraitHlsl), "inv_portrait.hlsl", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &ipps, &err);
    if (FAILED(hr)) rt_fatal("Inv portrait PS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC ipso = pso;
    ipso.VS = {ipvs->GetBufferPointer(), ipvs->GetBufferSize()};
    ipso.PS = {ipps->GetBufferPointer(), ipps->GetBufferSize()};
    ipso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    hr = g_dx.device->CreateGraphicsPipelineState(&ipso, IID_PPV_ARGS(&g_dx.inv_portrait_pso));
    if (FAILED(hr)) rt_fatal("CreateGraphicsPipelineState(inv_portrait) failed (hr=0x%08X)", static_cast<unsigned>(hr));

    D3D12_DESCRIPTOR_RANGE mv_srvs{};
    mv_srvs.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    mv_srvs.NumDescriptors = 3;
    mv_srvs.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER mv_params[2] = {};
    mv_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    mv_params[0].DescriptorTable.NumDescriptorRanges = 1;
    mv_params[0].DescriptorTable.pDescriptorRanges = &mv_srvs;
    mv_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    mv_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    mv_params[1].Constants.ShaderRegister = 0;
    mv_params[1].Constants.RegisterSpace = 0;
    mv_params[1].Constants.Num32BitValues = 8;
    mv_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC mv_samps[2] = {};
    mv_samps[0] = blit_samp;
    mv_samps[0].ShaderRegister = 0;
    mv_samps[1] = blit_samp;
    mv_samps[1].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    mv_samps[1].ShaderRegister = 1;

    D3D12_ROOT_SIGNATURE_DESC mv_rsd{};
    mv_rsd.NumParameters = 2;
    mv_rsd.pParameters = mv_params;
    mv_rsd.NumStaticSamplers = 2;
    mv_rsd.pStaticSamplers = mv_samps;

    sig.Reset(); err.Reset();
    hr = D3D12SerializeRootSignature(&mv_rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) rt_fatal("Serialize mvec_debug root sig failed");
    hr = g_dx.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_dx.mvec_debug_rs));
    if (FAILED(hr)) rt_fatal("CreateRootSignature(mvec_debug) failed");

    static const char *kMvecDebugHlsl = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
Texture2D gColor : register(t0);
Texture2D gMvec  : register(t1);
Texture2D gDepth : register(t2);
SamplerState gLin   : register(s0);
SamplerState gPoint : register(s1);
cbuffer MvecDbgParams : register(b0) {
    float4 p0;
    float4 p1;
};
float3 hsv_to_rgb(float h, float s, float v) {
    float3 k = float3(1.0, 2.0 / 3.0, 1.0 / 3.0);
    float3 p = abs(frac(h.xxx + k) * 6.0 - 3.0);
    return v * lerp(float3(1.0, 1.0, 1.0), saturate(p - 1.0), s);
}
float3 vis_wheel(float2 mv, float scale_px) {
    float mag = length(mv);
    if (mag < 1e-4) return float3(0.0, 0.0, 0.0);
    float hue = frac(atan2(mv.y, mv.x) / 6.2831853 + 1.0);
    float val = pow(saturate(mag / max(scale_px, 0.5)), 0.72);
    return hsv_to_rgb(hue, 0.92, val);
}
float4 ps_main(VSOut inp) : SV_Target {
    int mode = (int)(p0.x + 0.5);
    float scale_px = max(p0.y, 0.5);
    float zn = max(p0.z, 0.1);
    float zf = max(p0.w, zn + 1.0);
    float gamma = max(p1.x, 0.25);
    float3 col = gColor.Sample(gLin, inp.uv).rgb;
    if (abs(gamma - 1.0) > 0.001) col = pow(max(col, 0.0), 1.0 / gamma);

    if (mode == 1) {
        if (p1.z < 0.5) return float4(0.0, 0.0, 0.0, 1.0);
        float2 mv = gMvec.Sample(gPoint, inp.uv).xy;
        return float4(vis_wheel(mv, scale_px), 1.0);
    }
    if (mode == 2) {
        if (p1.z < 0.5) return float4(0.5, 0.5, 0.5, 1.0);
        float2 mv = gMvec.Sample(gPoint, inp.uv).xy;
        float2 rg = 0.5 + clamp(mv / scale_px, -0.5, 0.5);
        return float4(rg.x, rg.y, 0.5, 1.0);
    }
    if (mode == 3) {
        if (abs(inp.uv.x - 0.5) < 0.0015) return float4(0.95, 0.95, 0.95, 1.0);
        if (inp.uv.x < 0.5) return float4(saturate(col), 1.0);
        if (p1.z < 0.5) return float4(0.0, 0.0, 0.0, 1.0);
        float2 mv = gMvec.Sample(gPoint, inp.uv).xy;
        return float4(vis_wheel(mv, scale_px), 1.0);
    }
    if (mode == 4) {
        if (p1.w < 0.5) return float4(0.0, 0.0, 0.0, 1.0);
        float d = gDepth.Sample(gPoint, inp.uv).r;
        float lin_z = (zn * zf) / max(zf - d * (zf - zn), 1e-4);
        float vis = 1.0 - saturate(log2(1.0 + lin_z / zn) / log2(1.0 + zf / zn));
        return float4(vis, vis, vis, 1.0);
    }
    return float4(saturate(col), 1.0);
}
)";
    ComPtr<ID3DBlob> mvs, mps;
    err.Reset();
    hr = D3DCompile(kMvecDebugHlsl, strlen(kMvecDebugHlsl), "mvec_debug.hlsl", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &mvs, &err);
    if (FAILED(hr)) rt_fatal("Mvec debug VS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    err.Reset();
    hr = D3DCompile(kMvecDebugHlsl, strlen(kMvecDebugHlsl), "mvec_debug.hlsl", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &mps, &err);
    if (FAILED(hr)) rt_fatal("Mvec debug PS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC mvpso = pso;
    mvpso.pRootSignature = g_dx.mvec_debug_rs.Get();
    mvpso.VS = {mvs->GetBufferPointer(), mvs->GetBufferSize()};
    mvpso.PS = {mps->GetBufferPointer(), mps->GetBufferSize()};
    mvpso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    hr = g_dx.device->CreateGraphicsPipelineState(&mvpso, IID_PPV_ARGS(&g_dx.mvec_debug_pso));
    if (FAILED(hr)) rt_fatal("CreateGraphicsPipelineState(mvec_debug) failed (hr=0x%08X)", static_cast<unsigned>(hr));
}

static void ensure_mvec_rt(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (g_dx.mvec_rt && g_dx.mvec_rt_w == w && g_dx.mvec_rt_h == h) return;
    if (g_dx.mvec_rt) {
        DeferredRelease dr{};
        dr.res = g_dx.mvec_rt;
        dr.alloc = g_dx.mvec_rt_alloc;
        dr.rtv_slot = g_dx.mvec_rt_rtv;
        dr.srv_cpu_slot = g_dx.mvec_rt_srv;
        dx_defer_release(dr);
        g_dx.mvec_rt = nullptr;
        g_dx.mvec_rt_alloc = nullptr;
        g_dx.mvec_rt_rtv = -1;
        g_dx.mvec_rt_srv = -1;
        g_dx.mvec_rt_w = 0;
        g_dx.mvec_rt_h = 0;
        dx_temporal_reset_history();
    }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R16G16_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_R16G16_FLOAT;
    cv.Color[0] = cv.Color[1] = cv.Color[2] = cv.Color[3] = 0.0f;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                &cv, &g_dx.mvec_rt_alloc, IID_PPV_ARGS(&g_dx.mvec_rt));
    if (FAILED(hr)) {
        rt_log("Motion vector RT creation (%ux%u R16G16F) failed hr=0x%08X", w, h, static_cast<unsigned>(hr));
        return;
    }
    g_dx.mvec_rt_w = w;
    g_dx.mvec_rt_h = h;
    g_dx.mvec_rt_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_dx.mvec_rt_rtv = dx_alloc_rtv_slot();
    g_dx.device->CreateRenderTargetView(g_dx.mvec_rt, nullptr, dx_rtv_cpu(g_dx.mvec_rt_rtv));
    g_dx.mvec_rt_srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R16G16_FLOAT;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_dx.mvec_rt, &srvd, dx_srv_cpu(g_dx.mvec_rt_srv));
    g_dx.mvec_cleared_serial = 0;
}

static bool is_main_scene_rt(DxRes *rt, DxRes *ds) {
    if (!rt || !ds || g_dx.in_portrait_render) return false;
    if (g_xbox_mem_offset) {
        uint32_t s0 = MEM32(0x0072BFC0u);
        uint32_t s1 = MEM32(0x0072BFC4u);
        if (s0 != 0u || s1 != 0u) {
            if (MEM32(0x0072BFD8u) == 0u) return false;
            if (!dx_is_scene_3d_eligible()) return false;
            uint32_t idx = MEM32(0x0072BFBCu) & 1u;
            uint32_t scene_tex = MEM32(0x0072BFC0u + idx * 4u);
            DxRes *owner = rt->parent ? rt->parent : rt;
            return (scene_tex != 0u && owner->obj == scene_tex);
        }
    }
    return g_dev && (rt == res_of(g_dev->backbuffer)) && dx_is_scene_3d_eligible();
}

static void ensure_pause_rt(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (g_dx.pause_rt && g_dx.pause_rt_w == w && g_dx.pause_rt_h == h) return;
    if (g_dx.pause_rt) {
        DeferredRelease dr{};
        dr.res = g_dx.pause_rt;
        dr.alloc = g_dx.pause_rt_alloc;
        dr.rtv_slot = g_dx.pause_rt_rtv;
        dr.srv_cpu_slot = g_dx.pause_rt_srv;
        dx_defer_release(dr);
        g_dx.pause_rt = nullptr;
        g_dx.pause_rt_alloc = nullptr;
        g_dx.pause_rt_rtv = -1;
        g_dx.pause_rt_srv = -1;
    }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                nullptr, &g_dx.pause_rt_alloc, IID_PPV_ARGS(&g_dx.pause_rt));
    if (FAILED(hr)) {
        rt_log("Pause blur RT creation (%ux%u) failed hr=0x%08X", w, h, static_cast<unsigned>(hr));
        return;
    }
    g_dx.pause_rt_w = w;
    g_dx.pause_rt_h = h;
    g_dx.pause_rt_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g_dx.pause_rt_rtv = dx_alloc_rtv_slot();
    g_dx.device->CreateRenderTargetView(g_dx.pause_rt, nullptr, dx_rtv_cpu(g_dx.pause_rt_rtv));
    g_dx.pause_rt_srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_dx.pause_rt, &srvd, dx_srv_cpu(g_dx.pause_rt_srv));
}

static void ensure_world_snap_rt(uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
    if (w == 0 || h == 0 || fmt == DXGI_FORMAT_UNKNOWN) return;
    if (g_dx.world_snap_rt && g_dx.world_snap_w == w && g_dx.world_snap_h == h && g_dx.world_snap_fmt == fmt) return;
    if (g_dx.world_snap_rt) {
        DeferredRelease dr{};
        dr.res = g_dx.world_snap_rt;
        dr.alloc = g_dx.world_snap_alloc;
        dr.srv_cpu_slot = g_dx.world_snap_srv;
        dx_defer_release(dr);
        g_dx.world_snap_rt = nullptr;
        g_dx.world_snap_alloc = nullptr;
        g_dx.world_snap_srv = -1;
        g_dx.world_snap_valid = false;
    }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                nullptr, &g_dx.world_snap_alloc, IID_PPV_ARGS(&g_dx.world_snap_rt));
    if (FAILED(hr)) {
        rt_log("Inventory world_snap_rt (%ux%u fmt=%u) failed hr=0x%08X", w, h, static_cast<unsigned>(fmt), static_cast<unsigned>(hr));
        return;
    }
    g_dx.world_snap_w = w;
    g_dx.world_snap_h = h;
    g_dx.world_snap_fmt = fmt;
    g_dx.world_snap_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g_dx.world_snap_srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = fmt;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_dx.world_snap_rt, &srvd, dx_srv_cpu(g_dx.world_snap_srv));
    if (!g_dx.world_snap_imgui_alloc) {
        imgui_srv_alloc(nullptr, &g_dx.world_snap_imgui_cpu, &g_dx.world_snap_imgui_gpu);
        g_dx.world_snap_imgui_alloc = true;
    }
    g_dx.device->CreateShaderResourceView(g_dx.world_snap_rt, &srvd, g_dx.world_snap_imgui_cpu);
    g_dx.world_snap_valid = false;
}

static void dx_draw_inventory_backdrop_to_bb(DxRes *bb, bool force_redraw) {
    if (!bb || !g_dx.world_snap_rt || !g_dx.world_snap_valid) return;
    if (!g_dx.pause_blur_pso || !g_dx.pause_blur_bgra_pso) return;
    float inv_fx = modern_inventory_blur_strength();
    if (inv_fx <= 0.0005f) return;
    if (!force_redraw && g_dx.inv_bg_drawn_serial == g_dx.frame_serial) return;
    g_dx.inv_bg_drawn_serial = g_dx.frame_serial;

    ensure_pause_rt(bb->w, bb->h);
    if (!g_dx.pause_rt) return;

    res_ensure_gpu(bb);
    D3D12_RESOURCE_STATES *bb_st = nullptr;
    ID3D12Resource *bb_gpu = res_gpu_resource(bb, &bb_st);
    if (!bb_gpu) return;

    dx_transition(g_dx.world_snap_rt, &g_dx.world_snap_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    float bw = static_cast<float>(bb->w);
    float bh = static_cast<float>(bb->h);
    float blur_px = 2.15f * (bh / 1080.0f) * inv_fx;
    float step_u = (bw > 1.0f) ? (blur_px / bw) : 0.0f;
    float step_v = (bh > 1.0f) ? (blur_px / bh) : 0.0f;

    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);

    dx_transition(g_dx.pause_rt, &g_dx.pause_rt_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE prtv = dx_rtv_cpu(g_dx.pause_rt_rtv);
    g_dx.cmd->OMSetRenderTargets(1, &prtv, FALSE, nullptr);
    D3D12_VIEWPORT pvp{0.0f, 0.0f, static_cast<float>(g_dx.pause_rt_w), static_cast<float>(g_dx.pause_rt_h), 0.0f, 1.0f};
    D3D12_RECT psc{0, 0, static_cast<LONG>(g_dx.pause_rt_w), static_cast<LONG>(g_dx.pause_rt_h)};
    g_dx.cmd->RSSetViewports(1, &pvp);
    g_dx.cmd->RSSetScissorRects(1, &psc);
    uint32_t srv1 = dx_alloc_frame_srv_block(1);
    g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(srv1), dx_srv_cpu(g_dx.world_snap_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
    g_dx.cmd->SetPipelineState(g_dx.pause_blur_pso.Get());
    g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(srv1));
    float p1_consts[8] = {
        step_u, 0.0f, inv_fx, 0.0f,
        g_sh3_config.dx12_postprocess ? 1.0f : 0.0f,
        g_sh3_config.dx12_exposure,
        g_sh3_config.dx12_contrast,
        g_sh3_config.dx12_saturation,
    };
    g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, p1_consts, 0);
    g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx.cmd->DrawInstanced(3, 1, 0, 0);

    dx_transition(g_dx.pause_rt, &g_dx.pause_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx_transition(bb_gpu, bb_st, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE bbrtv = res_get_rtv(bb);
    g_dx.cmd->OMSetRenderTargets(1, &bbrtv, FALSE, nullptr);
    D3D12_VIEWPORT bvp{0.0f, 0.0f, bw, bh, 0.0f, 1.0f};
    D3D12_RECT bsc{0, 0, static_cast<LONG>(bb->w), static_cast<LONG>(bb->h)};
    g_dx.cmd->RSSetViewports(1, &bvp);
    g_dx.cmd->RSSetScissorRects(1, &bsc);
    uint32_t srv2 = dx_alloc_frame_srv_block(1);
    g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(srv2), dx_srv_cpu(g_dx.pause_rt_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
    g_dx.cmd->SetPipelineState(bb->dxgi_fmt == DXGI_FORMAT_B8G8R8A8_UNORM ? g_dx.pause_blur_bgra_pso.Get() : g_dx.pause_blur_pso.Get());
    g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(srv2));
    float p2_consts[8] = {
        0.0f, step_v, inv_fx, 1.0f,
        g_sh3_config.dx12_postprocess ? g_sh3_config.dx12_vignette : 0.0f,
        0.0f, 0.0f, 0.0f,
    };
    g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, p2_consts, 0);
    g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx.cmd->DrawInstanced(3, 1, 0, 0);

    g_dx.rt_dirty = true;
}

static bool ensure_inv_portrait_resources(void) {
    static constexpr uint32_t kPW = 448;
    static constexpr uint32_t kPH = 352;
    if (!g_dx.inv_portrait_raw_surf) {
        g_dx.inv_portrait_raw_surf = res_surface(kPW, kPH, FMT_A8R8G8B8, 1, 0);
    }
    if (!g_dx.inv_portrait_ds_surf) {
        g_dx.inv_portrait_ds_surf = res_surface(kPW, kPH, FMT_D24S8, 0, 1);
    }
    if (!g_dx.inv_portrait_rt) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = kPW;
        rd.Height = kPH;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12MA::ALLOCATION_DESC ad{};
        ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
        HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                    nullptr, &g_dx.inv_portrait_alloc, IID_PPV_ARGS(&g_dx.inv_portrait_rt));
        if (FAILED(hr)) {
            rt_log("Create inv_portrait_rt failed hr=0x%08X", static_cast<unsigned>(hr));
            return false;
        }
        g_dx.inv_portrait_w = kPW;
        g_dx.inv_portrait_h = kPH;
        g_dx.inv_portrait_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        g_dx.inv_portrait_rtv = dx_alloc_rtv_slot();
        g_dx.device->CreateRenderTargetView(g_dx.inv_portrait_rt, nullptr, dx_rtv_cpu(g_dx.inv_portrait_rtv));
        imgui_srv_alloc(nullptr, &g_dx.inv_portrait_srv_cpu, &g_dx.inv_portrait_srv_gpu);
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = 1;
        g_dx.device->CreateShaderResourceView(g_dx.inv_portrait_rt, &srvd, g_dx.inv_portrait_srv_cpu);
    }
    return g_dx.inv_portrait_raw_surf != 0 && g_dx.inv_portrait_ds_surf != 0 && g_dx.inv_portrait_rt != nullptr;
}

struct PortraitGuestGuard {
    uint32_t eax, ebx, ecx, edx, esi, edi, ebp, seh_ebp;
    double fp[8];
    uint32_t fp_top, fp_cc;
    int fp_cmp, df;
    PortraitGuestGuard() {
        eax = g_eax; ebx = g_ebx; ecx = g_ecx; edx = g_edx;
        esi = g_esi; edi = g_edi; ebp = g_ebp; seh_ebp = g_seh_ebp;
        memcpy(fp, g_fp_stack, sizeof(fp));
        fp_top = g_fp_top; fp_cmp = g_fp_cmp; fp_cc = g_fp_cc; df = g_df;
    }
    ~PortraitGuestGuard() {
        g_eax = eax; g_ebx = ebx; g_ecx = ecx; g_edx = edx;
        g_esi = esi; g_edi = edi; g_ebp = ebp; g_seh_ebp = seh_ebp;
        memcpy(g_fp_stack, fp, sizeof(fp));
        g_fp_top = fp_top; g_fp_cmp = fp_cmp; g_fp_cc = fp_cc; g_df = df;
    }
};

static void mat4_mul_row(float out[16], const float a[16], const float b[16]) {
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c]
                           + a[r * 4 + 1] * b[1 * 4 + c]
                           + a[r * 4 + 2] * b[2 * 4 + c]
                           + a[r * 4 + 3] * b[3 * 4 + c];
        }
    }
}

void d3d12_render_heather_portrait(float hp_norm, float time_sec) {
    if (!g_dx.initialized || !g_dev || !g_dx.inv_portrait_pso) return;
    if (!ensure_inv_portrait_resources()) return;

    dx_begin_frame_if_needed();
    if (DxRes *bb = res_of(g_dev->backbuffer)) {
        dx_draw_inventory_backdrop_to_bb(bb, false);
    }
    DxRes *raw_rt = res_of(g_dx.inv_portrait_raw_surf);
    DxRes *raw_ds = res_of(g_dx.inv_portrait_ds_surf);
    if (!raw_rt || !raw_ds) return;

    uint32_t h = MEM32(0x0712C100u);
    bool has_heather = false;
    uint32_t model_va = 0, work_va = 0, bones_va = 0;
    if (h >= 0x00400000u && h < 0xF0000000u) {
        model_va = MEM32(h + 0x2C4u);
        work_va  = MEM32(h + 0x2D0u);
        bones_va = MEM32(h + 0x238u);
        if (model_va >= 0x00400000u && model_va < 0xF0000000u &&
            work_va  >= 0x00400000u && work_va  < 0xF0000000u &&
            bones_va >= 0x00400000u && bones_va < 0xF0000000u) {
            has_heather = true;
        }
    }

    res_ensure_gpu(raw_rt);
    res_ensure_gpu(raw_ds);
    D3D12_RESOURCE_STATES *raw_st = nullptr, *ds_st = nullptr;
    ID3D12Resource *raw_gpu = res_gpu_resource(raw_rt, &raw_st);
    ID3D12Resource *ds_gpu  = res_gpu_resource(raw_ds, &ds_st);
    dx_transition(raw_gpu, raw_st, D3D12_RESOURCE_STATE_RENDER_TARGET);
    dx_transition(ds_gpu, ds_st, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const float clear_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    g_dx.cmd->ClearRenderTargetView(res_get_rtv(raw_rt), clear_zero, 0, nullptr);
    g_dx.cmd->ClearDepthStencilView(res_get_dsv(raw_ds), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);

    if (has_heather) {
        uint32_t sv_rt = g_dev->rt, sv_ds = g_dev->ds;
        if (sv_rt) res_addref(sv_rt);
        if (sv_ds) res_addref(sv_ds);
        float sv_vp[6] = {g_dev->vp_x, g_dev->vp_y, g_dev->vp_w, g_dev->vp_h, g_dev->vp_minz, g_dev->vp_maxz};
        uint32_t sv_rs[RS_COUNT];
        memcpy(sv_rs, g_dev->rs, sizeof(sv_rs));
        uint32_t sv_tss[MAX_STAGES][TSS_COUNT];
        memcpy(sv_tss, g_dev->tss, sizeof(sv_tss));
        uint32_t sv_tex[MAX_STAGES];
        for (uint32_t s = 0; s < MAX_STAGES; s++) { sv_tex[s] = g_dev->tex[s]; if (sv_tex[s]) res_addref(sv_tex[s]); }
        uint32_t sv_stream[16], sv_stride[16];
        for (int s = 0; s < 16; s++) {
            sv_stream[s] = g_dev->stream[s]; sv_stride[s] = g_dev->stride[s];
            if (sv_stream[s]) res_addref(sv_stream[s]);
        }
        uint32_t sv_ib = g_dev->ib, sv_bv = g_dev->base_vertex;
        if (sv_ib) res_addref(sv_ib);
        uint32_t sv_vs = g_dev->vs, sv_ps = g_dev->ps, sv_pal = g_dev->cur_palette;
        float sv_vsc[96][4], sv_psc[8][4], sv_view[16], sv_proj[16], sv_world[4][16];
        memcpy(sv_vsc, g_dev->vsc, sizeof(sv_vsc));
        memcpy(sv_psc, g_dev->psc, sizeof(sv_psc));
        memcpy(sv_view, g_dev->view, sizeof(sv_view));
        memcpy(sv_proj, g_dev->proj, sizeof(sv_proj));
        memcpy(sv_world, g_dev->world, sizeof(sv_world));

        uint8_t sv_cam_proj[64], sv_cam_view[64], sv_cam_view2[64], sv_cam_vp[64];
        memcpy(sv_cam_proj,  GPTR(0x0072C360u), 64);
        memcpy(sv_cam_view,  GPTR(0x0072C3A0u), 64);
        memcpy(sv_cam_view2, GPTR(0x0072C3E0u), 64);
        memcpy(sv_cam_vp,    GPTR(0x0072C460u), 64);
        uint8_t sv_vp_dirty = MEM8(0x0072C5B2u);
        uint32_t sv_870818 = MEM32(0x00870818u), sv_87081C = MEM32(0x0087081Cu);
        uint32_t sv_742944 = MEM32(0x00742944u);
        uint32_t sv_dd0 = MEM32(0x07119DD0u), sv_dd4 = MEM32(0x07119DD4u), sv_dd8 = MEM32(0x07119DD8u);
        uint32_t sv_86e6[4] = {
            MEM32(0x0086E6ECu), MEM32(0x0086E6F0u), MEM32(0x0086E6F4u), MEM32(0x0086E6F8u)
        };
        uint8_t sv_char_rctx[0xB0];
        memcpy(sv_char_rctx, GPTR(0x00845660u), sizeof(sv_char_rctx));

        {
            PortraitGuestGuard guard;

            uint32_t rctx_va = MEM32(h + 0x2CCu);
            if (rctx_va >= 0x00400000u && rctx_va < 0xF0000000u) {
                memcpy(GPTR(0x00845660u), GPTR(rctx_va), sizeof(sv_char_rctx));
            }

            uint32_t bone_cnt = MEM32(model_va + 0x0Cu);
            uint32_t dst_bones = MEM32(work_va + 0x08u);
            if (bone_cnt > 256u) bone_cnt = 256u;

            float px = MEMF(h + 0x00u), py = MEMF(h + 0x04u), pz = MEMF(h + 0x08u);
            float body_yaw = MEMF(h + 0x14u);
            float head_pitch = MEMF(h + 0x1F8u);
            float head_yaw   = MEMF(h + 0x1FCu);
            float head_roll  = MEMF(h + 0x200u);
            float entity_mat[16];
            memcpy(entity_mat, GPTR(h + 0x20u), 64);

            float hx = px, hy = py - 950.0f, hz = pz;
            float best_score = -1e9f;
            int best_idx = -1;
            static int last_diag_open_frame = -1000;
            static int diag_open_count = 0;
            bool is_new_open = (rt_frame - last_diag_open_frame) > 10;
            if (is_new_open && diag_open_count < 6) {
                diag_open_count++;
            }
            bool want_diag = (getenv("SH3_TEST_DIAG") != nullptr) && is_new_open && diag_open_count <= 6;
            last_diag_open_frame = rt_frame;

            if (dst_bones >= 0x00400000u && dst_bones < 0xF0000000u && bone_cnt > 0u) {
                uint32_t node_vas[256] = {};
                uint32_t parent_vas[256] = {};
                int parent_idx[256];
                uint32_t actual_cnt = 0u;
                uint32_t node = bones_va;
                for (uint32_t i = 0; i < bone_cnt && node >= 0x00400000u && node < 0xF0000000u; i++) {
                    node_vas[i] = node;
                    parent_vas[i] = MEM32(node + 0x00u);
                    parent_idx[i] = -1;
                    memcpy(GPTR(dst_bones + i * 64u), GPTR(node + 8u), 64);
                    actual_cnt = i + 1u;
                    node = MEM32(node + 4u);
                }
                for (uint32_t i = 0; i < actual_cnt; i++) {
                    uint32_t pv = parent_vas[i];
                    if (pv != 0u) {
                        for (uint32_t j = 0; j < actual_cnt; j++) {
                            if (node_vas[j] == pv) { parent_idx[i] = static_cast<int>(j); break; }
                        }
                    }
                }

                if (SMEM16(h + 0x86u) == -1 && actual_cnt > 6u) {
                    auto is_descendant_or_self = [&](int idx, int ancestor) -> bool {
                        int cur = idx;
                        for (int step = 0; step < 64 && cur >= 0; step++) {
                            if (cur == ancestor) return true;
                            cur = parent_idx[cur];
                        }
                        return false;
                    };
                    auto is_lower_body_bone = [](uint32_t idx) -> bool {
                        switch (idx) {
                            case 1u: case 3u: case 5u: case 7u: case 8u: case 10u:
                            case 12u: case 13u: case 14u: case 16u: case 17u:
                            case 21u: case 27u: case 33u: case 35u:
                                return true;
                            default:
                                return false;
                        }
                    };
                    auto build_inv_rot = [](float ex, float ey, float ez, float out_m[16]) {
                        uint32_t saved_esp = g_esp;
                        g_esp = (g_esp - 96u) & ~15u;
                        uint32_t mat_va = g_esp;
                        uint32_t vec_va = g_esp + 64u;
                        MEMF(vec_va + 0u) = -ex;
                        MEMF(vec_va + 4u) = -ey;
                        MEMF(vec_va + 8u) = -ez;
                        MEMF(vec_va + 12u) = 0.0f;
                        uint32_t args[3] = {mat_va, 0x006C9980u, vec_va};
                        guest_call(0x0060BF50u, 3, args, 0);
                        memcpy(out_m, GPTR(mat_va), 64);
                        g_esp = saved_esp;
                    };
                    auto apply_rot_around_pivot = [](float m[16], const float R[16], float px0, float py0, float pz0) {
                        float nr[9];
                        for (int r = 0; r < 3; r++) {
                            for (int c = 0; c < 3; c++) {
                                nr[r * 3 + c] = m[r * 4 + 0] * R[0 * 4 + c]
                                              + m[r * 4 + 1] * R[1 * 4 + c]
                                              + m[r * 4 + 2] * R[2 * 4 + c];
                            }
                        }
                        for (int r = 0; r < 3; r++) {
                            m[r * 4 + 0] = nr[r * 3 + 0];
                            m[r * 4 + 1] = nr[r * 3 + 1];
                            m[r * 4 + 2] = nr[r * 3 + 2];
                        }
                        float dx = m[12] - px0, dy = m[13] - py0, dz = m[14] - pz0;
                        m[12] = px0 + dx * R[0] + dy * R[4] + dz * R[8];
                        m[13] = py0 + dx * R[1] + dy * R[5] + dz * R[9];
                        m[14] = pz0 + dx * R[2] + dy * R[6] + dz * R[10];
                    };

                    if (std::isfinite(head_pitch) && std::isfinite(head_yaw) && std::isfinite(head_roll) &&
                        (fabsf(head_pitch) + fabsf(head_yaw) + fabsf(head_roll)) > 1e-4f) {
                        float R6_inv[16];
                        build_inv_rot(head_pitch, head_yaw, head_roll, R6_inv);
                        float *m6 = static_cast<float *>(GPTR(dst_bones + 6u * 64u));
                        float p6x = m6[12], p6y = m6[13], p6z = m6[14];
                        for (uint32_t i = 0; i < actual_cnt; i++) {
                            if (is_descendant_or_self(static_cast<int>(i), 6)) {
                                apply_rot_around_pivot(static_cast<float *>(GPTR(dst_bones + i * 64u)), R6_inv, p6x, p6y, p6z);
                            }
                        }
                    }

                    float e0x = MEMF(h + 0x218u) + MEMF(h + 0x228u);
                    float e0y = MEMF(h + 0x21Cu) + MEMF(h + 0x22Cu);
                    if (std::isfinite(e0x) && std::isfinite(e0y) && (fabsf(e0x) + fabsf(e0y)) > 1e-4f) {
                        float R0_inv[16];
                        build_inv_rot(e0x, e0y, 0.0f, R0_inv);
                        float *m0 = static_cast<float *>(GPTR(dst_bones + 0u * 64u));
                        float p0x = m0[12], p0y = m0[13], p0z = m0[14];
                        for (uint32_t i = 0; i < actual_cnt; i++) {
                            if (!is_lower_body_bone(i) && is_descendant_or_self(static_cast<int>(i), 0)) {
                                apply_rot_around_pivot(static_cast<float *>(GPTR(dst_bones + i * 64u)), R0_inv, p0x, p0y, p0z);
                            }
                        }
                    }
                }

                for (uint32_t i = 0; i < actual_cnt; i++) {
                    const float *local_m = static_cast<const float *>(GPTR(dst_bones + i * 64u));
                    float wm[16];
                    mat4_mul_row(wm, local_m, entity_mat);
                    float bx = wm[12], by = wm[13], bz = wm[14];
                    float ht = py - by;
                    float r_horiz = sqrtf((bx - px) * (bx - px) + (bz - pz) * (bz - pz));
                    if (want_diag && diag_open_count == 1) {
                        rt_log("PORTRAIT_BONE[%02u] pos=(%.1f,%.1f,%.1f) ht=%.1f r=%.1f", i, bx, by, bz, ht, r_horiz);
                    }
                    if (ht >= 400.0f && ht <= 1650.0f && r_horiz < 900.0f) {
                        float score = ht - r_horiz * 0.06f;
                        if (score > best_score) {
                            best_score = score;
                            best_idx = static_cast<int>(i);
                            hx = bx; hy = by; hz = bz;
                        }
                    }
                }
            }
            if (best_idx >= 0) {
                hy += 66.0f;
            }
            if (want_diag) {
                const float *sp = reinterpret_cast<const float *>(sv_cam_proj);
                rt_log("PORTRAIT_HEAD open#%d bone=%d head=(%.1f,%.1f,%.1f) feet=(%.1f,%.1f,%.1f) r_h=%.1f yaw=%.2f+%.2f svP=(%.2f,%.2f,%.2f,%.2f)",
                       diag_open_count, best_idx, hx, hy, hz, px, py, pz,
                       sqrtf((hx - px) * (hx - px) + (hz - pz) * (hz - pz)),
                       body_yaw, head_yaw, sp[0], sp[5], sp[10], sp[14]);
            }

            float face_yaw = body_yaw;
            float sway_yaw = sinf(time_sec * 0.45f) * 0.025f;
            float fy = face_yaw + sway_yaw;
            float cp = 0.0f;

            float face_fwd[3] = {sinf(fy) * cosf(cp), -sinf(cp), cosf(fy) * cosf(cp)};
            float cam_fwd[3]  = {-face_fwd[0], -face_fwd[1], -face_fwd[2]};
            float rx =  cam_fwd[2];
            float ry =  0.0f;
            float rz = -cam_fwd[0];
            float rlen = sqrtf(rx * rx + ry * ry + rz * rz);
            if (rlen > 1e-5f) { rx /= rlen; ry /= rlen; rz /= rlen; }
            else { rx = 1.0f; ry = 0.0f; rz = 0.0f; }
            float dx = cam_fwd[1] * rz - cam_fwd[2] * ry;
            float dy = cam_fwd[2] * rx - cam_fwd[0] * rz;
            float dz = cam_fwd[0] * ry - cam_fwd[1] * rx;

            auto set_norm3 = [](float dst[3], float x, float y, float z) {
                float l = sqrtf(x * x + y * y + z * z);
                if (l > 1e-5f) { dst[0] = x / l; dst[1] = y / l; dst[2] = z / l; }
                else { dst[0] = 0.0f; dst[1] = 0.0f; dst[2] = 1.0f; }
            };
            set_norm3(g_dx.portrait_key_dir,
                      cam_fwd[0] + rx * 0.28f + dx * 0.24f,
                      cam_fwd[1] + ry * 0.28f + dy * 0.24f,
                      cam_fwd[2] + rz * 0.28f + dz * 0.24f);
            set_norm3(g_dx.portrait_fill_dir,
                      cam_fwd[0] * 0.92f - rx * 0.50f - dx * 0.05f,
                      cam_fwd[1] * 0.92f - ry * 0.50f - dy * 0.05f,
                      cam_fwd[2] * 0.92f - rz * 0.50f - dz * 0.05f);
            set_norm3(g_dx.portrait_rim_dir,
                      -cam_fwd[0] * 0.35f + rx * 0.25f + dx * 0.85f,
                      -cam_fwd[1] * 0.35f + ry * 0.25f + dy * 0.85f,
                      -cam_fwd[2] * 0.35f + rz * 0.25f + dz * 0.85f);

            const float dist = 485.0f;
            float eye[3] = {
                hx + face_fwd[0] * dist,
                hy + face_fwd[1] * dist - 4.0f,
                hz + face_fwd[2] * dist,
            };

            float V[16] = {
                rx, dx, cam_fwd[0], 0.0f,
                ry, dy, cam_fwd[1], 0.0f,
                rz, dz, cam_fwd[2], 0.0f,
                -(eye[0] * rx + eye[1] * ry + eye[2] * rz),
                -(eye[0] * dx + eye[1] * dy + eye[2] * dz),
                -(eye[0] * cam_fwd[0] + eye[1] * cam_fwd[1] + eye[2] * cam_fwd[2]),
                1.0f,
            };

            const float aspect = static_cast<float>(raw_rt->w) / static_cast<float>(raw_rt->h);
            const float fov_y = 30.0f * (3.14159265f / 180.0f);
            const float fy_scale = 1.0f / tanf(fov_y * 0.5f);
            const float fx_scale = fy_scale / aspect;
            const float zn = 35.0f, zf = 3500.0f;
            float P[16] = {};
            P[0]  =  fx_scale;
            P[5]  = -fy_scale;
            P[10] =  zf / (zf - zn);
            P[11] =  1.0f;
            P[14] = -(zn * zf) / (zf - zn);

            float VP[16];
            mat4_mul_row(VP, V, P);

            memcpy(GPTR(0x0072C360u), P,  64);
            memcpy(GPTR(0x0072C3A0u), V,  64);
            memcpy(GPTR(0x0072C3E0u), V,  64);
            memcpy(GPTR(0x0072C460u), VP, 64);
            MEM8(0x0072C5B2u) = 0u;
            memcpy(g_dev->view, V, 64);
            memcpy(g_dev->proj, P, 64);

            res_addref(g_dx.inv_portrait_raw_surf);
            res_addref(g_dx.inv_portrait_ds_surf);
            if (g_dev->rt) res_release(g_dev->rt);
            if (g_dev->ds) res_release(g_dev->ds);
            g_dev->rt = g_dx.inv_portrait_raw_surf;
            g_dev->ds = g_dx.inv_portrait_ds_surf;
            for (uint32_t s = 0; s < MAX_STAGES; s++) {
                if (g_dev->tex[s]) { res_release(g_dev->tex[s]); g_dev->tex[s] = 0; }
                memset(g_dev->tss[s], 0, sizeof(g_dev->tss[s]));
                g_dev->tss[s][1] = 1u;
                g_dev->tss[s][4] = 1u;
            }
            g_dev->tss[0][1] = 4u;
            g_dev->tss[0][2] = 2u;
            g_dev->tss[0][3] = 0u;
            g_dev->tss[0][4] = 2u;
            g_dev->tss[0][5] = 2u;
            g_dev->vs = 0u;
            g_dev->ps = 0u;
            g_dev->cur_palette = 0u;
            g_dev->vp_x = 0.0f; g_dev->vp_y = 0.0f;
            g_dev->vp_w = static_cast<float>(raw_rt->w);
            g_dev->vp_h = static_cast<float>(raw_rt->h);
            g_dev->vp_minz = 0.0f; g_dev->vp_maxz = 1.0f;
            g_dx.rt_dirty = true;
            g_dev->rs[7] = 1u;
            g_dev->rs[14] = 1u;
            g_dev->rs[23] = 4u;
            g_dev->rs[22] = 3u;
            g_dev->rs[27] = 0u;
            g_dev->rs[15] = 0u;
            g_dev->rs[28] = 0u;
            g_dev->rs[29] = 0u;
            g_dev->rs[60] = 0xFFFFFFFFu;
            g_dev->rs[168] = 0xFu;

            uint32_t draws_before = g_dx.cur_draws;
            g_dx.in_portrait_render = true;
            uint32_t lt_args[3] = {model_va, MEM16(h + 0x80u), MEM16(h + 0x82u)};
            guest_call(0x00439670u, 3, lt_args, 0);
            uint32_t dr_flags = MEM32(model_va + 0x78u) & 0x2000u;
            uint32_t dr_args[4] = {model_va, work_va, h + 0x20u, dr_flags};
            guest_call(0x0045F5D0u, 4, dr_args, 0);
            g_dx.in_portrait_render = false;
            if (want_diag) {
                rt_log("PORTRAIT_DRAWS emitted=%u (vis_lo=0x%08X vis_hi=0x%08X flags=0x%X)",
                       g_dx.cur_draws - draws_before, MEM32(work_va + 0x10u), MEM32(work_va + 0x14u), dr_flags);
            }
        }

        memcpy(GPTR(0x00845660u), sv_char_rctx, sizeof(sv_char_rctx));
        memcpy(GPTR(0x0072C360u), sv_cam_proj,  64);
        memcpy(GPTR(0x0072C3A0u), sv_cam_view,  64);
        memcpy(GPTR(0x0072C3E0u), sv_cam_view2, 64);
        memcpy(GPTR(0x0072C460u), sv_cam_vp,    64);
        MEM8(0x0072C5B2u) = sv_vp_dirty;
        MEM32(0x00870818u) = sv_870818;
        MEM32(0x0087081Cu) = sv_87081C;
        MEM32(0x00742944u) = sv_742944;
        MEM32(0x07119DD0u) = sv_dd0;
        MEM32(0x07119DD4u) = sv_dd4;
        MEM32(0x07119DD8u) = sv_dd8;
        MEM32(0x0086E6ECu) = sv_86e6[0];
        MEM32(0x0086E6F0u) = sv_86e6[1];
        MEM32(0x0086E6F4u) = sv_86e6[2];
        MEM32(0x0086E6F8u) = sv_86e6[3];

        for (uint32_t s = 0; s < MAX_STAGES; s++) {
            if (g_dev->tex[s]) res_release(g_dev->tex[s]);
            g_dev->tex[s] = sv_tex[s];
        }
        for (int s = 0; s < 16; s++) {
            if (g_dev->stream[s]) res_release(g_dev->stream[s]);
            g_dev->stream[s] = sv_stream[s];
            g_dev->stride[s] = sv_stride[s];
        }
        if (g_dev->ib) res_release(g_dev->ib);
        g_dev->ib = sv_ib;
        g_dev->base_vertex = sv_bv;
        g_dev->vs = sv_vs; g_dev->ps = sv_ps; g_dev->cur_palette = sv_pal;
        memcpy(g_dev->rs, sv_rs, sizeof(sv_rs));
        memcpy(g_dev->tss, sv_tss, sizeof(sv_tss));
        memcpy(g_dev->vsc, sv_vsc, sizeof(sv_vsc));
        memcpy(g_dev->psc, sv_psc, sizeof(sv_psc));
        memcpy(g_dev->view, sv_view, sizeof(sv_view));
        memcpy(g_dev->proj, sv_proj, sizeof(sv_proj));
        memcpy(g_dev->world, sv_world, sizeof(sv_world));
        if (g_dev->rt) res_release(g_dev->rt);
        if (g_dev->ds) res_release(g_dev->ds);
        g_dev->rt = sv_rt;
        g_dev->ds = sv_ds;
        g_dev->vp_x = sv_vp[0]; g_dev->vp_y = sv_vp[1];
        g_dev->vp_w = sv_vp[2]; g_dev->vp_h = sv_vp[3];
        g_dev->vp_minz = sv_vp[4]; g_dev->vp_maxz = sv_vp[5];
        g_dx.rt_dirty = true;
    }

    dx_transition(raw_gpu, raw_st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx_transition(g_dx.inv_portrait_rt, &g_dx.inv_portrait_state, D3D12_RESOURCE_STATE_RENDER_TARGET);

    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);

    D3D12_CPU_DESCRIPTOR_HANDLE prtv = dx_rtv_cpu(g_dx.inv_portrait_rtv);
    g_dx.cmd->OMSetRenderTargets(1, &prtv, FALSE, nullptr);
    D3D12_VIEWPORT pvp{0.0f, 0.0f, static_cast<float>(g_dx.inv_portrait_w), static_cast<float>(g_dx.inv_portrait_h), 0.0f, 1.0f};
    D3D12_RECT psc{0, 0, static_cast<LONG>(g_dx.inv_portrait_w), static_cast<LONG>(g_dx.inv_portrait_h)};
    g_dx.cmd->RSSetViewports(1, &pvp);
    g_dx.cmd->RSSetScissorRects(1, &psc);

    uint32_t raw_srv_slot = dx_alloc_frame_srv_block(1);
    g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(raw_srv_slot), dx_srv_cpu(raw_rt->srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
    g_dx.cmd->SetPipelineState(g_dx.inv_portrait_pso.Get());
    g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(raw_srv_slot));
    float pc[8] = {
        std::clamp(hp_norm, 0.0f, 1.0f),
        time_sec,
        has_heather ? 1.0f : 0.0f,
        0.0f,
        1.0f / static_cast<float>(g_dx.inv_portrait_w),
        1.0f / static_cast<float>(g_dx.inv_portrait_h),
        0.0f,
        0.0f,
    };
    g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, pc, 0);
    g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx.cmd->DrawInstanced(3, 1, 0, 0);

    dx_transition(g_dx.inv_portrait_rt, &g_dx.inv_portrait_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g_dx.inv_portrait_valid = true;
    g_dx.rt_dirty = true;
}

static float smoothstep_f(float e0, float e1, float x) {
    float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void postproc_blur_save_bg(std::vector<uint8_t> &px, UINT &w, UINT &h) {
    if (w < 4u || h < 4u) return;
    if (w > 960u && h > 540u) {
        UINT dw = w / 2u, dh = h / 2u;
        std::vector<uint8_t> down_px(static_cast<size_t>(dw) * dh * 4u);
        for (UINT y = 0; y < dh; y++) {
            for (UINT x = 0; x < dw; x++) {
                UINT sx = x * 2u, sy = y * 2u;
                size_t i00 = (static_cast<size_t>(sy) * w + sx) * 4u;
                size_t i10 = (static_cast<size_t>(sy) * w + sx + 1u) * 4u;
                size_t i01 = (static_cast<size_t>(sy + 1u) * w + sx) * 4u;
                size_t i11 = (static_cast<size_t>(sy + 1u) * w + sx + 1u) * 4u;
                size_t d   = (static_cast<size_t>(y) * dw + x) * 4u;
                for (int c = 0; c < 3; c++) {
                    down_px[d + c] = static_cast<uint8_t>((px[i00 + c] + px[i10 + c] + px[i01 + c] + px[i11 + c] + 2u) >> 2);
                }
                down_px[d + 3] = 255u;
            }
        }
        px.swap(down_px);
        w = dw;
        h = dh;
    }

    const int rad = std::clamp(static_cast<int>(h / 30u), 6, 26);
    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int win = rad * 2 + 1;
    std::vector<uint8_t> tmp(px.size());

    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < ih; y++) {
            const uint8_t *row = px.data() + static_cast<size_t>(y) * w * 4u;
            uint8_t *dst = tmp.data() + static_cast<size_t>(y) * w * 4u;
            int sr = 0, sg = 0, sb = 0;
            for (int k = -rad; k <= rad; k++) {
                int cx = std::clamp(k, 0, iw - 1);
                sr += row[cx * 4 + 0];
                sg += row[cx * 4 + 1];
                sb += row[cx * 4 + 2];
            }
            for (int x = 0; x < iw; x++) {
                dst[x * 4 + 0] = static_cast<uint8_t>((sr + rad) / win);
                dst[x * 4 + 1] = static_cast<uint8_t>((sg + rad) / win);
                dst[x * 4 + 2] = static_cast<uint8_t>((sb + rad) / win);
                dst[x * 4 + 3] = 255u;
                int x_out = std::clamp(x - rad, 0, iw - 1);
                int x_in  = std::clamp(x + rad + 1, 0, iw - 1);
                sr += row[x_in * 4 + 0] - row[x_out * 4 + 0];
                sg += row[x_in * 4 + 1] - row[x_out * 4 + 1];
                sb += row[x_in * 4 + 2] - row[x_out * 4 + 2];
            }
        }
        for (int x = 0; x < iw; x++) {
            int sr = 0, sg = 0, sb = 0;
            for (int k = -rad; k <= rad; k++) {
                int cy = std::clamp(k, 0, ih - 1);
                size_t idx = (static_cast<size_t>(cy) * w + static_cast<size_t>(x)) * 4u;
                sr += tmp[idx + 0];
                sg += tmp[idx + 1];
                sb += tmp[idx + 2];
            }
            for (int y = 0; y < ih; y++) {
                size_t idx = (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4u;
                px[idx + 0] = static_cast<uint8_t>((sr + rad) / win);
                px[idx + 1] = static_cast<uint8_t>((sg + rad) / win);
                px[idx + 2] = static_cast<uint8_t>((sb + rad) / win);
                px[idx + 3] = 255u;
                int y_out = std::clamp(y - rad, 0, ih - 1);
                int y_in  = std::clamp(y + rad + 1, 0, ih - 1);
                size_t i_out = (static_cast<size_t>(y_out) * w + static_cast<size_t>(x)) * 4u;
                size_t i_in  = (static_cast<size_t>(y_in) * w + static_cast<size_t>(x)) * 4u;
                sr += tmp[i_in + 0] - tmp[i_out + 0];
                sg += tmp[i_in + 1] - tmp[i_out + 1];
                sb += tmp[i_in + 2] - tmp[i_out + 2];
            }
        }
    }
}

static void postproc_feather_save_portrait(std::vector<uint8_t> &px, UINT &w, UINT &h) {
    if (w < 4u || h < 4u) return;
    UINT sz = std::min(w, h);
    UINT x0 = (w - sz) / 2u;
    UINT y0 = (h - sz) / 2u;
    std::vector<uint8_t> sq(static_cast<size_t>(sz) * sz * 4u);
    const float half = static_cast<float>(sz) * 0.5f;
    for (UINT y = 0; y < sz; y++) {
        float ny = ((static_cast<float>(y) + 0.5f) - half) / half;
        for (UINT x = 0; x < sz; x++) {
            float nx = ((static_cast<float>(x) + 0.5f) - half) / half;
            float r = sqrtf(nx * nx + ny * ny);
            size_t si = (static_cast<size_t>(y + y0) * w + (x + x0)) * 4u;
            size_t di = (static_cast<size_t>(y) * sz + x) * 4u;
            uint8_t cr = px[si + 0], cg = px[si + 1], cb = px[si + 2], ca = px[si + 3];

            float outer = 1.0f - smoothstep_f(0.89f, 0.99f, r);
            float lum = static_cast<float>(std::max({cr, cg, cb})) / 255.0f;
            float redness = std::max(0.0f, (static_cast<float>(cr) - static_cast<float>(std::max(cg, cb)) * 0.65f) / 255.0f);
            float sig = std::clamp(std::max(lum * 2.2f, redness * 3.8f), 0.0f, 1.0f);
            float dark_fade = 1.0f - smoothstep_f(0.75f, 0.92f, r) * (1.0f - sig);
            float m = std::clamp(outer * dark_fade, 0.0f, 1.0f);

            sq[di + 0] = cr;
            sq[di + 1] = cg;
            sq[di + 2] = cb;
            sq[di + 3] = static_cast<uint8_t>(std::lround(static_cast<float>(ca) * m));
        }
    }
    px.swap(sq);
    w = sz;
    h = sz;
}

static void load_rgba_png_asset(const wchar_t *filename, const char *label,
                                ID3D12Resource **out_tex, D3D12MA::Allocation **out_alloc,
                                D3D12_CPU_DESCRIPTOR_HANDLE *out_cpu, D3D12_GPU_DESCRIPTOR_HANDLE *out_gpu,
                                uint32_t *out_w, uint32_t *out_h,
                                void (*post_proc)(std::vector<uint8_t> &, UINT &, UINT &) = nullptr) {
    wchar_t cand[4][512];
    swprintf(cand[0], 512, L"assets\\%ls", filename);
    swprintf(cand[1], 512, L"..\\assets\\%ls", filename);
    swprintf(cand[2], 512, L"S:\\assets\\%ls", filename);
    swprintf(cand[3], 512, L"F:\\SH3 REMASTERED\\assets\\%ls", filename);
    const wchar_t *found = nullptr;
    for (int i = 0; i < 4; i++) {
        if (GetFileAttributesW(cand[i]) != INVALID_FILE_ATTRIBUTES) {
            found = cand[i];
            break;
        }
    }
    if (!found) {
        rt_log("%s PNG not found (checked assets\\%ls)", label, filename);
        return;
    }

    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_inited = SUCCEEDED(hr_com);

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        rt_log("WICImagingFactory creation failed hr=0x%08X", static_cast<unsigned>(hr));
        if (com_inited) CoUninitialize();
        return;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(found, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) {
        rt_log("WIC CreateDecoderFromFilename(%s) failed hr=0x%08X", label, static_cast<unsigned>(hr));
        if (com_inited) CoUninitialize();
        return;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) {
        if (com_inited) CoUninitialize();
        return;
    }

    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    if (w == 0 || h == 0 || w > 4096 || h > 4096) {
        if (com_inited) CoUninitialize();
        return;
    }

    ComPtr<IWICFormatConverter> conv;
    hr = factory->CreateFormatConverter(&conv);
    if (FAILED(hr)) {
        if (com_inited) CoUninitialize();
        return;
    }
    hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        if (com_inited) CoUninitialize();
        return;
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    hr = conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(pixels.size()), pixels.data());
    if (com_inited) CoUninitialize();
    if (FAILED(hr)) return;

    if (post_proc) {
        post_proc(pixels, w, h);
    }

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        out_alloc, IID_PPV_ARGS(out_tex));
    if (FAILED(hr)) return;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT nrows = 0;
    UINT64 row_sz = 0, total = 0;
    g_dx.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &nrows, &row_sz, &total);

    D3D12_RESOURCE_DESC up_rd{};
    up_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    up_rd.Width = total;
    up_rd.Height = 1;
    up_rd.DepthOrArraySize = 1;
    up_rd.MipLevels = 1;
    up_rd.SampleDesc.Count = 1;
    up_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12MA::ALLOCATION_DESC up_ad{};
    up_ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
    ID3D12Resource *up_buf = nullptr;
    D3D12MA::Allocation *up_alloc = nullptr;
    hr = g_dx.allocator->CreateResource(&up_ad, &up_rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                        &up_alloc, IID_PPV_ARGS(&up_buf));
    if (FAILED(hr)) {
        (*out_tex)->Release(); *out_tex = nullptr;
        (*out_alloc)->Release(); *out_alloc = nullptr;
        return;
    }

    uint8_t *mapped = nullptr;
    if (SUCCEEDED(up_buf->Map(0, nullptr, reinterpret_cast<void **>(&mapped)))) {
        for (UINT row = 0; row < h; row++) {
            memcpy(mapped + fp.Offset + static_cast<size_t>(row) * fp.Footprint.RowPitch,
                   pixels.data() + static_cast<size_t>(row) * w * 4u, w * 4u);
        }
        up_buf->Unmap(0, nullptr);
    }

    dx_begin_frame_if_needed();
    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = *out_tex;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = up_buf;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = fp;
    g_dx.cmd->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    dx_transition(*out_tex, &st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx_flush_and_reopen_cmd();

    up_buf->Release();
    up_alloc->Release();

    imgui_srv_alloc(nullptr, out_cpu, out_gpu);
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(*out_tex, &srvd, *out_cpu);
    *out_w = w;
    *out_h = h;
    rt_log("Loaded %s texture (%ux%u RGBA SRV)", label, w, h);
}

static void load_pause_logo_texture(void) {
    load_rgba_png_asset(L"sh3_definitive_logo.png", "SH3 Definitive Edition logo",
                        &g_dx.pause_logo_tex, &g_dx.pause_logo_alloc,
                        &g_dx.pause_logo_srv_cpu, &g_dx.pause_logo_srv_gpu,
                        &g_dx.pause_logo_w, &g_dx.pause_logo_h);
    load_rgba_png_asset(L"title_bg.png", "HD Title Screen background",
                        &g_dx.title_bg_tex, &g_dx.title_bg_alloc,
                        &g_dx.title_bg_srv_cpu, &g_dx.title_bg_srv_gpu,
                        &g_dx.title_bg_w, &g_dx.title_bg_h);
    load_rgba_png_asset(L"options_bg.png", "HD Options Menu background",
                        &g_dx.options_bg_tex, &g_dx.options_bg_alloc,
                        &g_dx.options_bg_srv_cpu, &g_dx.options_bg_srv_gpu,
                        &g_dx.options_bg_w, &g_dx.options_bg_h);
    load_rgba_png_asset(L"save_bg.jpg", "Blurred Save/Load background",
                        &g_dx.save_bg_tex, &g_dx.save_bg_alloc,
                        &g_dx.save_bg_srv_cpu, &g_dx.save_bg_srv_gpu,
                        &g_dx.save_bg_w, &g_dx.save_bg_h,
                        postproc_blur_save_bg);
    load_rgba_png_asset(L"remake_save_h.png", "Save/Load Halo Heather portrait",
                        &g_dx.save_portrait_tex, &g_dx.save_portrait_alloc,
                        &g_dx.save_portrait_srv_cpu, &g_dx.save_portrait_srv_gpu,
                        &g_dx.save_portrait_w, &g_dx.save_portrait_h,
                        postproc_feather_save_portrait);
    load_rgba_png_asset(L"controller_xbox.png", "Xbox controller diagram",
                        &g_dx.xbox_ctrl_tex, &g_dx.xbox_ctrl_alloc,
                        &g_dx.xbox_ctrl_srv_cpu, &g_dx.xbox_ctrl_srv_gpu,
                        &g_dx.xbox_ctrl_w, &g_dx.xbox_ctrl_h);
    load_rgba_png_asset(L"controller_ps.png", "PlayStation controller diagram",
                        &g_dx.ps_ctrl_tex, &g_dx.ps_ctrl_alloc,
                        &g_dx.ps_ctrl_srv_cpu, &g_dx.ps_ctrl_srv_gpu,
                        &g_dx.ps_ctrl_w, &g_dx.ps_ctrl_h);
    load_rgba_png_asset(L"konami_4k.png", "4K Konami boot splash",
                        &g_dx.boot_konami_tex, &g_dx.boot_konami_alloc,
                        &g_dx.boot_konami_srv_cpu, &g_dx.boot_konami_srv_gpu,
                        &g_dx.boot_konami_w, &g_dx.boot_konami_h);
    load_rgba_png_asset(L"kcet_4k.png", "4K KCET boot splash",
                        &g_dx.boot_kcet_tex, &g_dx.boot_kcet_alloc,
                        &g_dx.boot_kcet_srv_cpu, &g_dx.boot_kcet_srv_gpu,
                        &g_dx.boot_kcet_w, &g_dx.boot_kcet_h);
    load_rgba_png_asset(L"sh3_definitive_splash_4k.png", "4K SH3 Definitive splash",
                        &g_dx.boot_definitive_tex, &g_dx.boot_definitive_alloc,
                        &g_dx.boot_definitive_srv_cpu, &g_dx.boot_definitive_srv_gpu,
                        &g_dx.boot_definitive_w, &g_dx.boot_definitive_h);
    load_rgba_png_asset(L"warning_bg.png", "Remade warning background",
                        &g_dx.warning_bg_tex, &g_dx.warning_bg_alloc,
                        &g_dx.warning_bg_srv_cpu, &g_dx.warning_bg_srv_gpu,
                        &g_dx.warning_bg_w, &g_dx.warning_bg_h);
}

static void create_pause_glow_texture(void) {
    static constexpr UINT kW = 256;
    static constexpr UINT kH = 128;
    std::vector<uint8_t> pixels(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 4u);

    for (UINT y = 0; y < kH; y++) {
        float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kH) * 2.0f - 1.0f;
        for (UINT x = 0; x < kW; x++) {
            float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kW) * 2.0f - 1.0f;
            float r = sqrtf(u * u + v * v);
            float a = 0.0f;
            if (r < 1.0f) {
                float g = expf(-3.6f * r * r);
                float edge = std::clamp((1.0f - r) / 0.34f, 0.0f, 1.0f);
                edge = edge * edge * (3.0f - 2.0f * edge);
                a = g * edge;
                if (a > 0.002f) {
                    float ign = fmodf(52.9829189f * fmodf(0.06711056f * static_cast<float>(x) +
                                                          0.00583715f * static_cast<float>(y), 1.0f), 1.0f);
                    a = std::clamp(a + (ign - 0.5f) / 255.0f, 0.0f, 1.0f);
                }
            }
            size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            pixels[idx + 0] = 255u;
            pixels[idx + 1] = 255u;
            pixels[idx + 2] = 255u;
            pixels[idx + 3] = static_cast<uint8_t>(a * 255.0f + 0.5f);
        }
    }

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = kW;
    rd.Height = kH;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                &g_dx.pause_glow_alloc, IID_PPV_ARGS(&g_dx.pause_glow_tex));
    if (FAILED(hr)) return;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT nrows = 0;
    UINT64 row_sz = 0, total = 0;
    g_dx.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &nrows, &row_sz, &total);

    D3D12_RESOURCE_DESC up_rd{};
    up_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    up_rd.Width = total;
    up_rd.Height = 1;
    up_rd.DepthOrArraySize = 1;
    up_rd.MipLevels = 1;
    up_rd.SampleDesc.Count = 1;
    up_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12MA::ALLOCATION_DESC up_ad{};
    up_ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
    ID3D12Resource *up_buf = nullptr;
    D3D12MA::Allocation *up_alloc = nullptr;
    hr = g_dx.allocator->CreateResource(&up_ad, &up_rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                        &up_alloc, IID_PPV_ARGS(&up_buf));
    if (FAILED(hr)) {
        g_dx.pause_glow_tex->Release(); g_dx.pause_glow_tex = nullptr;
        g_dx.pause_glow_alloc->Release(); g_dx.pause_glow_alloc = nullptr;
        return;
    }

    uint8_t *mapped = nullptr;
    if (SUCCEEDED(up_buf->Map(0, nullptr, reinterpret_cast<void **>(&mapped)))) {
        for (UINT row = 0; row < kH; row++) {
            memcpy(mapped + fp.Offset + static_cast<size_t>(row) * fp.Footprint.RowPitch,
                   pixels.data() + static_cast<size_t>(row) * kW * 4u, kW * 4u);
        }
        up_buf->Unmap(0, nullptr);
    }

    dx_begin_frame_if_needed();
    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = g_dx.pause_glow_tex;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = up_buf;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = fp;
    g_dx.cmd->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    dx_transition(g_dx.pause_glow_tex, &st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx_flush_and_reopen_cmd();

    up_buf->Release();
    up_alloc->Release();

    imgui_srv_alloc(nullptr, &g_dx.pause_glow_srv_cpu, &g_dx.pause_glow_srv_gpu);
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_dx.pause_glow_tex, &srvd, g_dx.pause_glow_srv_cpu);
}

static void create_dummy_textures(void) {
    dx_begin_frame_if_needed();

    auto make_white = [](bool is_cube, ID3D12Resource **out_res, D3D12MA::Allocation **out_alloc, int *out_srv) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 1;
        rd.Height = 1;
        rd.DepthOrArraySize = is_cube ? 6 : 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;

        D3D12MA::ALLOCATION_DESC ad{};
        ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
        HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, out_alloc, IID_PPV_ARGS(out_res));
        if (FAILED(hr)) rt_fatal("create dummy texture failed");

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[6] = {};
        UINT nrows[6] = {};
        UINT64 row_sz[6] = {}, total = 0;
        UINT nsub = is_cube ? 6u : 1u;
        g_dx.device->GetCopyableFootprints(&rd, 0, nsub, 0, fp, nrows, row_sz, &total);

        uint8_t *cpu = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
        uint32_t off = 0;
        g_dx.frames[g_dx.frame_idx].geo_ring.alloc_slice(static_cast<uint32_t>(total), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &cpu, &gpu, &off);
        memset(cpu, 0xFF, static_cast<size_t>(total));

        for (UINT s = 0; s < nsub; s++) {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = *out_res;
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = s;

            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = g_dx.frames[g_dx.frame_idx].geo_ring.buf.Get();
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint = fp[s];
            src_loc.PlacedFootprint.Offset += off;
            g_dx.cmd->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        }
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
        dx_transition(*out_res, &st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        *out_srv = dx_alloc_srv_cpu_slot();
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (is_cube) {
            srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            srvd.TextureCube.MipLevels = 1;
        } else {
            srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MipLevels = 1;
        }
        g_dx.device->CreateShaderResourceView(*out_res, &srvd, dx_srv_cpu(*out_srv));
    };

    make_white(false, &g_dx.dummy_2d, &g_dx.dummy_2d_alloc, &g_dx.dummy_2d_srv);
    make_white(true, &g_dx.dummy_cube, &g_dx.dummy_cube_alloc, &g_dx.dummy_cube_srv);
    dx_flush_and_reopen_cmd();
}

void dx_init_core(void) {
    if (g_dx.initialized) return;
    rt_window_open();
    dx_upscaler_early_init();

    bool debug_enabled = false;
    if (getenv("SH3_DX12_DEBUG")) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            debug_enabled = true;
            rt_log("DX12 Debug Layer enabled");
        } else {
            rt_log("SH3_DX12_DEBUG requested, but DX12 Debug Layer (Graphics Tools) is unavailable; continuing normally");
        }
    }

    UINT factory_flags = debug_enabled ? DXGI_CREATE_FACTORY_DEBUG : 0;
    HRESULT hr = dx_upscaler_create_factory(factory_flags, &g_dx.factory);
    if (FAILED(hr) && factory_flags != 0) {
        rt_log("CreateDXGIFactory2(DEBUG) failed (hr=0x%08X); retrying without debug flag", static_cast<unsigned>(hr));
        hr = dx_upscaler_create_factory(0, &g_dx.factory);
    }
    if (FAILED(hr)) rt_fatal("CreateDXGIFactory2 failed (hr=0x%08X)", static_cast<unsigned>(hr));

    BOOL allow_tear = FALSE;
    if (SUCCEEDED(g_dx.factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tear, sizeof(allow_tear)))) {
        g_dx.tearing_supported = (allow_tear == TRUE);
    }

    if (!getenv("SH3_WARP")) {
        for (UINT i = 0; g_dx.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&g_dx.adapter)) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 desc{};
            g_dx.adapter->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { g_dx.adapter.Reset(); continue; }
            dx_upscaler_probe_adapter(g_dx.adapter.Get());
            if (SUCCEEDED(dx_upscaler_create_device(g_dx.adapter.Get(), &g_dx.device))) {
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, g_sh3_config.stats.adapter_name, sizeof(g_sh3_config.stats.adapter_name), nullptr, nullptr);
                break;
            }
            g_dx.adapter.Reset();
        }
    }
    if (!g_dx.device) {
        rt_log("No hardware DX12 GPU found; falling back to Microsoft WARP");
        hr = g_dx.factory->EnumWarpAdapter(IID_PPV_ARGS(&g_dx.adapter));
        if (FAILED(hr) || FAILED(D3D12CreateDevice(g_dx.adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_dx.device)))) {
            rt_fatal("D3D12CreateDevice failed on both hardware and WARP");
        }
        snprintf(g_sh3_config.stats.adapter_name, sizeof(g_sh3_config.stats.adapter_name), "Microsoft Basic Render Driver (WARP)");
    }
    rt_log("DirectX 12 Adapter: %s", g_sh3_config.stats.adapter_name);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = g_dx.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_dx.queue));
    if (FAILED(hr)) rt_fatal("CreateCommandQueue failed");

    dx_upscaler_post_device_init(g_dx.device.Get(), g_dx.queue.Get());

    D3D12MA::ALLOCATOR_DESC alloc_desc{};
    alloc_desc.pDevice = dx_upscaler_native_device();
    alloc_desc.pAdapter = g_dx.adapter.Get();
    hr = D3D12MA::CreateAllocator(&alloc_desc, &g_dx.allocator);
    if (FAILED(hr)) rt_fatal("D3D12MA::CreateAllocator failed (hr=0x%08X)", static_cast<unsigned>(hr));

    auto make_heap = [](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool shader_vis, ComPtr<ID3D12DescriptorHeap> &out) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = type;
        hd.NumDescriptors = count;
        hd.Flags = shader_vis ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HRESULT r = g_dx.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out));
        if (FAILED(r)) rt_fatal("CreateDescriptorHeap(type=%d, n=%u) failed (hr=0x%08X)", type, count, static_cast<unsigned>(r));
    };
    make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 512, false, g_dx.rtv_heap);
    make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 128, false, g_dx.dsv_heap);
    make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8192, false, g_dx.srv_cpu_heap);
    make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536, true, g_dx.srv_gpu_heap);
    make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, true, g_dx.sampler_heap);

    g_dx.rtv_inc = g_dx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_dx.dsv_inc = g_dx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    g_dx.srv_inc = g_dx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_dx.sampler_inc = g_dx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

    int ww = 1280, wh = 720;
    SDL_GetWindowSizeInPixels(rt_window, &ww, &wh);
    g_dx.sc_w = static_cast<uint32_t>(ww > 0 ? ww : 1280);
    g_dx.sc_h = static_cast<uint32_t>(wh > 0 ? wh : 720);

    HWND hwnd = static_cast<HWND>(rt_window_hwnd());
    hr = dx_upscaler_create_swapchain(hwnd, g_dx.sc_w, g_dx.sc_h, &g_dx.swapchain);
    if (FAILED(hr)) rt_fatal("CreateSwapChainForHwnd failed (hr=0x%08X)", static_cast<unsigned>(hr));
    g_dx.frame_idx = g_dx.swapchain->GetCurrentBackBufferIndex();
    create_swapchain_rtvs();

    hr = g_dx.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_dx.fence));
    if (FAILED(hr)) rt_fatal("CreateFence failed");
    g_dx.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    for (uint32_t i = 0; i < DX12_FRAMES; i++) {
        hr = g_dx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_dx.frames[i].cmd_alloc));
        if (FAILED(hr)) rt_fatal("CreateCommandAllocator failed");
        create_upload_ring(g_dx.frames[i].geo_ring, 64u << 20);
        create_upload_ring(g_dx.frames[i].cbv_ring, 32u << 20);
    }
    hr = g_dx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_dx.frames[0].cmd_alloc.Get(), nullptr, IID_PPV_ARGS(&g_dx.cmd));
    if (FAILED(hr)) rt_fatal("CreateCommandList failed");
    g_dx.cmd->Close();

    create_root_signatures_and_blit_pso();
    shader_init_cache();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    {
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.Fonts->AddFontDefault();

        ImFontConfig fcfg;
        fcfg.OversampleH = 2;
        fcfg.OversampleV = 2;
        fcfg.PixelSnapH = false;

        static const char *kSerifPaths[] = {
            "C:\\Windows\\Fonts\\times.ttf",
            "C:\\Windows\\Fonts\\pala.ttf",
            "C:\\Windows\\Fonts\\constan.ttf",
            "C:\\Windows\\Fonts\\georgia.ttf",
        };
        g_ui_serif_font = nullptr;
        for (const char *fp : kSerifPaths) {
            if (GetFileAttributesA(fp) != INVALID_FILE_ATTRIBUTES) {
                g_ui_serif_font = io.Fonts->AddFontFromFileTTF(fp, 38.0f, &fcfg);
                if (g_ui_serif_font) {
                    rt_log("Loaded SH3 Definitive Edition serif UI font: %s", fp);
                    break;
                }
            }
        }
        static const char *kSansPaths[] = {
            "C:\\Windows\\Fonts\\segoeui.ttf",
            "C:\\Windows\\Fonts\\arial.ttf",
        };
        g_ui_sans_font = nullptr;
        for (const char *fp : kSansPaths) {
            if (GetFileAttributesA(fp) != INVALID_FILE_ATTRIBUTES) {
                g_ui_sans_font = io.Fonts->AddFontFromFileTTF(fp, 22.0f, &fcfg);
                if (g_ui_sans_font) break;
            }
        }
    }
    {
        ImGuiStyle &st = ImGui::GetStyle();
        st.WindowRounding = 5.0f;
        st.FrameRounding = 3.0f;
        st.GrabRounding = 3.0f;
        st.ScrollbarRounding = 4.0f;
        st.WindowBorderSize = 1.0f;
        st.FramePadding = ImVec2(7.0f, 4.0f);
        st.ItemSpacing = ImVec2(8.0f, 5.0f);
        ImVec4 *c = st.Colors;
        c[ImGuiCol_WindowBg]        = ImVec4(0.06f, 0.05f, 0.05f, 0.92f);
        c[ImGuiCol_Border]          = ImVec4(0.45f, 0.24f, 0.18f, 0.65f);
        c[ImGuiCol_TitleBg]         = ImVec4(0.14f, 0.07f, 0.06f, 0.95f);
        c[ImGuiCol_TitleBgActive]   = ImVec4(0.36f, 0.12f, 0.10f, 0.98f);
        c[ImGuiCol_Header]          = ImVec4(0.28f, 0.11f, 0.09f, 0.78f);
        c[ImGuiCol_HeaderHovered]   = ImVec4(0.48f, 0.16f, 0.13f, 0.90f);
        c[ImGuiCol_HeaderActive]    = ImVec4(0.58f, 0.19f, 0.14f, 1.00f);
        c[ImGuiCol_Button]          = ImVec4(0.32f, 0.12f, 0.10f, 0.85f);
        c[ImGuiCol_ButtonHovered]   = ImVec4(0.54f, 0.18f, 0.14f, 0.95f);
        c[ImGuiCol_ButtonActive]    = ImVec4(0.66f, 0.21f, 0.15f, 1.00f);
        c[ImGuiCol_FrameBg]         = ImVec4(0.13f, 0.10f, 0.09f, 0.88f);
        c[ImGuiCol_FrameBgHovered]  = ImVec4(0.24f, 0.14f, 0.12f, 0.92f);
        c[ImGuiCol_FrameBgActive]   = ImVec4(0.32f, 0.16f, 0.13f, 0.98f);
        c[ImGuiCol_CheckMark]       = ImVec4(0.92f, 0.56f, 0.34f, 1.00f);
        c[ImGuiCol_SliderGrab]      = ImVec4(0.76f, 0.32f, 0.22f, 0.95f);
        c[ImGuiCol_SliderGrabActive]= ImVec4(0.92f, 0.44f, 0.28f, 1.00f);
        c[ImGuiCol_Separator]       = ImVec4(0.42f, 0.22f, 0.17f, 0.55f);
        c[ImGuiCol_Text]            = ImVec4(0.93f, 0.89f, 0.83f, 1.00f);
    }
    ImGui_ImplSDL3_InitForD3D(rt_window);
    ImGui_ImplDX12_InitInfo init_info{};
    init_info.Device = g_dx.device.Get();
    init_info.CommandQueue = g_dx.queue.Get();
    init_info.NumFramesInFlight = static_cast<int>(DX12_FRAMES);
    init_info.RTVFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    init_info.SrvDescriptorHeap = g_dx.srv_gpu_heap.Get();
    init_info.SrvDescriptorAllocFn = imgui_srv_alloc;
    init_info.SrvDescriptorFreeFn = imgui_srv_free;
    ImGui_ImplDX12_Init(&init_info);
    rt_set_imgui_sdl_ready(true);

    g_dx.initialized = true;
    g_sh3_config.show_overlay = false;
    create_dummy_textures();
    load_pause_logo_texture();
    create_pause_glow_texture();
    dx_rt_init();
    dx_aa_init();
    rt_log("DirectX 12 Milestone 2A ready (swapchain %ux%u, %u frames-in-flight)",
           g_dx.sc_w, g_dx.sc_h, DX12_FRAMES);
}

void d3d12_shutdown(void) {
    if (!g_dx.initialized) return;
    dx_flush_gpu();
    rt_set_imgui_sdl_ready(false);
    ImGui_ImplDX12_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    shader_shutdown();
    dx_rt_shutdown();
    dx_aa_shutdown();
    dx_upscaler_shutdown();
    auto release_ma = [](ID3D12Resource *&res, D3D12MA::Allocation *&alloc) {
        if (res) { res->Release(); res = nullptr; }
        if (alloc) { alloc->Release(); alloc = nullptr; }
    };
    release_ma(g_dx.dummy_2d, g_dx.dummy_2d_alloc);
    release_ma(g_dx.dummy_cube, g_dx.dummy_cube_alloc);
    release_ma(g_dx.front_tex, g_dx.front_alloc);
    release_ma(g_dx.spare_ds, g_dx.spare_ds_alloc);
    release_ma(g_dx.mvec_rt, g_dx.mvec_rt_alloc);
    release_ma(g_dx.pause_rt, g_dx.pause_rt_alloc);
    release_ma(g_dx.world_snap_rt, g_dx.world_snap_alloc);
    release_ma(g_dx.inv_portrait_rt, g_dx.inv_portrait_alloc);
    release_ma(g_dx.pause_logo_tex, g_dx.pause_logo_alloc);
    release_ma(g_dx.title_bg_tex, g_dx.title_bg_alloc);
    release_ma(g_dx.options_bg_tex, g_dx.options_bg_alloc);
    release_ma(g_dx.save_bg_tex, g_dx.save_bg_alloc);
    release_ma(g_dx.save_portrait_tex, g_dx.save_portrait_alloc);
    release_ma(g_dx.xbox_ctrl_tex, g_dx.xbox_ctrl_alloc);
    release_ma(g_dx.ps_ctrl_tex, g_dx.ps_ctrl_alloc);
    release_ma(g_dx.boot_konami_tex, g_dx.boot_konami_alloc);
    release_ma(g_dx.boot_kcet_tex, g_dx.boot_kcet_alloc);
    release_ma(g_dx.boot_definitive_tex, g_dx.boot_definitive_alloc);
    release_ma(g_dx.warning_bg_tex, g_dx.warning_bg_alloc);
    release_ma(g_dx.pause_glow_tex, g_dx.pause_glow_alloc);
    drain_completed_deferred(true);
    for (uint32_t i = 0; i < DX12_FRAMES; i++) {
        g_dx.frames[i].geo_ring.buf.Reset();
        if (g_dx.frames[i].geo_ring.alloc) { g_dx.frames[i].geo_ring.alloc->Release(); g_dx.frames[i].geo_ring.alloc = nullptr; }
        g_dx.frames[i].cbv_ring.buf.Reset();
        if (g_dx.frames[i].cbv_ring.alloc) { g_dx.frames[i].cbv_ring.alloc->Release(); g_dx.frames[i].cbv_ring.alloc = nullptr; }
    }
    if (g_dx.allocator) { g_dx.allocator->Release(); g_dx.allocator = nullptr; }
    if (g_dx.fence_event) { CloseHandle(g_dx.fence_event); g_dx.fence_event = nullptr; }
    g_dx.initialized = false;
}

static void ensure_spare_depth(uint32_t w, uint32_t h) {
    if (g_dx.spare_ds && g_dx.spare_ds_w >= w && g_dx.spare_ds_h >= h) return;
    if (g_dx.spare_ds) {
        dx_defer_release({g_dx.spare_ds, g_dx.spare_ds_alloc, -1, g_dx.spare_ds_dsv, g_dx.spare_ds_srv});
        g_dx.spare_ds = nullptr;
        g_dx.spare_ds_alloc = nullptr;
        g_dx.spare_ds_dsv = -1;
        g_dx.spare_ds_srv = -1;
    }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    cv.DepthStencil.Depth = 1.0f;
    cv.DepthStencil.Stencil = 0;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, &g_dx.spare_ds_alloc, IID_PPV_ARGS(&g_dx.spare_ds));
    if (FAILED(hr)) rt_fatal("create spare depth (%ux%u) failed", w, h);
    g_dx.spare_ds_w = w;
    g_dx.spare_ds_h = h;
    g_dx.spare_ds_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    g_dx.spare_ds_dsv = dx_alloc_dsv_slot();
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
    dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g_dx.device->CreateDepthStencilView(g_dx.spare_ds, &dsvd, dx_dsv_cpu(g_dx.spare_ds_dsv));
    g_dx.spare_ds_srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_dx.spare_ds, &srvd, dx_srv_cpu(g_dx.spare_ds_srv));
}

void dx_bind_render_targets(void) {
    dx_begin_frame_if_needed();
    DxRes *rt = res_of(g_dev->rt);
    DxRes *ds = res_of(g_dev->ds);
    if (!rt) return;

    bool main_scene = (ds != nullptr && is_main_scene_rt(rt, ds));
    if (!main_scene) {
        dx_aa_resolve_msaa_if_needed();
    }

    res_ensure_gpu(rt->parent ? rt->parent : rt);
    D3D12_RESOURCE_STATES *rt_st = nullptr;
    ID3D12Resource *rt_gpu = res_gpu_resource(rt, &rt_st);
    dx_transition(rt_gpu, rt_st, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = res_get_rtv(rt);

    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    bool has_ds = false;
    g_dx.using_spare_ds = false;
    if (ds) {
        if (ds->w < rt->w || ds->h < rt->h) {
            ensure_spare_depth(std::max(ds->w, rt->w), std::max(ds->h, rt->h));
            dx_transition(g_dx.spare_ds, &g_dx.spare_ds_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            dsv = dx_dsv_cpu(g_dx.spare_ds_dsv);
            g_dx.using_spare_ds = true;
            has_ds = true;
        } else {
            res_ensure_gpu(ds->parent ? ds->parent : ds);
            D3D12_RESOURCE_STATES *ds_st = nullptr;
            ID3D12Resource *ds_gpu = res_gpu_resource(ds, &ds_st);
            dx_transition(ds_gpu, ds_st, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            dsv = res_get_dsv(ds);
            has_ds = true;
        }
    }

    bool bind_mvec = false;
    if (has_ds && main_scene) {
        g_dx.scene_color_res = rt->parent ? rt->parent : rt;
        g_dx.scene_color_serial = g_dx.frame_serial;
        g_dx.scene_depth_res = ds;
        g_dx.scene_depth_is_spare = g_dx.using_spare_ds;
        g_dx.scene_depth_serial = g_dx.frame_serial;
        if (dx_mvec_pass_enabled()) {
            ensure_mvec_rt(rt->w, rt->h);
            if (g_dx.mvec_rt) {
                bind_mvec = true;
            }
        }
        D3D12_CPU_DESCRIPTOR_HANDLE ms_rtv0{}, ms_rtv1{}, ms_dsv{};
        if (dx_aa_try_bind_msaa(rt, ds, bind_mvec, &ms_rtv0, &ms_rtv1, &ms_dsv)) {
            if (bind_mvec && ms_rtv1.ptr != 0) {
                D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {ms_rtv0, ms_rtv1};
                g_dx.cmd->OMSetRenderTargets(2, rtvs, FALSE, &ms_dsv);
                g_dx.mvec_rt_bound = true;
            } else {
                g_dx.cmd->OMSetRenderTargets(1, &ms_rtv0, FALSE, &ms_dsv);
                g_dx.mvec_rt_bound = false;
            }
            g_dx.bound_rt = rt;
            g_dx.bound_ds = ds;
            g_dx.rt_dirty = false;
            return;
        }
        if (bind_mvec && g_dx.mvec_rt) {
            dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (g_dx.mvec_cleared_serial != g_dx.frame_serial) {
                const float mv_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                g_dx.cmd->ClearRenderTargetView(dx_rtv_cpu(g_dx.mvec_rt_rtv), mv_zero, 0, nullptr);
                g_dx.mvec_cleared_serial = g_dx.frame_serial;
            }
        }
    }

    if (bind_mvec) {
        D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {rtv, dx_rtv_cpu(g_dx.mvec_rt_rtv)};
        g_dx.cmd->OMSetRenderTargets(2, rtvs, FALSE, has_ds ? &dsv : nullptr);
        g_dx.mvec_rt_bound = true;
    } else {
        g_dx.cmd->OMSetRenderTargets(1, &rtv, FALSE, has_ds ? &dsv : nullptr);
        g_dx.mvec_rt_bound = false;
    }
    g_dx.bound_rt = rt;
    g_dx.bound_ds = ds;
    g_dx.rt_dirty = false;
}

void dx_apply_viewport(void) {
    D3D12_VIEWPORT vp{};
    vp.TopLeftX = g_dev->vp_x;
    vp.TopLeftY = g_dev->vp_y;
    vp.Width = g_dev->vp_w > 0.0f ? g_dev->vp_w : 1.0f;
    vp.Height = g_dev->vp_h > 0.0f ? g_dev->vp_h : 1.0f;
    vp.MinDepth = g_dev->vp_minz;
    vp.MaxDepth = g_dev->vp_maxz;
    g_dx.cmd->RSSetViewports(1, &vp);

    D3D12_RECT sc{};
    sc.left = static_cast<LONG>(g_dev->vp_x);
    sc.top = static_cast<LONG>(g_dev->vp_y);
    sc.right = static_cast<LONG>(g_dev->vp_x + vp.Width);
    sc.bottom = static_cast<LONG>(g_dev->vp_y + vp.Height);
    g_dx.cmd->RSSetScissorRects(1, &sc);
}

void dx_clear_targets(uint32_t nrects, uint32_t rects_va, uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    dx_bind_render_targets();
    DxRes *rt = g_dx.bound_rt;
    DxRes *ds = g_dx.bound_ds;

    std::vector<D3D12_RECT> rects;
    if (nrects && rects_va) {
        rects.resize(nrects);
        for (uint32_t i = 0; i < nrects; i++) {
            const int32_t *r = static_cast<const int32_t *>(GPTR(rects_va + 16u * i));
            rects[i] = {r[0], r[1], r[2], r[3]};
        }
    } else if (rt && (g_dev->vp_x > 0 || g_dev->vp_y > 0 ||
                      static_cast<uint32_t>(g_dev->vp_w) < rt->w || static_cast<uint32_t>(g_dev->vp_h) < rt->h)) {
        D3D12_RECT vp_r{
            static_cast<LONG>(g_dev->vp_x),
            static_cast<LONG>(g_dev->vp_y),
            static_cast<LONG>(g_dev->vp_x + g_dev->vp_w),
            static_cast<LONG>(g_dev->vp_y + g_dev->vp_h),
        };
        rects.push_back(vp_r);
    }

    const UINT nr = static_cast<UINT>(rects.size());
    const D3D12_RECT *pr = nr ? rects.data() : nullptr;

    float rgba[4] = {
        ((color >> 16) & 255u) / 255.0f,
        ((color >> 8) & 255u) / 255.0f,
        (color & 255u) / 255.0f,
        ((color >> 24) & 255u) / 255.0f,
    };

    if (dx_aa_is_msaa_bound()) {
        dx_aa_clear_msaa(flags, rgba, z, static_cast<uint8_t>(stencil & 0xFFu), nr, pr);
        if ((flags & 2u) && g_dx.mvec_rt_bound) {
            g_dx.mvec_cleared_serial = g_dx.frame_serial;
        }
    } else {
        if ((flags & 1u) && rt) {
            g_dx.cmd->ClearRenderTargetView(res_get_rtv(rt), rgba, nr, pr);
        }
        D3D12_CLEAR_FLAGS dcf = static_cast<D3D12_CLEAR_FLAGS>(0);
        if ((flags & 2u) && ds) dcf |= D3D12_CLEAR_FLAG_DEPTH;
        if ((flags & 4u) && ds) dcf |= D3D12_CLEAR_FLAG_STENCIL;
        if (dcf != 0) {
            D3D12_CPU_DESCRIPTOR_HANDLE dsv = g_dx.using_spare_ds ? dx_dsv_cpu(g_dx.spare_ds_dsv) : res_get_dsv(ds);
            g_dx.cmd->ClearDepthStencilView(dsv, dcf, z, static_cast<UINT8>(stencil & 0xFFu), nr, pr);
            if ((flags & 2u) && g_dx.mvec_rt_bound && g_dx.mvec_rt) {
                const float mv_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                g_dx.cmd->ClearRenderTargetView(dx_rtv_cpu(g_dx.mvec_rt_rtv), mv_zero, nr, pr);
                g_dx.mvec_cleared_serial = g_dx.frame_serial;
            }
        }
    }

    if ((flags & 1u) && rt && rt == res_of(g_dev->backbuffer) && modern_inventory_blur_strength() > 0.0005f) {
        dx_draw_inventory_backdrop_to_bb(rt, true);
    }
}

static void render_imgui_overlay(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_hud_wants_frame()) return;

    ImGui_ImplDX12_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    modern_render_hud(vp_x, vp_y, vp_w, vp_h);

    ImGui::Render();
    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);
    D3D12_VIEWPORT full_vp{0.0f, 0.0f, static_cast<float>(g_dx.sc_w), static_cast<float>(g_dx.sc_h), 0.0f, 1.0f};
    D3D12_RECT full_sc{0, 0, static_cast<LONG>(g_dx.sc_w), static_cast<LONG>(g_dx.sc_h)};
    g_dx.cmd->RSSetViewports(1, &full_vp);
    g_dx.cmd->RSSetScissorRects(1, &full_sc);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_dx.cmd.Get());
}

static void capture_swapchain_ppm(ID3D12Resource *sc_res, D3D12_RESOURCE_STATES *sc_state,
                                  uint32_t w, uint32_t h, const char *path) {
    D3D12_RESOURCE_DESC rd = sc_res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT nrows = 0;
    UINT64 row_sz = 0, total = 0;
    g_dx.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &nrows, &row_sz, &total);

    D3D12_RESOURCE_DESC rbd{};
    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = total;
    rbd.Height = 1;
    rbd.DepthOrArraySize = 1;
    rbd.MipLevels = 1;
    rbd.SampleDesc.Count = 1;
    rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> rb_buf;
    D3D12MA::Allocation *rb_alloc = nullptr;
    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_READBACK;
    if (FAILED(g_dx.allocator->CreateResource(&ad, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, &rb_alloc, IID_PPV_ARGS(&rb_buf)))) {
        return;
    }

    D3D12_RESOURCE_STATES prev = *sc_state;
    dx_transition(sc_res, sc_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = sc_res;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = rb_buf.Get();
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint = fp;
    g_dx.cmd->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    dx_transition(sc_res, sc_state, prev);

    dx_flush_and_reopen_cmd();

    uint8_t *mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(total)};
    if (SUCCEEDED(rb_buf->Map(0, &range, reinterpret_cast<void **>(&mapped)))) {
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6 %u %u 255\n", w, h);
            std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3u);
            for (uint32_t y = 0; y < h; y++) {
                const uint8_t *row = mapped + static_cast<size_t>(y) * fp.Footprint.RowPitch;
                uint8_t *out = rgb.data() + static_cast<size_t>(y) * w * 3u;
                for (uint32_t x = 0; x < w; x++) {
                    out[3 * x + 0] = row[4 * x + 0];
                    out[3 * x + 1] = row[4 * x + 1];
                    out[3 * x + 2] = row[4 * x + 2];
                }
            }
            fwrite(rgb.data(), 1, rgb.size(), f);
            fclose(f);
            rt_log("Saved DX12 swapchain screenshot -> %s", path);
        }
        D3D12_RANGE no_write{0, 0};
        rb_buf->Unmap(0, &no_write);
    }
    rb_buf.Reset();
    rb_alloc->Release();
}

void dx_present_frame(void) {
    dx_begin_frame_if_needed();

    static Uint64 fps_t0 = 0;
    static uint32_t fps_frames = 0;
    fps_frames++;
    Uint64 now = SDL_GetTicks();
    if (!fps_t0) fps_t0 = now;
    if (now - fps_t0 >= 500) {
        g_sh3_config.stats.fps = static_cast<float>(fps_frames) * 1000.0f / static_cast<float>(now - fps_t0);
        fps_t0 = now;
        fps_frames = 0;
    }
    rt_frame++;
    g_sh3_config.stats.frame_count = static_cast<uint32_t>(rt_frame);
    g_sh3_config.stats.draw_calls = g_dx.cur_draws;
    g_sh3_config.stats.triangles = g_dx.cur_tris;
    g_sh3_config.stats.active_textures = res_active_texture_count();
    g_sh3_config.stats.guest_heap_mb = rt_heap_used() >> 20;
    g_dx.cur_draws = 0;
    g_dx.cur_tris = 0;

    dx_aa_resolve_msaa_if_needed();
    res_snapshot_front();

    DxRes *bb = res_of(g_dev->backbuffer);
    ID3D12Resource *sc_res = g_dx.sc_buffers[g_dx.frame_idx].Get();
    D3D12_RESOURCE_STATES sc_state = D3D12_RESOURCE_STATE_PRESENT;
    dx_transition(sc_res, &sc_state, D3D12_RESOURCE_STATE_RENDER_TARGET);

    D3D12_CPU_DESCRIPTOR_HANDLE sc_rtv = g_dx.sc_rtvs[g_dx.frame_idx];
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    g_dx.cmd->OMSetRenderTargets(1, &sc_rtv, FALSE, nullptr);
    g_dx.cmd->ClearRenderTargetView(sc_rtv, black, 0, nullptr);

    float vp_x = 0.0f, vp_y = 0.0f;
    float vp_w = static_cast<float>(g_dx.sc_w);
    float vp_h = static_cast<float>(g_dx.sc_h);
    float blit_consts[12] = {
        0.0f, g_sh3_config.dx12_exposure, g_sh3_config.dx12_contrast, g_sh3_config.dx12_saturation,
        g_sh3_config.dx12_sharpen, g_sh3_config.dx12_vignette, 0.0f, 0.0f,
        g_sh3_config.dx12_gamma, 0.0f, 0.0f, 0.0f,
    };

    if (bb) {
        res_ensure_gpu(bb);
        D3D12_RESOURCE_STATES *bb_st = nullptr;
        ID3D12Resource *bb_gpu = res_gpu_resource(bb, &bb_st);

        if (bb_gpu && modern_can_snapshot_world_bg() && bb->w > 0 && bb->h > 0 &&
            g_dx.scene_color_serial == g_dx.frame_serial) {
            ensure_world_snap_rt(bb->w, bb->h, bb->dxgi_fmt);
            if (g_dx.world_snap_rt) {
                dx_transition(bb_gpu, bb_st, D3D12_RESOURCE_STATE_COPY_SOURCE);
                dx_transition(g_dx.world_snap_rt, &g_dx.world_snap_state, D3D12_RESOURCE_STATE_COPY_DEST);
                g_dx.cmd->CopyResource(g_dx.world_snap_rt, bb_gpu);
                dx_transition(g_dx.world_snap_rt, &g_dx.world_snap_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                g_dx.world_snap_valid = true;
            }
        }

        dx_transition(bb_gpu, bb_st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        uint32_t srv_slot = dx_alloc_frame_srv_block(1);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(srv_slot), dx_srv_cpu(bb->srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        if (!g_sh3_config.widescreen_override && bb->w > 0 && bb->h > 0) {
            float scale = std::min(vp_w / static_cast<float>(bb->w), vp_h / static_cast<float>(bb->h));
            vp_w = static_cast<float>(bb->w) * scale;
            vp_h = static_cast<float>(bb->h) * scale;
            vp_x = (static_cast<float>(g_dx.sc_w) - vp_w) * 0.5f;
            vp_y = (static_cast<float>(g_dx.sc_h) - vp_h) * 0.5f;
        }

        bool inv_pregraded = (modern_inventory_blur_strength() > 0.0005f && g_dx.world_snap_valid);
        blit_consts[0] = (g_sh3_config.dx12_postprocess && !inv_pregraded) ? 1.0f : 0.0f;
        blit_consts[6] = bb->w > 0 ? (1.0f / static_cast<float>(bb->w)) : 0.0f;
        blit_consts[7] = bb->h > 0 ? (1.0f / static_cast<float>(bb->h)) : 0.0f;

        float pause_fx = modern_pause_blur_strength();
        if (pause_fx > 0.0005f && g_dx.pause_blur_pso) {
            ensure_pause_rt(g_dx.sc_w, g_dx.sc_h);
        }
        if (pause_fx > 0.0005f && g_dx.pause_blur_pso && g_dx.pause_rt) {
            float blur_px = 2.05f * (vp_h / 1080.0f) * pause_fx;
            float step_u = (vp_w > 1.0f) ? (blur_px / vp_w) : 0.0f;
            float step_v = (vp_h > 1.0f) ? (blur_px / vp_h) : 0.0f;

            dx_transition(g_dx.pause_rt, &g_dx.pause_rt_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_CPU_DESCRIPTOR_HANDLE prtv = dx_rtv_cpu(g_dx.pause_rt_rtv);
            g_dx.cmd->OMSetRenderTargets(1, &prtv, FALSE, nullptr);
            D3D12_VIEWPORT pvp{0.0f, 0.0f, static_cast<float>(g_dx.pause_rt_w), static_cast<float>(g_dx.pause_rt_h), 0.0f, 1.0f};
            D3D12_RECT psc{0, 0, static_cast<LONG>(g_dx.pause_rt_w), static_cast<LONG>(g_dx.pause_rt_h)};
            g_dx.cmd->RSSetViewports(1, &pvp);
            g_dx.cmd->RSSetScissorRects(1, &psc);
            g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
            g_dx.cmd->SetPipelineState(g_dx.pause_blur_pso.Get());
            g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(srv_slot));
            float p1_consts[8] = {
                step_u, 0.0f, pause_fx, 0.0f,
                g_sh3_config.dx12_postprocess ? 1.0f : 0.0f,
                g_sh3_config.dx12_exposure,
                g_sh3_config.dx12_contrast,
                g_sh3_config.dx12_saturation,
            };
            g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, p1_consts, 0);
            g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_dx.cmd->DrawInstanced(3, 1, 0, 0);

            dx_transition(g_dx.pause_rt, &g_dx.pause_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            g_dx.cmd->OMSetRenderTargets(1, &sc_rtv, FALSE, nullptr);
            D3D12_VIEWPORT vp{vp_x, vp_y, vp_w, vp_h, 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, static_cast<LONG>(g_dx.sc_w), static_cast<LONG>(g_dx.sc_h)};
            g_dx.cmd->RSSetViewports(1, &vp);
            g_dx.cmd->RSSetScissorRects(1, &sc);
            uint32_t srv_slot2 = dx_alloc_frame_srv_block(1);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(srv_slot2), dx_srv_cpu(g_dx.pause_rt_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
            g_dx.cmd->SetPipelineState(g_dx.pause_blur_pso.Get());
            g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(srv_slot2));
            float p2_consts[8] = {
                0.0f, step_v, pause_fx, 1.0f,
                g_sh3_config.dx12_postprocess ? g_sh3_config.dx12_vignette : 0.0f,
                g_sh3_config.dx12_gamma, 0.0f, 0.0f,
            };
            g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, p2_consts, 0);
            g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_dx.cmd->DrawInstanced(3, 1, 0, 0);
        } else if (g_sh3_config.dx12_mvec_debug > 0 && g_dx.mvec_debug_pso) {
            bool has_mv = (g_dx.mvec_rt != nullptr && g_dx.mvec_written_serial == g_dx.frame_serial);
            if (has_mv) {
                dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            int depth_srv_slot = g_dx.dummy_2d_srv;
            bool has_depth = false;
            if (g_sh3_config.dx12_mvec_debug == 4 && g_dx.scene_depth_serial == g_dx.frame_serial) {
                if (g_dx.scene_depth_is_spare && g_dx.spare_ds && g_dx.spare_ds_srv >= 0) {
                    dx_transition(g_dx.spare_ds, &g_dx.spare_ds_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    depth_srv_slot = g_dx.spare_ds_srv;
                    has_depth = true;
                } else if (g_dx.scene_depth_res) {
                    DxRes *ds_owner = g_dx.scene_depth_res->parent ? g_dx.scene_depth_res->parent : g_dx.scene_depth_res;
                    if (ds_owner->gpu_res && ds_owner->srv_cpu_slot >= 0) {
                        dx_transition(ds_owner->gpu_res, &ds_owner->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        depth_srv_slot = ds_owner->srv_cpu_slot;
                        has_depth = true;
                    }
                }
            }
            uint32_t dbg_srvs = dx_alloc_frame_srv_block(3);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(dbg_srvs + 0), dx_srv_cpu(bb->srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(dbg_srvs + 1), dx_srv_cpu(has_mv ? g_dx.mvec_rt_srv : g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(dbg_srvs + 2), dx_srv_cpu(depth_srv_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            D3D12_VIEWPORT vp{vp_x, vp_y, vp_w, vp_h, 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, static_cast<LONG>(g_dx.sc_w), static_cast<LONG>(g_dx.sc_h)};
            g_dx.cmd->RSSetViewports(1, &vp);
            g_dx.cmd->RSSetScissorRects(1, &sc);
            g_dx.cmd->SetGraphicsRootSignature(g_dx.mvec_debug_rs.Get());
            g_dx.cmd->SetPipelineState(g_dx.mvec_debug_pso.Get());
            g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(dbg_srvs));
            float dbg_consts[8] = {
                static_cast<float>(g_sh3_config.dx12_mvec_debug),
                g_sh3_config.dx12_mvec_debug_scale,
                g_dx.temporal.cam_near,
                g_dx.temporal.cam_far,
                g_sh3_config.dx12_gamma,
                0.5f,
                has_mv ? 1.0f : 0.0f,
                has_depth ? 1.0f : 0.0f,
            };
            g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, dbg_consts, 0);
            g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_dx.cmd->DrawInstanced(3, 1, 0, 0);
        } else {
            uint32_t final_srv = srv_slot;
            if (!modern_title_active() && !modern_options_active() &&
                !modern_saveload_active() && !modern_boot_splash_active()) {
                int aa_srv = dx_aa_apply_post_aa(bb->srv_cpu_slot, bb->w, bb->h);
                if (aa_srv != bb->srv_cpu_slot) {
                    g_dx.cmd->OMSetRenderTargets(1, &sc_rtv, FALSE, nullptr);
                    final_srv = dx_alloc_frame_srv_block(1);
                    g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(final_srv), dx_srv_cpu(aa_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
            }
            D3D12_VIEWPORT vp{vp_x, vp_y, vp_w, vp_h, 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, static_cast<LONG>(g_dx.sc_w), static_cast<LONG>(g_dx.sc_h)};
            g_dx.cmd->RSSetViewports(1, &vp);
            g_dx.cmd->RSSetScissorRects(1, &sc);
            g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
            g_dx.cmd->SetPipelineState(g_dx.blit_pso.Get());
            g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(final_srv));
            g_dx.cmd->SetGraphicsRoot32BitConstants(1, 12, blit_consts, 0);
            g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_dx.cmd->DrawInstanced(3, 1, 0, 0);
        }
    }

    render_imgui_overlay(vp_x, vp_y, vp_w, vp_h);
    dx_upscaler_prepare_present(vp_x, vp_y, vp_w, vp_h, blit_consts);
    dx_temporal_end_frame();
    rt_update_cursor_visibility();

    if (const char *shot_dir = getenv("SH3_SHOT")) {
        const char *every_s = getenv("SH3_SHOT_EVERY");
        int every = every_s ? atoi(every_s) : 60;
        if (every < 1) every = 60;
        if (rt_frame == 1 || rt_frame == 30 || rt_frame == 60 || (rt_frame % every) == 0) {
            char path[512];
            snprintf(path, sizeof(path), "%s\\frame_%05d.ppm", shot_dir, rt_frame);
            capture_swapchain_ppm(sc_res, &sc_state, g_dx.sc_w, g_dx.sc_h, path);
        }
    }

    dx_transition(sc_res, &sc_state, D3D12_RESOURCE_STATE_PRESENT);
    HRESULT hr = g_dx.cmd->Close();
    if (FAILED(hr)) rt_fatal("DX12 cmd->Close failed on Present (hr=0x%08X)", static_cast<unsigned>(hr));
    ID3D12CommandList *lists[1] = {g_dx.cmd.Get()};
    g_dx.queue->ExecuteCommandLists(1, lists);
    if (getenv("SH3_FLUSH_EACH")) {
        rt_log("DIAG Present frame=%d frame_idx=%u cur_bb=%u bb=%p(%ux%u st=%u) front_st=%u sc=%ux%u",
               rt_frame, g_dx.frame_idx, g_dx.swapchain->GetCurrentBackBufferIndex(),
               static_cast<void *>(bb), bb ? bb->w : 0, bb ? bb->h : 0, bb ? static_cast<unsigned>(bb->cur_state) : 0,
               static_cast<unsigned>(g_dx.front_state), g_dx.sc_w, g_dx.sc_h);
        dx_flush_gpu();
        rt_log("DIAG Present cmdlist flushed OK! Calling SwapChain::Present...");
    }

    UINT sync = g_sh3_config.vsync ? 1u : 0u;
    if (dx_upscaler_force_vsync_off()) sync = 0u;
    UINT flags = (sync == 0u && g_dx.tearing_supported) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    dx_upscaler_pre_present();
    hr = g_dx.swapchain->Present(sync, flags);
    if (hr == DXGI_ERROR_INVALID_CALL && flags != 0u) {
        hr = g_dx.swapchain->Present(sync, 0u);
    }
    dx_upscaler_post_present();
    if (FAILED(hr)) {
        rt_fatal("DX12 SwapChain::Present failed (hr=0x%08X, removed=0x%08X, frame=%d)",
                 static_cast<unsigned>(hr), static_cast<unsigned>(g_dx.device->GetDeviceRemovedReason()), rt_frame);
    }

    uint64_t fv = g_dx.next_fence++;
    g_dx.queue->Signal(g_dx.fence.Get(), fv);
    g_dx.frames[g_dx.frame_idx].fence_value = fv;
    g_dx.in_frame = false;
    g_dx.frame_serial++;

    rt_pump_events();
    uint32_t nw = 0, nh = 0;
    if (rt_window_resized(&nw, &nh)) {
        resize_swapchain(nw, nh);
    }
    dx_upscaler_sync_swapchain_if_needed();
    g_dx.frame_idx = g_dx.swapchain->GetCurrentBackBufferIndex();

    if (const char *exit_at = getenv("SH3_EXIT_AFTER_FRAMES")) {
        if (rt_frame >= atoi(exit_at)) {
            rt_log("SH3_EXIT_AFTER_FRAMES=%d reached cleanly, exiting.", rt_frame);
            d3d12_shutdown();
            ExitProcess(0);
        }
    }
}

struct StateMask {
    uint8_t rs[RS_COUNT], tss[MAX_STAGES][TSS_COUNT], xf[14], vsc[96], psc[8], material;
    uint8_t light[8], light_on[8], tex[MAX_STAGES], stream[16], ib, vs, ps, vp;
};
static StateMask *g_rec_mask = nullptr;
#define MARK(f) do { if (g_rec_mask) g_rec_mask->f = 1; } while (0)

static float f32_bits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t u32_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static void put_mode(uint32_t m, uint32_t i, uint32_t fmt) {
    uint32_t n = 0;
    const Sh3DisplayMode *modes = rt_get_display_modes(&n);
    uint32_t idx = (n && i < n) ? i : (n ? n - 1 : 0);
    MEM32(m + 0) = n ? modes[idx].w : rt_res_w;
    MEM32(m + 4) = n ? modes[idx].h : rt_res_h;
    MEM32(m + 8) = n ? modes[idx].hz : 60u;
    MEM32(m + 12) = fmt;
}

static void fill_caps(uint32_t c) {
    memset(GPTR(c), 0, 212);
    uint32_t v[53] = {};
    v[0] = 1;
    v[2] = 0x20000u;
    v[3] = 0x600A0000u;
    v[5] = 0x80000003u;
    v[7] = 0x001966D0u;
    v[8] = 0x00000DFEu;
    v[9] = 0x0033E191u;
    v[10] = v[13] = 0xFFu;
    v[11] = v[12] = 0x1FFFu;
    v[14] = 0x00084208u;
    v[15] = 0x0001CCCdu;
    v[16] = v[17] = v[18] = 0x03030700u;
    v[19] = v[20] = v[21] = 0x1Fu;
    v[22] = v[23] = 4096;
    v[24] = 512;
    v[25] = 8192;
    v[26] = 4096;
    v[27] = 8;
    v[28] = u32_bits(1e10f);
    v[29] = u32_bits(-1e8f); v[30] = u32_bits(-1e8f); v[31] = u32_bits(1e8f); v[32] = u32_bits(1e8f);
    v[34] = 0xFFu;
    v[35] = 8u | 0x80000u;
    v[36] = 0x3FFFFFFu;
    v[37] = 8;
    v[38] = 4;
    v[39] = 0x7Bu;
    v[40] = 8;
    v[41] = 6;
    v[42] = 4;
    v[44] = u32_bits(64.0f);
    v[45] = v[46] = 0xFFFFFu;
    v[47] = 16;
    v[48] = 256;
    v[49] = 0xFFFE0101u;
    v[50] = 96;
    v[51] = 0xFFFF0101u;
    v[52] = u32_bits(8.0f);
    memcpy(GPTR(c), v, 212);
}

SH3_METHOD(d3d_AddRef, 1) { return 1; }
SH3_METHOD(d3d_Release, 1) { return 0; }
SH3_METHOD(d3d_GetAdapterCount, 1) { return 1; }
SH3_METHOD(d3d_GetAdapterIdentifier, 4) {
    uint32_t id = ARG(3);
    memset(GPTR(id), 0, 1068);
    strcpy(static_cast<char *>(GPTR(id)), "sh3_recomp_dx12");
    strcpy(static_cast<char *>(GPTR(id + 512)), "DirectX 12");
    MEM32(id + 1024) = 0x00010001u;
    MEM32(id + 1028) = 0x0006000Eu;
    MEM32(id + 1032) = 0x10DEu;
    MEM32(id + 1036) = 0x0200u;
    return 0;
}
SH3_METHOD(d3d_GetAdapterModeCount, 2) {
    uint32_t n = 0;
    rt_get_display_modes(&n);
    return n;
}
SH3_METHOD(d3d_EnumAdapterModes, 4) {
    uint32_t n = 0;
    rt_get_display_modes(&n);
    uint32_t i = ARG(2);
    if (i >= n) return SH3_D3DERR_INVALIDCALL;
    put_mode(ARG(3), i, FMT_X8R8G8B8);
    return 0;
}
SH3_METHOD(d3d_GetAdapterDisplayMode, 3) {
    uint32_t m = ARG(2);
    uint32_t dw = rt_res_w, dh = rt_res_h;
    rt_query_desktop_res(&dw, &dh);
    MEM32(m + 0) = dw;
    MEM32(m + 4) = dh;
    MEM32(m + 8) = 60;
    MEM32(m + 12) = FMT_X8R8G8B8;
    return 0;
}
SH3_METHOD(d3d_CheckDeviceType, 6) { return 0; }
SH3_METHOD(d3d_CheckDeviceFormat, 7) {
    switch (ARG(6)) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5:
    case FMT_A4R4G4B4: case FMT_A8: case FMT_L8: case FMT_A8L8: case FMT_V8U8: case FMT_P8:
    case FMT_DXT1: case FMT_DXT2: case FMT_DXT3: case FMT_DXT4: case FMT_DXT5:
    case FMT_D16: case FMT_D16_LOCKABLE: case FMT_D24S8: case FMT_D24X8: case FMT_D32:
        return 0;
    default:
        return SH3_D3DERR_NOTAVAILABLE;
    }
}
SH3_METHOD(d3d_CheckDeviceMultiSampleType, 6) { return ARG(5) ? SH3_D3DERR_NOTAVAILABLE : 0u; }
SH3_METHOD(d3d_CheckDepthStencilMatch, 6) { return 0; }
SH3_METHOD(d3d_GetDeviceCaps, 4) { fill_caps(ARG(3)); return 0; }
SH3_METHOD(d3d_GetAdapterMonitor, 2) { return 1; }

static uint32_t device_vtable(void);
static void device_reset(uint32_t pp);

SH3_METHOD(d3d_CreateDevice, 7) {
    uint32_t pp = ARG(5);
    rt_log("IDirect3D8::CreateDevice(%ux%u fmt=%u windowed=%u autodepth=%u/%u flags=0x%08X)",
           MEM32(pp), MEM32(pp + 4), MEM32(pp + 8), MEM32(pp + 28), MEM32(pp + 32), MEM32(pp + 36), ARG(4));
    if (!g_dev) {
        dx_init_core();
        g_dev = new D3d8Dev();
        g_dev->obj = com_new(device_vtable(), 16);
        res_init_vtables();
    }
    device_reset(pp);
    if (!(ARG(4) & 2u)) g_fp_control_word &= ~0x300u;
    MEM32(ARG(6)) = g_dev->obj;
    return 0;
}

static const ComEntry kD3d8Vt[] = {
    {"IDirect3D8::QueryInterface", nullptr}, {"IDirect3D8::AddRef", d3d_AddRef},
    {"IDirect3D8::Release", d3d_Release}, {"IDirect3D8::RegisterSoftwareDevice", nullptr},
    {"IDirect3D8::GetAdapterCount", d3d_GetAdapterCount}, {"IDirect3D8::GetAdapterIdentifier", d3d_GetAdapterIdentifier},
    {"IDirect3D8::GetAdapterModeCount", d3d_GetAdapterModeCount}, {"IDirect3D8::EnumAdapterModes", d3d_EnumAdapterModes},
    {"IDirect3D8::GetAdapterDisplayMode", d3d_GetAdapterDisplayMode}, {"IDirect3D8::CheckDeviceType", d3d_CheckDeviceType},
    {"IDirect3D8::CheckDeviceFormat", d3d_CheckDeviceFormat},
    {"IDirect3D8::CheckDeviceMultiSampleType", d3d_CheckDeviceMultiSampleType},
    {"IDirect3D8::CheckDepthStencilMatch", d3d_CheckDepthStencilMatch}, {"IDirect3D8::GetDeviceCaps", d3d_GetDeviceCaps},
    {"IDirect3D8::GetAdapterMonitor", d3d_GetAdapterMonitor}, {"IDirect3D8::CreateDevice", d3d_CreateDevice},
};

SH3_WINAPI(d3d_Direct3DCreate8, "Direct3DCreate8", 1) {
    if (!g_d3d8_obj) {
        g_d3d8_obj = com_new(com_vtable(kD3d8Vt, static_cast<int>(sizeof(kD3d8Vt) / sizeof(kD3d8Vt[0]))), 8);
    }
    return g_d3d8_obj;
}

static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

static void set_defaults(bool autodepth) {
    memset(g_dev->rs, 0, sizeof(g_dev->rs));
    uint32_t *rs = g_dev->rs;
    rs[7] = autodepth ? 1u : 0u;
    rs[8] = 3;
    rs[9] = 2;
    rs[14] = 1;
    rs[16] = 1;
    rs[19] = 2; rs[20] = 1;
    rs[22] = 3;
    rs[23] = 4;
    rs[25] = 8;
    rs[37] = u32_bits(1.0f);
    rs[38] = u32_bits(1.0f);
    rs[53] = rs[54] = rs[55] = 1;
    rs[56] = 8;
    rs[58] = rs[59] = 0xFFFFFFFFu;
    rs[60] = 0xFFFFFFFFu;
    rs[136] = 1;
    rs[137] = 1;
    rs[141] = 1;
    rs[142] = 1;
    rs[145] = 1;
    rs[146] = 2;
    rs[154] = u32_bits(1.0f);
    rs[158] = u32_bits(1.0f);
    rs[162] = 0xFFFFFFFFu;
    rs[166] = u32_bits(64.0f);
    rs[168] = 0xFu;
    rs[171] = 1;

    for (int s = 0; s < static_cast<int>(MAX_STAGES); s++) {
        uint32_t *t = g_dev->tss[s];
        memset(t, 0, TSS_COUNT * 4);
        t[1] = s ? 1u : 4u;
        t[2] = 2; t[3] = 1;
        t[4] = s ? 1u : 2u;
        t[5] = 2; t[6] = 1;
        t[11] = static_cast<uint32_t>(s);
        t[13] = t[14] = t[25] = 1;
        t[16] = t[17] = 1;
        t[21] = 1;
        t[26] = t[27] = 1;
        t[28] = 1;
        memcpy(g_dev->texm[s], kIdentity, 64);
    }
    for (int i = 0; i < 4; i++) memcpy(g_dev->world[i], kIdentity, 64);
    memcpy(g_dev->view, kIdentity, 64);
    memcpy(g_dev->proj, kIdentity, 64);
    memset(g_dev->material, 0, sizeof(g_dev->material));
    memset(g_dev->light_on, 0, sizeof(g_dev->light_on));
    memset(g_dev->tex, 0, sizeof(g_dev->tex));
    memset(g_dev->stream, 0, sizeof(g_dev->stream));
    g_dev->ib = g_dev->vs = g_dev->ps = 0;
}

static void device_reset(uint32_t pp) {
    uint32_t w = MEM32(pp), h = MEM32(pp + 4);
    if (!w || !h) { w = rt_res_w; h = rt_res_h; }
    if (g_dx.initialized) {
        if (g_dx.in_frame) dx_flush_and_reopen_cmd();
        else dx_flush_gpu();
    }
    rt_log("IDirect3DDevice8::Reset(%ux%u windowed=%u autodepth=%u/%u)",
           w, h, MEM32(pp + 28), MEM32(pp + 32), MEM32(pp + 36));
    g_dev->bb_w = w;
    g_dev->bb_h = h;
    rt_res_w = w;
    rt_res_h = h;
    g_sh3_config.default_game_w = w;
    g_sh3_config.default_game_h = h;
    g_sh3_config.stats.backbuffer_w = w;
    g_sh3_config.stats.backbuffer_h = h;

    if (g_dev->rt) res_release(g_dev->rt);
    if (g_dev->ds) res_release(g_dev->ds);
    if (g_dev->backbuffer) res_release(g_dev->backbuffer);
    if (g_dev->autodepth) res_release(g_dev->autodepth);

    g_dev->backbuffer = res_surface(w, h, FMT_A8R8G8B8, 1, 0);
    g_dev->autodepth = MEM32(pp + 32) ? res_surface(w, h, MEM32(pp + 36) ? MEM32(pp + 36) : FMT_D24S8, 0, 1) : 0;
    g_dev->rt = g_dev->backbuffer;
    res_addref(g_dev->rt);
    g_dev->ds = g_dev->autodepth;
    if (g_dev->ds) res_addref(g_dev->ds);

    set_defaults(g_dev->autodepth != 0);
    g_dev->vp_x = g_dev->vp_y = 0.0f;
    g_dev->vp_w = static_cast<float>(w);
    g_dev->vp_h = static_cast<float>(h);
    g_dev->vp_minz = 0.0f;
    g_dev->vp_maxz = 1.0f;
    g_dx.scene_color_res = nullptr;
    g_dx.scene_color_serial = 0;
    g_dx.scene_depth_res = nullptr;
    g_dx.scene_depth_is_spare = false;
    g_dx.scene_depth_serial = 0;
    g_dx.mvec_rt_bound = false;
    dx_temporal_reset_history();
    dx_rt_on_rt_resize();
    dx_aa_on_rt_resize();
    g_dx.rt_dirty = true;
}

SH3_METHOD(dev_QueryInterface, 3) { return SH3_E_NOINTERFACE; }
SH3_METHOD(dev_AddRef, 1) { return 1; }
SH3_METHOD(dev_Release, 1) { return 0; }
SH3_METHOD(dev_TestCooperativeLevel, 1) { return 0; }
SH3_METHOD(dev_GetAvailableTextureMem, 1) { return 1024u << 20; }
SH3_METHOD(dev_ResourceManagerDiscardBytes, 2) { return 0; }
SH3_METHOD(dev_GetDirect3D, 2) { MEM32(ARG(1)) = g_d3d8_obj; return 0; }
SH3_METHOD(dev_GetDeviceCaps, 2) { fill_caps(ARG(1)); return 0; }
SH3_METHOD(dev_GetDisplayMode, 2) {
    uint32_t m = ARG(1);
    MEM32(m) = g_dev->bb_w; MEM32(m + 4) = g_dev->bb_h; MEM32(m + 8) = 60; MEM32(m + 12) = FMT_X8R8G8B8;
    return 0;
}
SH3_METHOD(dev_GetCreationParameters, 2) {
    uint32_t p = ARG(1);
    MEM32(p) = 0; MEM32(p + 4) = 1; MEM32(p + 8) = 0x00010001u; MEM32(p + 12) = 0x40u;
    return 0;
}
SH3_METHOD(dev_SetCursorProperties, 4) { return 0; }
SH3_METHOD(dev_SetCursorPosition, 4) { return 0; }
SH3_METHOD(dev_ShowCursor, 2) { return 0; }
SH3_METHOD(dev_Reset, 2) { device_reset(ARG(1)); return 0; }
SH3_METHOD(dev_Present, 5) { dx_present_frame(); return 0; }
SH3_METHOD(dev_GetBackBuffer, 4) { res_addref(g_dev->backbuffer); MEM32(ARG(3)) = g_dev->backbuffer; return 0; }
SH3_METHOD(dev_GetRasterStatus, 2) { MEM32(ARG(1)) = 1; MEM32(ARG(1) + 4) = 0; return 0; }
SH3_METHOD(dev_SetGammaRamp, 3) { return 0; }
SH3_METHOD(dev_GetGammaRamp, 2) {
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++)
            *static_cast<uint16_t *>(GPTR(ARG(1) + c * 512 + i * 2)) = static_cast<uint16_t>(i * 257);
    return 0;
}
SH3_METHOD(dev_CreateTexture, 8) {
    MEM32(ARG(7)) = res_texture(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 0);
    return MEM32(ARG(7)) ? 0u : SH3_D3DERR_INVALIDCALL;
}
SH3_METHOD(dev_CreateCubeTexture, 7) {
    MEM32(ARG(6)) = res_texture(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1);
    return MEM32(ARG(6)) ? 0u : SH3_D3DERR_INVALIDCALL;
}
SH3_METHOD(dev_CreateVertexBuffer, 6) { MEM32(ARG(5)) = res_buffer(RES_VB, ARG(1), ARG(2), ARG(3), ARG(4)); return 0; }
SH3_METHOD(dev_CreateIndexBuffer, 6) { MEM32(ARG(5)) = res_buffer(RES_IB, ARG(1), ARG(2), ARG(3), ARG(4)); return 0; }
SH3_METHOD(dev_CreateRenderTarget, 7) { MEM32(ARG(6)) = res_surface(ARG(1), ARG(2), ARG(3), 1, 0); return 0; }
SH3_METHOD(dev_CreateDepthStencilSurface, 6) { MEM32(ARG(5)) = res_surface(ARG(1), ARG(2), ARG(3), 0, 1); return 0; }
SH3_METHOD(dev_CreateImageSurface, 5) { MEM32(ARG(4)) = res_surface(ARG(1), ARG(2), ARG(3), 0, 0); return 0; }
SH3_METHOD(dev_CopyRects, 6) { return res_copy_rects(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); }
SH3_METHOD(dev_GetFrontBuffer, 2) { return res_read_front(ARG(1)); }

SH3_METHOD(dev_SetRenderTarget, 3) {
    if (ARG(1)) { res_addref(ARG(1)); if (g_dev->rt) res_release(g_dev->rt); g_dev->rt = ARG(1); }
    if (ARG(2)) res_addref(ARG(2));
    if (g_dev->ds) res_release(g_dev->ds);
    g_dev->ds = ARG(2);
    g_dx.rt_dirty = true;
    if (DxRes *r = res_of(g_dev->rt)) {
        g_dev->vp_x = g_dev->vp_y = 0.0f;
        g_dev->vp_w = static_cast<float>(r->w);
        g_dev->vp_h = static_cast<float>(r->h);
    }
    return 0;
}
SH3_METHOD(dev_GetRenderTarget, 2) { res_addref(g_dev->rt); MEM32(ARG(1)) = g_dev->rt; return 0; }
SH3_METHOD(dev_GetDepthStencilSurface, 2) {
    if (g_dev->ds) res_addref(g_dev->ds);
    MEM32(ARG(1)) = g_dev->ds;
    return g_dev->ds ? 0u : SH3_D3DERR_NOTFOUND;
}
SH3_METHOD(dev_BeginScene, 1) { dx_begin_frame_if_needed(); return 0; }
SH3_METHOD(dev_EndScene, 1) { return 0; }
SH3_METHOD(dev_Clear, 7) {
    dx_clear_targets(ARG(1), ARG(2), ARG(3), ARG(4), f32_bits(ARG(5)), ARG(6));
    return 0;
}

static int transform_id(uint32_t t) {
    if (t == 2) return 0;
    if (t == 3) return 1;
    if (t >= 16 && t < 24) return 2 + static_cast<int>(t - 16);
    if (t >= 256 && t < 260) return 10 + static_cast<int>(t - 256);
    return -1;
}
static float *transform_slot(uint32_t t) {
    if (t == 2) return g_dev->view;
    if (t == 3) return g_dev->proj;
    if (t >= 16 && t < 24) return g_dev->texm[t - 16];
    if (t >= 256 && t < 260) return g_dev->world[t - 256];
    return nullptr;
}
SH3_METHOD(dev_SetTransform, 3) {
    if (float *m = transform_slot(ARG(1))) {
        memcpy(m, GPTR(ARG(2)), 64);
        int id = transform_id(ARG(1));
        if (id >= 0) MARK(xf[id]);
    }
    return 0;
}
SH3_METHOD(dev_GetTransform, 3) {
    float *m = transform_slot(ARG(1));
    memcpy(GPTR(ARG(2)), m ? m : kIdentity, 64);
    return 0;
}
SH3_METHOD(dev_MultiplyTransform, 3) {
    float *m = transform_slot(ARG(1));
    if (!m) return 0;
    const float *b = static_cast<const float *>(GPTR(ARG(2)));
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = m[i * 4 + 0] * b[0 + j] + m[i * 4 + 1] * b[4 + j] +
                           m[i * 4 + 2] * b[8 + j] + m[i * 4 + 3] * b[12 + j];
    memcpy(m, r, 64);
    int id = transform_id(ARG(1));
    if (id >= 0) MARK(xf[id]);
    return 0;
}
SH3_METHOD(dev_SetViewport, 2) {
    uint32_t v = ARG(1);
    g_dev->vp_x = static_cast<float>(MEM32(v));
    g_dev->vp_y = static_cast<float>(MEM32(v + 4));
    g_dev->vp_w = static_cast<float>(MEM32(v + 8));
    g_dev->vp_h = static_cast<float>(MEM32(v + 12));
    g_dev->vp_minz = MEMF(v + 16);
    g_dev->vp_maxz = MEMF(v + 20);
    MARK(vp);
    return 0;
}
SH3_METHOD(dev_GetViewport, 2) {
    uint32_t v = ARG(1);
    MEM32(v) = static_cast<uint32_t>(g_dev->vp_x);
    MEM32(v + 4) = static_cast<uint32_t>(g_dev->vp_y);
    MEM32(v + 8) = static_cast<uint32_t>(g_dev->vp_w);
    MEM32(v + 12) = static_cast<uint32_t>(g_dev->vp_h);
    MEMF(v + 16) = g_dev->vp_minz;
    MEMF(v + 20) = g_dev->vp_maxz;
    return 0;
}
SH3_METHOD(dev_SetMaterial, 2) { memcpy(g_dev->material, GPTR(ARG(1)), 68); MARK(material); return 0; }
SH3_METHOD(dev_GetMaterial, 2) { memcpy(GPTR(ARG(1)), g_dev->material, 68); return 0; }
SH3_METHOD(dev_SetLight, 3) {
    if (ARG(1) < 8) {
        MARK(light[ARG(1)]);
        D3d8Light &l = g_dev->light[ARG(1)];
        uint32_t p = ARG(2);
        l.type = MEM32(p);
        memcpy(l.diffuse, GPTR(p + 4), 16);
        memcpy(l.specular, GPTR(p + 20), 16);
        memcpy(l.ambient, GPTR(p + 36), 16);
        memcpy(l.pos, GPTR(p + 52), 12);
        memcpy(l.dir, GPTR(p + 64), 12);
        memcpy(&l.range, GPTR(p + 76), 28);
    }
    return 0;
}
SH3_METHOD(dev_LightEnable, 3) { if (ARG(1) < 8) { g_dev->light_on[ARG(1)] = ARG(2) != 0 ? 1 : 0; MARK(light_on[ARG(1)]); } return 0; }
SH3_METHOD(dev_GetLightEnable, 3) { MEM32(ARG(2)) = (ARG(1) < 8 && g_dev->light_on[ARG(1)]) ? 1u : 0u; return 0; }
SH3_METHOD(dev_SetClipPlane, 3) { return 0; }
SH3_METHOD(dev_SetRenderState, 3) { if (ARG(1) < RS_COUNT) { g_dev->rs[ARG(1)] = ARG(2); MARK(rs[ARG(1)]); } return 0; }
SH3_METHOD(dev_GetRenderState, 3) { MEM32(ARG(2)) = ARG(1) < RS_COUNT ? g_dev->rs[ARG(1)] : 0u; return 0; }

struct StateBlock {
    uint32_t rs[RS_COUNT], tss[MAX_STAGES][TSS_COUNT];
    float world[4][16], view[16], proj[16], texm[MAX_STAGES][16], vsc[96][4], psc[8][4], material[17];
    D3d8Light light[8];
    int light_on[8];
    uint32_t tex[MAX_STAGES], stream[16], stride[16], ib, base_vertex, vs, ps;
    float vp[6];
    StateMask m;
};
static StateBlock *g_blocks[1024] = {};
static D3d8Dev g_rec_scratch, *g_rec_real = nullptr;
static StateMask g_rec_set{};

#define XFER(on, d, b) do { if (on) { if (apply) memcpy(&(d), &(b), sizeof(d)); else memcpy(&(b), &(d), sizeof(d)); } } while (0)
static void block_xfer(StateBlock *b, bool apply) {
    const StateMask &m = b->m;
    for (uint32_t i = 0; i < RS_COUNT; i++) XFER(m.rs[i], g_dev->rs[i], b->rs[i]);
    for (uint32_t s = 0; s < MAX_STAGES; s++) {
        for (uint32_t i = 0; i < TSS_COUNT; i++) XFER(m.tss[s][i], g_dev->tss[s][i], b->tss[s][i]);
        XFER(m.xf[2 + s], g_dev->texm[s], b->texm[s]);
        if (m.tex[s]) {
            if (apply) {
                uint32_t nt = (b->tex[s] && res_of(b->tex[s])) ? b->tex[s] : 0u;
                if (nt) res_addref(nt);
                if (g_dev->tex[s]) res_release(g_dev->tex[s]);
                g_dev->tex[s] = nt;
            } else {
                b->tex[s] = g_dev->tex[s];
            }
        }
    }
    XFER(m.xf[0], g_dev->view, b->view);
    XFER(m.xf[1], g_dev->proj, b->proj);
    for (int i = 0; i < 4; i++) XFER(m.xf[10 + i], g_dev->world[i], b->world[i]);
    for (int i = 0; i < 96; i++) XFER(m.vsc[i], g_dev->vsc[i], b->vsc[i]);
    for (int i = 0; i < 8; i++) {
        XFER(m.psc[i], g_dev->psc[i], b->psc[i]);
        XFER(m.light[i], g_dev->light[i], b->light[i]);
        XFER(m.light_on[i], g_dev->light_on[i], b->light_on[i]);
    }
    XFER(m.material, g_dev->material, b->material);
    for (int i = 0; i < 16; i++) {
        if (m.stream[i]) {
            if (apply) {
                uint32_t ns = (b->stream[i] && res_of(b->stream[i])) ? b->stream[i] : 0u;
                if (ns) res_addref(ns);
                if (g_dev->stream[i]) res_release(g_dev->stream[i]);
                g_dev->stream[i] = ns;
            } else {
                b->stream[i] = g_dev->stream[i];
            }
        }
        XFER(m.stream[i], g_dev->stride[i], b->stride[i]);
    }
    if (m.ib) {
        if (apply) {
            uint32_t nib = (b->ib && res_of(b->ib)) ? b->ib : 0u;
            if (nib) res_addref(nib);
            if (g_dev->ib) res_release(g_dev->ib);
            g_dev->ib = nib;
        } else {
            b->ib = g_dev->ib;
        }
    }
    XFER(m.ib, g_dev->base_vertex, b->base_vertex);
    XFER(m.vs, g_dev->vs, b->vs);
    XFER(m.ps, g_dev->ps, b->ps);
    float vp[6] = {g_dev->vp_x, g_dev->vp_y, g_dev->vp_w, g_dev->vp_h, g_dev->vp_minz, g_dev->vp_maxz};
    XFER(m.vp, vp, b->vp);
    g_dev->vp_x = vp[0]; g_dev->vp_y = vp[1]; g_dev->vp_w = vp[2]; g_dev->vp_h = vp[3]; g_dev->vp_minz = vp[4]; g_dev->vp_maxz = vp[5];
}
#undef XFER

static uint32_t block_new(const StateMask *m) {
    for (uint32_t i = 1; i < 1024; i++) {
        if (!g_blocks[i]) {
            g_blocks[i] = new StateBlock{};
            if (m) g_blocks[i]->m = *m;
            else memset(&g_blocks[i]->m, 1, sizeof(StateMask));
            block_xfer(g_blocks[i], false);
            return i;
        }
    }
    rt_fatal("too many D3D8 state blocks");
}

SH3_METHOD(dev_BeginStateBlock, 1) {
    g_rec_scratch = *g_dev;
    g_rec_real = g_dev;
    g_dev = &g_rec_scratch;
    memset(&g_rec_set, 0, sizeof(g_rec_set));
    g_rec_mask = &g_rec_set;
    return 0;
}
SH3_METHOD(dev_EndStateBlock, 2) {
    if (!g_rec_mask) return SH3_D3DERR_INVALIDCALL;
    MEM32(ARG(1)) = block_new(&g_rec_set);
    g_rec_mask = nullptr;
    g_dev = g_rec_real;
    g_rec_real = nullptr;
    return 0;
}
SH3_METHOD(dev_CreateStateBlock, 3) { MEM32(ARG(2)) = block_new(nullptr); return 0; }
SH3_METHOD(dev_ApplyStateBlock, 2) { if (ARG(1) < 1024 && g_blocks[ARG(1)]) block_xfer(g_blocks[ARG(1)], true); return 0; }
SH3_METHOD(dev_CaptureStateBlock, 2) { if (ARG(1) < 1024 && g_blocks[ARG(1)]) block_xfer(g_blocks[ARG(1)], false); return 0; }
SH3_METHOD(dev_DeleteStateBlock, 2) { if (ARG(1) < 1024) { delete g_blocks[ARG(1)]; g_blocks[ARG(1)] = nullptr; } return 0; }

SH3_METHOD(dev_SetClipStatus, 2) { return 0; }
SH3_METHOD(dev_GetClipStatus, 2) { memset(GPTR(ARG(1)), 0, 8); return 0; }
SH3_METHOD(dev_GetTexture, 3) {
    uint32_t t = ARG(1) < MAX_STAGES ? g_dev->tex[ARG(1)] : 0;
    if (t) res_addref(t);
    MEM32(ARG(2)) = t;
    return 0;
}
SH3_METHOD(dev_SetTexture, 3) {
    if (ARG(1) < MAX_STAGES) {
        MARK(tex[ARG(1)]);
        if (g_dev->tex[ARG(1)] != ARG(2)) {
            if (ARG(2) && !g_rec_mask) res_addref(ARG(2));
            if (g_dev->tex[ARG(1)] && !g_rec_mask) res_release(g_dev->tex[ARG(1)]);
            g_dev->tex[ARG(1)] = ARG(2);
        }
    }
    return 0;
}
SH3_METHOD(dev_GetTextureStageState, 4) {
    MEM32(ARG(3)) = (ARG(1) < MAX_STAGES && ARG(2) < TSS_COUNT) ? g_dev->tss[ARG(1)][ARG(2)] : 0u;
    return 0;
}
SH3_METHOD(dev_SetTextureStageState, 4) {
    if (ARG(1) < MAX_STAGES && ARG(2) < TSS_COUNT) {
        g_dev->tss[ARG(1)][ARG(2)] = ARG(3);
        MARK(tss[ARG(1)][ARG(2)]);
    }
    return 0;
}
SH3_METHOD(dev_ValidateDevice, 2) { MEM32(ARG(1)) = 1; return 0; }

SH3_METHOD(dev_SetPaletteEntries, 3) {
    uint32_t n = ARG(1);
    D3d8Dev *d = g_rec_real ? g_rec_real : g_dev;
    if (n >= 65536u) return SH3_D3DERR_INVALIDCALL;
    if (!d->palette[n]) d->palette[n] = static_cast<uint32_t *>(malloc(1024));
    memcpy(d->palette[n], GPTR(ARG(2)), 1024);
    d->pal_version[n]++;
    return 0;
}
SH3_METHOD(dev_GetPaletteEntries, 3) {
    uint32_t n = ARG(1);
    if (n >= 65536u) return SH3_D3DERR_INVALIDCALL;
    if (g_dev->palette[n]) memcpy(GPTR(ARG(2)), g_dev->palette[n], 1024);
    else memset(GPTR(ARG(2)), 0, 1024);
    return 0;
}
SH3_METHOD(dev_SetCurrentTexturePalette, 2) {
    if (ARG(1) >= 65536u) return SH3_D3DERR_INVALIDCALL;
    g_dev->cur_palette = ARG(1);
    return 0;
}
SH3_METHOD(dev_GetCurrentTexturePalette, 2) { MEM32(ARG(1)) = g_dev->cur_palette; return 0; }

SH3_METHOD(dev_DrawPrimitive, 4) { dx_draw_primitive(ARG(1), ARG(2), ARG(3)); return 0; }
SH3_METHOD(dev_DrawIndexedPrimitive, 6) { dx_draw_indexed_primitive(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); return 0; }
SH3_METHOD(dev_DrawPrimitiveUP, 5) { dx_draw_primitive_up(ARG(1), ARG(2), ARG(3), ARG(4)); return 0; }
SH3_METHOD(dev_DrawIndexedPrimitiveUP, 9) {
    dx_draw_indexed_primitive_up(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), ARG(8));
    return 0;
}
SH3_METHOD(dev_CreateVertexShader, 5) { MEM32(ARG(3)) = shader_create_vs(ARG(1), ARG(2)); return 0; }
SH3_METHOD(dev_SetVertexShader, 2) { g_dev->vs = ARG(1); MARK(vs); return 0; }
SH3_METHOD(dev_GetVertexShader, 2) { MEM32(ARG(1)) = g_dev->vs; return 0; }
SH3_METHOD(dev_DeleteVertexShader, 2) { shader_delete_vs(ARG(1)); return 0; }
SH3_METHOD(dev_SetVertexShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 96) {
        uint32_t cnt = (r + n > 96) ? (96 - r) : n;
        memcpy(g_dev->vsc[r], GPTR(ARG(2)), 16u * cnt);
        for (uint32_t i = r; i < r + cnt; i++) MARK(vsc[i]);
    }
    return 0;
}
SH3_METHOD(dev_GetVertexShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 96) memcpy(GPTR(ARG(2)), g_dev->vsc[r], 16u * ((r + n > 96) ? (96 - r) : n));
    return 0;
}
SH3_METHOD(dev_SetStreamSource, 4) {
    uint32_t s = ARG(1);
    if (s >= 16) return SH3_D3DERR_INVALIDCALL;
    if (ARG(2) && !g_rec_mask) res_addref(ARG(2));
    if (g_dev->stream[s] && !g_rec_mask) res_release(g_dev->stream[s]);
    g_dev->stream[s] = ARG(2);
    g_dev->stride[s] = ARG(3);
    MARK(stream[s]);
    return 0;
}
SH3_METHOD(dev_GetStreamSource, 4) {
    uint32_t s = ARG(1) & 15u;
    if (g_dev->stream[s]) res_addref(g_dev->stream[s]);
    MEM32(ARG(2)) = g_dev->stream[s];
    MEM32(ARG(3)) = g_dev->stride[s];
    return 0;
}
SH3_METHOD(dev_SetIndices, 3) {
    MARK(ib);
    if (ARG(1) && !g_rec_mask) res_addref(ARG(1));
    if (g_dev->ib && !g_rec_mask) res_release(g_dev->ib);
    g_dev->ib = ARG(1);
    g_dev->base_vertex = ARG(2);
    return 0;
}
SH3_METHOD(dev_GetIndices, 3) {
    if (g_dev->ib) res_addref(g_dev->ib);
    MEM32(ARG(1)) = g_dev->ib;
    MEM32(ARG(2)) = g_dev->base_vertex;
    return 0;
}
SH3_METHOD(dev_CreatePixelShader, 3) { MEM32(ARG(2)) = shader_create_ps(ARG(1)); return 0; }
SH3_METHOD(dev_SetPixelShader, 2) { g_dev->ps = ARG(1); MARK(ps); return 0; }
SH3_METHOD(dev_GetPixelShader, 2) { MEM32(ARG(1)) = g_dev->ps; return 0; }
SH3_METHOD(dev_DeletePixelShader, 2) { shader_delete_ps(ARG(1)); return 0; }
SH3_METHOD(dev_SetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 8) {
        uint32_t cnt = (r + n > 8) ? (8 - r) : n;
        memcpy(g_dev->psc[r], GPTR(ARG(2)), 16u * cnt);
        for (uint32_t i = r; i < r + cnt; i++) MARK(psc[i]);
    }
    return 0;
}
SH3_METHOD(dev_GetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 8) memcpy(GPTR(ARG(2)), g_dev->psc[r], 16u * ((r + n > 8) ? (8 - r) : n));
    return 0;
}

static const ComEntry kDevVt[] = {
    {"IDirect3DDevice8::QueryInterface", dev_QueryInterface}, {"IDirect3DDevice8::AddRef", dev_AddRef},
    {"IDirect3DDevice8::Release", dev_Release}, {"IDirect3DDevice8::TestCooperativeLevel", dev_TestCooperativeLevel},
    {"IDirect3DDevice8::GetAvailableTextureMem", dev_GetAvailableTextureMem},
    {"IDirect3DDevice8::ResourceManagerDiscardBytes", dev_ResourceManagerDiscardBytes},
    {"IDirect3DDevice8::GetDirect3D", dev_GetDirect3D}, {"IDirect3DDevice8::GetDeviceCaps", dev_GetDeviceCaps},
    {"IDirect3DDevice8::GetDisplayMode", dev_GetDisplayMode},
    {"IDirect3DDevice8::GetCreationParameters", dev_GetCreationParameters},
    {"IDirect3DDevice8::SetCursorProperties", dev_SetCursorProperties},
    {"IDirect3DDevice8::SetCursorPosition", dev_SetCursorPosition}, {"IDirect3DDevice8::ShowCursor", dev_ShowCursor},
    {"IDirect3DDevice8::CreateAdditionalSwapChain", nullptr}, {"IDirect3DDevice8::Reset", dev_Reset},
    {"IDirect3DDevice8::Present", dev_Present}, {"IDirect3DDevice8::GetBackBuffer", dev_GetBackBuffer},
    {"IDirect3DDevice8::GetRasterStatus", dev_GetRasterStatus}, {"IDirect3DDevice8::SetGammaRamp", dev_SetGammaRamp},
    {"IDirect3DDevice8::GetGammaRamp", dev_GetGammaRamp}, {"IDirect3DDevice8::CreateTexture", dev_CreateTexture},
    {"IDirect3DDevice8::CreateVolumeTexture", nullptr}, {"IDirect3DDevice8::CreateCubeTexture", dev_CreateCubeTexture},
    {"IDirect3DDevice8::CreateVertexBuffer", dev_CreateVertexBuffer},
    {"IDirect3DDevice8::CreateIndexBuffer", dev_CreateIndexBuffer},
    {"IDirect3DDevice8::CreateRenderTarget", dev_CreateRenderTarget},
    {"IDirect3DDevice8::CreateDepthStencilSurface", dev_CreateDepthStencilSurface},
    {"IDirect3DDevice8::CreateImageSurface", dev_CreateImageSurface}, {"IDirect3DDevice8::CopyRects", dev_CopyRects},
    {"IDirect3DDevice8::UpdateTexture", nullptr}, {"IDirect3DDevice8::GetFrontBuffer", dev_GetFrontBuffer},
    {"IDirect3DDevice8::SetRenderTarget", dev_SetRenderTarget}, {"IDirect3DDevice8::GetRenderTarget", dev_GetRenderTarget},
    {"IDirect3DDevice8::GetDepthStencilSurface", dev_GetDepthStencilSurface},
    {"IDirect3DDevice8::BeginScene", dev_BeginScene}, {"IDirect3DDevice8::EndScene", dev_EndScene},
    {"IDirect3DDevice8::Clear", dev_Clear}, {"IDirect3DDevice8::SetTransform", dev_SetTransform},
    {"IDirect3DDevice8::GetTransform", dev_GetTransform}, {"IDirect3DDevice8::MultiplyTransform", dev_MultiplyTransform},
    {"IDirect3DDevice8::SetViewport", dev_SetViewport}, {"IDirect3DDevice8::GetViewport", dev_GetViewport},
    {"IDirect3DDevice8::SetMaterial", dev_SetMaterial}, {"IDirect3DDevice8::GetMaterial", dev_GetMaterial},
    {"IDirect3DDevice8::SetLight", dev_SetLight}, {"IDirect3DDevice8::GetLight", nullptr},
    {"IDirect3DDevice8::LightEnable", dev_LightEnable}, {"IDirect3DDevice8::GetLightEnable", dev_GetLightEnable},
    {"IDirect3DDevice8::SetClipPlane", dev_SetClipPlane}, {"IDirect3DDevice8::GetClipPlane", nullptr},
    {"IDirect3DDevice8::SetRenderState", dev_SetRenderState}, {"IDirect3DDevice8::GetRenderState", dev_GetRenderState},
    {"IDirect3DDevice8::BeginStateBlock", dev_BeginStateBlock}, {"IDirect3DDevice8::EndStateBlock", dev_EndStateBlock},
    {"IDirect3DDevice8::ApplyStateBlock", dev_ApplyStateBlock},
    {"IDirect3DDevice8::CaptureStateBlock", dev_CaptureStateBlock},
    {"IDirect3DDevice8::DeleteStateBlock", dev_DeleteStateBlock},
    {"IDirect3DDevice8::CreateStateBlock", dev_CreateStateBlock},
    {"IDirect3DDevice8::SetClipStatus", dev_SetClipStatus}, {"IDirect3DDevice8::GetClipStatus", dev_GetClipStatus},
    {"IDirect3DDevice8::GetTexture", dev_GetTexture}, {"IDirect3DDevice8::SetTexture", dev_SetTexture},
    {"IDirect3DDevice8::GetTextureStageState", dev_GetTextureStageState},
    {"IDirect3DDevice8::SetTextureStageState", dev_SetTextureStageState},
    {"IDirect3DDevice8::ValidateDevice", dev_ValidateDevice}, {"IDirect3DDevice8::GetInfo", nullptr},
    {"IDirect3DDevice8::SetPaletteEntries", dev_SetPaletteEntries},
    {"IDirect3DDevice8::GetPaletteEntries", dev_GetPaletteEntries},
    {"IDirect3DDevice8::SetCurrentTexturePalette", dev_SetCurrentTexturePalette},
    {"IDirect3DDevice8::GetCurrentTexturePalette", dev_GetCurrentTexturePalette},
    {"IDirect3DDevice8::DrawPrimitive", dev_DrawPrimitive},
    {"IDirect3DDevice8::DrawIndexedPrimitive", dev_DrawIndexedPrimitive},
    {"IDirect3DDevice8::DrawPrimitiveUP", dev_DrawPrimitiveUP},
    {"IDirect3DDevice8::DrawIndexedPrimitiveUP", dev_DrawIndexedPrimitiveUP},
    {"IDirect3DDevice8::ProcessVertices", nullptr}, {"IDirect3DDevice8::CreateVertexShader", dev_CreateVertexShader},
    {"IDirect3DDevice8::SetVertexShader", dev_SetVertexShader}, {"IDirect3DDevice8::GetVertexShader", dev_GetVertexShader},
    {"IDirect3DDevice8::DeleteVertexShader", dev_DeleteVertexShader},
    {"IDirect3DDevice8::SetVertexShaderConstant", dev_SetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderConstant", dev_GetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderDeclaration", nullptr}, {"IDirect3DDevice8::GetVertexShaderFunction", nullptr},
    {"IDirect3DDevice8::SetStreamSource", dev_SetStreamSource}, {"IDirect3DDevice8::GetStreamSource", dev_GetStreamSource},
    {"IDirect3DDevice8::SetIndices", dev_SetIndices}, {"IDirect3DDevice8::GetIndices", dev_GetIndices},
    {"IDirect3DDevice8::CreatePixelShader", dev_CreatePixelShader},
    {"IDirect3DDevice8::SetPixelShader", dev_SetPixelShader}, {"IDirect3DDevice8::GetPixelShader", dev_GetPixelShader},
    {"IDirect3DDevice8::DeletePixelShader", dev_DeletePixelShader},
    {"IDirect3DDevice8::SetPixelShaderConstant", dev_SetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderConstant", dev_GetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderFunction", nullptr}, {"IDirect3DDevice8::DrawRectPatch", nullptr},
    {"IDirect3DDevice8::DrawTriPatch", nullptr}, {"IDirect3DDevice8::DeletePatch", nullptr},
};

static uint32_t device_vtable(void) {
    return com_vtable(kDevVt, static_cast<int>(sizeof(kDevVt) / sizeof(kDevVt[0])));
}
