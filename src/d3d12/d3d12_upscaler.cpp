#include "d3d12_backend.h"
#include "d3d12_upscaler.h"
#include "../game/definitive_edition.h"
#include "../game/definitive_ui.h"

#include <SDL3/SDL.h>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#include <sl_helpers.h>

#include <ffx_api.h>
#include <ffx_api_types.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

enum FgSwapchainKind : int {
    FG_SC_NONE = 0,
    FG_SC_DLSS_G = 1,
    FG_SC_FSR_FG = 2,
};

typedef HRESULT(WINAPI *PFN_CreateDXGIFactory2)(UINT, REFIID, void **);
typedef HRESULT(WINAPI *PFN_D3D12CreateDevice)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);

struct UpscalerState {
    std::wstring exe_dir;

    HMODULE sl_mod = nullptr;
    bool sl_init_ok = false;
    bool sl_dlss_ok = false;
    bool sl_dlssg_ok = false;
    bool sl_dlssg_loaded = false;
    bool sl_reflex_ok = false;
    bool sl_pcl_ok = false;
    bool sl_reflex_ll_avail = false;
    bool sl_dlssg_vsync_ok = false;
    bool sl_dlssg_vsync_off_req = false;
    uint32_t sl_dlssg_max_gen = 1;
    uint32_t sl_dlssg_min_dim = 0;

    PFun_slInit *p_slInit = nullptr;
    PFun_slShutdown *p_slShutdown = nullptr;
    PFun_slIsFeatureSupported *p_slIsFeatureSupported = nullptr;
    PFun_slIsFeatureLoaded *p_slIsFeatureLoaded = nullptr;
    PFun_slSetFeatureLoaded *p_slSetFeatureLoaded = nullptr;
    PFun_slGetFeatureRequirements *p_slGetFeatureRequirements = nullptr;
    PFun_slGetFeatureFunction *p_slGetFeatureFunction = nullptr;
    PFun_slSetD3DDevice *p_slSetD3DDevice = nullptr;
    PFun_slGetNativeInterface *p_slGetNativeInterface = nullptr;
    PFun_slGetNewFrameToken *p_slGetNewFrameToken = nullptr;
    PFun_slSetConstants *p_slSetConstants = nullptr;
    PFun_slSetTagForFrame *p_slSetTagForFrame = nullptr;
    PFun_slEvaluateFeature *p_slEvaluateFeature = nullptr;
    PFun_slFreeResources *p_slFreeResources = nullptr;
    PFN_CreateDXGIFactory2 p_slCreateDXGIFactory2 = nullptr;
    PFN_D3D12CreateDevice p_slD3D12CreateDevice = nullptr;

    PFun_slDLSSGetOptimalSettings *p_slDLSSGetOptimalSettings = nullptr;
    PFun_slDLSSSetOptions *p_slDLSSSetOptions = nullptr;
    PFun_slDLSSGSetOptions *p_slDLSSGSetOptions = nullptr;
    PFun_slDLSSGGetState *p_slDLSSGGetState = nullptr;
    PFun_slReflexGetState *p_slReflexGetState = nullptr;
    PFun_slReflexSleep *p_slReflexSleep = nullptr;
    PFun_slReflexSetOptions *p_slReflexSetOptions = nullptr;
    PFun_slPCLSetMarker *p_slPCLSetMarker = nullptr;

    sl::FrameToken *cur_frame_token = nullptr;
    uint32_t sl_frame_counter = 0;
    uint64_t sl_consts_serial = 0;
    bool sl_dlss_allocated = false;
    int sl_last_dlss_mode = -1;
    uint32_t sl_last_dlss_out_w = 0;
    uint32_t sl_last_dlss_out_h = 0;
    int sl_last_reflex_mode = -1;
    bool sl_dlssg_active_opt = false;
    uint32_t sl_dlssg_last_mw = 0;
    uint32_t sl_dlssg_last_mh = 0;
    uint32_t sl_dlssg_last_dw = 0;
    uint32_t sl_dlssg_last_dh = 0;
    bool sl_dlssg_tags_set = false;
    LUID adapter_luid{};
    bool has_adapter_luid = false;

    ComPtr<IDXGIFactory6> native_factory;
    ComPtr<ID3D12Device> native_device;
    ComPtr<ID3D12CommandQueue> native_queue;

    HMODULE ffx_mod = nullptr;
    bool ffx_loaded = false;
    bool ffx_upscale_avail = false;
    bool ffx_fg_avail = false;
    PfnFfxCreateContext p_ffxCreateContext = nullptr;
    PfnFfxDestroyContext p_ffxDestroyContext = nullptr;
    PfnFfxConfigure p_ffxConfigure = nullptr;
    PfnFfxQuery p_ffxQuery = nullptr;
    PfnFfxDispatch p_ffxDispatch = nullptr;

    ffxContext ffx_upscale_ctx = nullptr;
    uint32_t ffx_up_max_w = 0;
    uint32_t ffx_up_max_h = 0;

    ffxContext ffx_fg_sc_ctx = nullptr;
    ffxContext ffx_fg_ctx = nullptr;
    uint32_t ffx_fg_disp_w = 0;
    uint32_t ffx_fg_disp_h = 0;
    uint32_t ffx_fg_max_rw = 0;
    uint32_t ffx_fg_max_rh = 0;
    uint64_t ffx_frame_id = 0;
    bool ffx_fg_active_frame = false;

    FgSwapchainKind active_fg_sc = FG_SC_NONE;
    HWND hwnd = nullptr;

    ID3D12Resource *upscale_rt = nullptr;
    D3D12MA::Allocation *upscale_rt_alloc = nullptr;
    int upscale_rt_rtv = -1;
    int upscale_rt_srv = -1;
    uint32_t upscale_rt_w = 0;
    uint32_t upscale_rt_h = 0;
    D3D12_RESOURCE_STATES upscale_rt_state = D3D12_RESOURCE_STATE_COMMON;

    ID3D12Resource *hudless_rt = nullptr;
    D3D12MA::Allocation *hudless_rt_alloc = nullptr;
    int hudless_rt_rtv = -1;
    int hudless_rt_srv = -1;
    uint32_t hudless_rt_w = 0;
    uint32_t hudless_rt_h = 0;
    D3D12_RESOURCE_STATES hudless_rt_state = D3D12_RESOURCE_STATE_COMMON;

    ID3D12Resource *noise_scratch_rt = nullptr;
    D3D12MA::Allocation *noise_scratch_alloc = nullptr;
    int noise_scratch_rtv = -1;
    int noise_scratch_srv = -1;
    uint32_t noise_scratch_w = 0;
    uint32_t noise_scratch_h = 0;
    D3D12_RESOURCE_STATES noise_scratch_state = D3D12_RESOURCE_STATE_COMMON;
    uint64_t noise_scratch_serial = 0;

    uint64_t upscaled_serial = 0;
    uint64_t composite_serial = 0;
    int hudless_src_srv = -1;
    uint32_t hudless_src_w = 0;
    uint32_t hudless_src_h = 0;
    DxRes *composite_scene_rt = nullptr;
    bool composite_used_upscaler = false;

    uint64_t last_tick_ms = 0;
    float frame_dt_ms = 16.667f;
    uint32_t sl_fg_present_accum = 0;
    uint32_t sl_fg_frame_accum = 0;
    uint64_t sl_fg_fps_t0 = 0;
    bool fg_running_now = false;
    bool dlss_running_now = false;
    bool fsr_running_now = false;
};

static UpscalerState g_up;
static const sl::ViewportHandle kSlViewport(0u);

static void sl_log_callback(sl::LogType type, const char *msg) {
    if (!msg) return;
    if (type == sl::LogType::eInfo) return;
    size_t len = strlen(msg);
    while (len > 0 && (msg[len - 1] == '\n' || msg[len - 1] == '\r')) len--;
    if (len == 0) return;
    rt_log("Streamline [%s]: %.*s", type == sl::LogType::eError ? "ERR" : "WARN", static_cast<int>(len), msg);
}

static void ffx_log_callback(uint32_t type, const wchar_t *msg) {
    if (!msg) return;
    char buf[512];
    WideCharToMultiByte(CP_UTF8, 0, msg, -1, buf, sizeof(buf), nullptr, nullptr);
    rt_log("FidelityFX [%s]: %s", type == FFX_API_MESSAGE_TYPE_ERROR ? "ERR" : "WARN", buf);
}

static void detect_exe_dir(void) {
    if (!g_up.exe_dir.empty()) return;
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring s(path, n);
        size_t pos = s.find_last_of(L"\\/");
        if (pos != std::wstring::npos) {
            g_up.exe_dir = s.substr(0, pos);
        }
    }
}

static bool mat_inv_d_up(double inv[16], const double m[16]) {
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

static void copy_f4x4(sl::float4x4 &dst, const float m[16]) {
    dst[0] = sl::float4(m[0],  m[1],  m[2],  m[3]);
    dst[1] = sl::float4(m[4],  m[5],  m[6],  m[7]);
    dst[2] = sl::float4(m[8],  m[9],  m[10], m[11]);
    dst[3] = sl::float4(m[12], m[13], m[14], m[15]);
}

static void ident_f4x4(sl::float4x4 &dst) {
    dst[0] = sl::float4(1.0f, 0.0f, 0.0f, 0.0f);
    dst[1] = sl::float4(0.0f, 1.0f, 0.0f, 0.0f);
    dst[2] = sl::float4(0.0f, 0.0f, 1.0f, 0.0f);
    dst[3] = sl::float4(0.0f, 0.0f, 0.0f, 1.0f);
}

static void extract_camera_basis(const float v[16], const float p[16],
                                 float pos[3], float right[3], float up[3], float fwd[3]) {
    auto norm3 = [](float a[3], float fx, float fy, float fz) {
        float l = sqrtf(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]);
        if (l > 1e-5f) { a[0] /= l; a[1] /= l; a[2] /= l; }
        else { a[0] = fx; a[1] = fy; a[2] = fz; }
    };
    float c0[3] = {v[0], v[4], v[8]};
    float c1[3] = {v[1], v[5], v[9]};
    float c2[3] = {v[2], v[6], v[10]};
    pos[0] = -(v[12] * c0[0] + v[13] * c1[0] + v[14] * c2[0]);
    pos[1] = -(v[12] * c0[1] + v[13] * c1[1] + v[14] * c2[1]);
    pos[2] = -(v[12] * c0[2] + v[13] * c1[2] + v[14] * c2[2]);
    float up_sign = (p[5] < 0.0f) ? -1.0f : 1.0f;
    right[0] = c0[0]; right[1] = c0[1]; right[2] = c0[2];
    up[0] = c1[0] * up_sign; up[1] = c1[1] * up_sign; up[2] = c1[2] * up_sign;
    fwd[0] = c2[0]; fwd[1] = c2[1]; fwd[2] = c2[2];
    norm3(right, 1.0f, 0.0f, 0.0f);
    norm3(up, 0.0f, 1.0f, 0.0f);
    norm3(fwd, 0.0f, 0.0f, 1.0f);
}

static int resolved_upscaler_mode(void) {
    int m = g_sh3_config.dx12_upscaler;
    if (m == UPSCALER_OFF) {
        if (g_sh3_config.dx12_aa_mode == AA_DLAA && g_up.sl_dlss_ok) return UPSCALER_DLAA;
        if (g_sh3_config.dx12_aa_mode == AA_FSR_NATIVE && g_up.ffx_upscale_avail) return UPSCALER_FSR;
        return UPSCALER_OFF;
    }
    if ((m == UPSCALER_DLSS || m == UPSCALER_DLAA) && !g_up.sl_dlss_ok) return UPSCALER_OFF;
    if (m == UPSCALER_FSR && !g_up.ffx_upscale_avail) return UPSCALER_OFF;
    return m;
}

static sl::DLSSMode map_dlss_mode(void) {
    int um = resolved_upscaler_mode();
    if (um == UPSCALER_DLAA) return sl::DLSSMode::eDLAA;
    if (um != UPSCALER_DLSS) return sl::DLSSMode::eOff;
    switch (g_sh3_config.dx12_upscale_quality) {
    case UPSCALE_QUALITY:     return sl::DLSSMode::eMaxQuality;
    case UPSCALE_BALANCED:    return sl::DLSSMode::eBalanced;
    case UPSCALE_PERFORMANCE: return sl::DLSSMode::eMaxPerformance;
    case UPSCALE_ULTRA_PERF:  return sl::DLSSMode::eUltraPerformance;
    case UPSCALE_NATIVE_AA:   return sl::DLSSMode::eDLAA;
    default:                  return sl::DLSSMode::eMaxQuality;
    }
}

static uint32_t map_fsr_quality(void) {
    if (g_sh3_config.dx12_upscaler == UPSCALER_OFF && g_sh3_config.dx12_aa_mode == AA_FSR_NATIVE) {
        return FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
    }
    switch (g_sh3_config.dx12_upscale_quality) {
    case UPSCALE_QUALITY:     return FFX_UPSCALE_QUALITY_MODE_QUALITY;
    case UPSCALE_BALANCED:    return FFX_UPSCALE_QUALITY_MODE_BALANCED;
    case UPSCALE_PERFORMANCE: return FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;
    case UPSCALE_ULTRA_PERF:  return FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
    case UPSCALE_NATIVE_AA:   return FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
    default:                  return FFX_UPSCALE_QUALITY_MODE_QUALITY;
    }
}

static FgSwapchainKind desired_fg_swapchain(void) {
    if (!g_sh3_config.dx12_frame_gen) return FG_SC_NONE;
    int be = g_sh3_config.dx12_fg_backend;
    if (be == FG_BACKEND_DLSS_G) {
        if (g_up.sl_dlssg_ok) return FG_SC_DLSS_G;
        return g_up.ffx_fg_avail ? FG_SC_FSR_FG : FG_SC_NONE;
    }
    if (be == FG_BACKEND_FSR_FG) {
        if (g_up.ffx_fg_avail) return FG_SC_FSR_FG;
        return g_up.sl_dlssg_ok ? FG_SC_DLSS_G : FG_SC_NONE;
    }
    if (g_sh3_config.dx12_upscaler == UPSCALER_FSR) {
        if (g_up.ffx_fg_avail) return FG_SC_FSR_FG;
        if (g_up.sl_dlssg_ok) return FG_SC_DLSS_G;
        return FG_SC_NONE;
    }
    if (g_up.sl_dlssg_ok) return FG_SC_DLSS_G;
    if (g_up.ffx_fg_avail) return FG_SC_FSR_FG;
    return FG_SC_NONE;
}

static void refresh_dlssg_functions(void) {
    g_up.p_slDLSSGSetOptions = nullptr;
    g_up.p_slDLSSGGetState = nullptr;
    if (!g_up.sl_init_ok || !g_up.p_slGetFeatureFunction || !g_up.sl_dlssg_loaded) return;
    void *fn = nullptr;
    if (g_up.p_slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", fn) == sl::Result::eOk) {
        g_up.p_slDLSSGSetOptions = reinterpret_cast<PFun_slDLSSGSetOptions *>(fn);
    }
    fn = nullptr;
    if (g_up.p_slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", fn) == sl::Result::eOk) {
        g_up.p_slDLSSGGetState = reinterpret_cast<PFun_slDLSSGGetState *>(fn);
    }
    if (g_up.p_slDLSSGGetState) {
        sl::DLSSGState gs{};
        if (g_up.p_slDLSSGGetState(kSlViewport, gs, nullptr) == sl::Result::eOk) {
            g_up.sl_dlssg_max_gen = std::max(1u, gs.numFramesToGenerateMax);
            g_up.sl_dlssg_min_dim = gs.minWidthOrHeight;
            g_up.sl_dlssg_vsync_ok = (gs.bIsVsyncSupportAvailable == sl::Boolean::eTrue);
        }
    }
}

static ID3D12GraphicsCommandList *unwrap_native_cmd(ID3D12GraphicsCommandList *cmd) {
    if (!cmd) return nullptr;
    if (g_up.sl_init_ok && g_up.p_slGetNativeInterface) {
        void *native = nullptr;
        if (g_up.p_slGetNativeInterface(cmd, &native) == sl::Result::eOk && native) {
            ID3D12GraphicsCommandList *res = reinterpret_cast<ID3D12GraphicsCommandList *>(native);
            res->Release();
            return res;
        }
    }
    return cmd;
}

static void ensure_upscale_rt(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (g_up.upscale_rt && g_up.upscale_rt_w == w && g_up.upscale_rt_h == h) return;
    if (g_up.upscale_rt) {
        dx_defer_release({g_up.upscale_rt, g_up.upscale_rt_alloc, g_up.upscale_rt_rtv, -1, g_up.upscale_rt_srv});
        g_up.upscale_rt = nullptr;
        g_up.upscale_rt_alloc = nullptr;
        g_up.upscale_rt_rtv = -1;
        g_up.upscale_rt_srv = -1;
    }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                nullptr, &g_up.upscale_rt_alloc, IID_PPV_ARGS(&g_up.upscale_rt));
    if (FAILED(hr)) {
        rt_log("Upscaler output RT (%ux%u) alloc failed hr=0x%08X", w, h, static_cast<unsigned>(hr));
        return;
    }
    g_up.upscale_rt_w = w;
    g_up.upscale_rt_h = h;
    g_up.upscale_rt_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g_up.upscale_rt_rtv = dx_alloc_rtv_slot();
    g_dx.device->CreateRenderTargetView(g_up.upscale_rt, nullptr, dx_rtv_cpu(g_up.upscale_rt_rtv));
    g_up.upscale_rt_srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_up.upscale_rt, &srvd, dx_srv_cpu(g_up.upscale_rt_srv));
}

static void ensure_hudless_rt(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (g_up.hudless_rt && g_up.hudless_rt_w == w && g_up.hudless_rt_h == h) return;
    if (g_up.hudless_rt) {
        dx_defer_release({g_up.hudless_rt, g_up.hudless_rt_alloc, g_up.hudless_rt_rtv, -1, g_up.hudless_rt_srv});
        g_up.hudless_rt = nullptr;
        g_up.hudless_rt_alloc = nullptr;
        g_up.hudless_rt_rtv = -1;
        g_up.hudless_rt_srv = -1;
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
                                                nullptr, &g_up.hudless_rt_alloc, IID_PPV_ARGS(&g_up.hudless_rt));
    if (FAILED(hr)) {
        rt_log("Hudless RT (%ux%u) alloc failed hr=0x%08X", w, h, static_cast<unsigned>(hr));
        return;
    }
    g_up.hudless_rt_w = w;
    g_up.hudless_rt_h = h;
    g_up.hudless_rt_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g_up.hudless_rt_rtv = dx_alloc_rtv_slot();
    g_dx.device->CreateRenderTargetView(g_up.hudless_rt, nullptr, dx_rtv_cpu(g_up.hudless_rt_rtv));
    g_up.hudless_rt_srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_up.hudless_rt, &srvd, dx_srv_cpu(g_up.hudless_rt_srv));
}

static void ensure_noise_scratch_rt(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    if (g_up.noise_scratch_rt && g_up.noise_scratch_w == w && g_up.noise_scratch_h == h) return;
    if (g_up.noise_scratch_rt) {
        dx_defer_release({g_up.noise_scratch_rt, g_up.noise_scratch_alloc, g_up.noise_scratch_rtv, -1, g_up.noise_scratch_srv});
        g_up.noise_scratch_rt = nullptr;
        g_up.noise_scratch_alloc = nullptr;
        g_up.noise_scratch_rtv = -1;
        g_up.noise_scratch_srv = -1;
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
                                                nullptr, &g_up.noise_scratch_alloc, IID_PPV_ARGS(&g_up.noise_scratch_rt));
    if (FAILED(hr)) {
        rt_log("Post-noise scratch RT (%ux%u) alloc failed hr=0x%08X", w, h, static_cast<unsigned>(hr));
        return;
    }
    g_up.noise_scratch_w = w;
    g_up.noise_scratch_h = h;
    g_up.noise_scratch_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g_up.noise_scratch_rtv = dx_alloc_rtv_slot();
    g_dx.device->CreateRenderTargetView(g_up.noise_scratch_rt, nullptr, dx_rtv_cpu(g_up.noise_scratch_rtv));
    g_up.noise_scratch_srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(g_up.noise_scratch_rt, &srvd, dx_srv_cpu(g_up.noise_scratch_srv));
}

static void destroy_ffx_upscale_ctx(void) {
    if (g_up.ffx_upscale_ctx && g_up.p_ffxDestroyContext) {
        if (g_dx.initialized) dx_flush_gpu();
        g_up.p_ffxDestroyContext(&g_up.ffx_upscale_ctx, nullptr);
    }
    g_up.ffx_upscale_ctx = nullptr;
    g_up.ffx_up_max_w = 0;
    g_up.ffx_up_max_h = 0;
}

static bool ensure_ffx_upscale_ctx(uint32_t max_w, uint32_t max_h) {
    if (!g_up.ffx_upscale_avail || !g_up.p_ffxCreateContext) return false;
    if (g_up.ffx_upscale_ctx && g_up.ffx_up_max_w == max_w && g_up.ffx_up_max_h == max_h) return true;
    destroy_ffx_upscale_ctx();

    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.header.pNext = nullptr;
    backend.device = dx_upscaler_native_device();

    ffxCreateContextDescUpscaleVersion ver{};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver.header.pNext = &backend.header;
    ver.version = FFX_UPSCALER_VERSION;

    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &ver.header;
    desc.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
    desc.maxRenderSize = {max_w, max_h};
    desc.maxUpscaleSize = {max_w, max_h};
    desc.fpMessage = ffx_log_callback;

    ffxReturnCode_t rc = g_up.p_ffxCreateContext(&g_up.ffx_upscale_ctx, &desc.header, nullptr);
    if (rc != FFX_API_RETURN_OK || !g_up.ffx_upscale_ctx) {
        rt_log("FidelityFX FSR Upscale context create failed (%ux%u, rc=%u)", max_w, max_h, rc);
        g_up.ffx_upscale_ctx = nullptr;
        return false;
    }
    g_up.ffx_up_max_w = max_w;
    g_up.ffx_up_max_h = max_h;
    rt_log("FidelityFX FSR Upscaler ready (max %ux%u)", max_w, max_h);
    return true;
}

static void destroy_ffx_fg_ctx(void) {
    if (g_up.ffx_fg_ctx && g_up.p_ffxDestroyContext) {
        if (g_dx.initialized) dx_flush_gpu();
        g_up.p_ffxDestroyContext(&g_up.ffx_fg_ctx, nullptr);
    }
    g_up.ffx_fg_ctx = nullptr;
    g_up.ffx_fg_disp_w = 0;
    g_up.ffx_fg_disp_h = 0;
    g_up.ffx_fg_max_rw = 0;
    g_up.ffx_fg_max_rh = 0;
    g_up.ffx_fg_active_frame = false;
}

static bool ensure_ffx_fg_ctx(uint32_t disp_w, uint32_t disp_h, uint32_t render_w, uint32_t render_h) {
    if (!g_up.ffx_fg_avail || !g_up.ffx_fg_sc_ctx || !g_up.p_ffxCreateContext) return false;
    uint32_t req_rw = std::max(disp_w, render_w);
    uint32_t req_rh = std::max(disp_h, render_h);
    if (g_up.ffx_fg_ctx && g_up.ffx_fg_disp_w == disp_w && g_up.ffx_fg_disp_h == disp_h &&
        g_up.ffx_fg_max_rw >= req_rw && g_up.ffx_fg_max_rh >= req_rh) {
        return true;
    }
    if (g_up.ffx_fg_sc_ctx && g_up.p_ffxDispatch) {
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait_desc{};
        wait_desc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
        g_up.p_ffxDispatch(&g_up.ffx_fg_sc_ctx, &wait_desc.header);
    }
    destroy_ffx_fg_ctx();

    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.header.pNext = nullptr;
    backend.device = dx_upscaler_native_device();

    ffxCreateContextDescFrameGenerationHudless hudless{};
    hudless.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    hudless.header.pNext = &backend.header;
    hudless.hudlessBackBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;

    ffxCreateContextDescFrameGenerationVersion ver{};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    ver.header.pNext = &hudless.header;
    ver.version = FFX_FRAMEGENERATION_VERSION;

    ffxCreateContextDescFrameGeneration desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    desc.header.pNext = &ver.header;
    desc.flags = 0u;
    desc.displaySize = {disp_w, disp_h};
    desc.maxRenderSize = {req_rw, req_rh};
    desc.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;

    ffxReturnCode_t rc = g_up.p_ffxCreateContext(&g_up.ffx_fg_ctx, &desc.header, nullptr);
    if (rc != FFX_API_RETURN_OK || !g_up.ffx_fg_ctx) {
        rt_log("FidelityFX FSR FrameGen context create failed (disp %ux%u, maxR %ux%u, rc=%u)",
               disp_w, disp_h, req_rw, req_rh, rc);
        g_up.ffx_fg_ctx = nullptr;
        return false;
    }
    g_up.ffx_fg_disp_w = disp_w;
    g_up.ffx_fg_disp_h = disp_h;
    g_up.ffx_fg_max_rw = req_rw;
    g_up.ffx_fg_max_rh = req_rh;
    rt_log("FidelityFX FSR Frame Generation ready (display %ux%u, maxRender %ux%u)", disp_w, disp_h, req_rw, req_rh);
    return true;
}

static ffxReturnCode_t ffx_fg_dispatch_callback(ffxDispatchDescFrameGeneration *params, void *user_ctx) {
    if (!params || !user_ctx || !g_up.p_ffxDispatch) return FFX_API_RETURN_ERROR_PARAMETER;
    ffxContext *ctx = reinterpret_cast<ffxContext *>(user_ctx);
    if (!*ctx) return FFX_API_RETURN_ERROR_PARAMETER;
    params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    params->minMaxLuminance[0] = 0.0f;
    params->minMaxLuminance[1] = 1.0f;
    return g_up.p_ffxDispatch(ctx, &params->header);
}

static bool get_scene_depth_resource(ID3D12Resource **out_res, D3D12_RESOURCE_STATES **out_state,
                                     uint32_t *out_w, uint32_t *out_h) {
    if (g_dx.scene_depth_serial != g_dx.frame_serial) return false;
    if (g_dx.scene_depth_is_spare && g_dx.spare_ds) {
        *out_res = g_dx.spare_ds;
        *out_state = &g_dx.spare_ds_state;
        *out_w = g_dx.spare_ds_w;
        *out_h = g_dx.spare_ds_h;
        return true;
    }
    if (g_dx.scene_depth_res) {
        DxRes *owner = g_dx.scene_depth_res->parent ? g_dx.scene_depth_res->parent : g_dx.scene_depth_res;
        if (owner->gpu_res) {
            *out_res = owner->gpu_res;
            *out_state = &owner->cur_state;
            *out_w = owner->w;
            *out_h = owner->h;
            return true;
        }
    }
    return false;
}

static void sl_submit_common_constants(uint32_t render_w, uint32_t render_h, bool force_reset = false) {
    if (!g_up.sl_init_ok || !g_up.p_slSetConstants || !g_up.cur_frame_token) return;
    if (g_up.sl_consts_serial == g_dx.frame_serial) return;
    g_up.sl_consts_serial = g_dx.frame_serial;

    const auto &ts = g_dx.temporal;
    bool reset_now = ts.camera_cut || force_reset;
    sl::Constants c{};
    copy_f4x4(c.cameraViewToClip, ts.cur_proj);

    double pd[16], inv_p[16];
    for (int i = 0; i < 16; i++) pd[i] = ts.cur_proj[i];
    if (mat_inv_d_up(inv_p, pd)) {
        float inv_pf[16];
        for (int i = 0; i < 16; i++) inv_pf[i] = static_cast<float>(inv_p[i]);
        copy_f4x4(c.clipToCameraView, inv_pf);
    } else {
        ident_f4x4(c.clipToCameraView);
    }

    if (reset_now) {
        ident_f4x4(c.clipToPrevClip);
        ident_f4x4(c.prevClipToClip);
    } else {
        copy_f4x4(c.clipToPrevClip, ts.clip_to_prev_clip);
        double c2p[16], p2c[16];
        for (int i = 0; i < 16; i++) c2p[i] = ts.clip_to_prev_clip[i];
        if (mat_inv_d_up(p2c, c2p)) {
            float p2cf[16];
            for (int i = 0; i < 16; i++) p2cf[i] = static_cast<float>(p2c[i]);
            copy_f4x4(c.prevClipToClip, p2cf);
        } else {
            ident_f4x4(c.prevClipToClip);
        }
    }

    c.jitterOffset = sl::float2(-ts.jitter_px_x, -ts.jitter_px_y);
    c.mvecScale = sl::float2(render_w > 0 ? (1.0f / static_cast<float>(render_w)) : 1.0f,
                             render_h > 0 ? (1.0f / static_cast<float>(render_h)) : 1.0f);
    c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);

    float pos[3], right[3], up[3], fwd[3];
    extract_camera_basis(ts.cur_view, ts.cur_proj, pos, right, up, fwd);
    c.cameraPos = sl::float3(pos[0], pos[1], pos[2]);
    c.cameraRight = sl::float3(right[0], right[1], right[2]);
    c.cameraUp = sl::float3(up[0], up[1], up[2]);
    c.cameraFwd = sl::float3(fwd[0], fwd[1], fwd[2]);

    c.cameraNear = ts.cam_near;
    c.cameraFar = ts.cam_far;
    c.cameraFOV = ts.cam_fov_y;
    float aspect = (fabsf(ts.cur_proj[0]) > 1e-4f) ? fabsf(ts.cur_proj[5] / ts.cur_proj[0]) : (16.0f / 9.0f);
    c.cameraAspectRatio = aspect;
    c.motionVectorsInvalidValue = 0.0f;

    c.depthInverted = sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = reset_now ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse;
    c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;

    g_up.p_slSetConstants(c, *g_up.cur_frame_token, kSlViewport);
}

static void sl_apply_reflex_options(bool force_on) {
    if (!g_up.sl_reflex_ok || !g_up.p_slReflexSetOptions) return;
    int req = g_sh3_config.dx12_reflex;
    if (!g_up.sl_reflex_ll_avail) req = REFLEX_OFF;
    if (force_on && req == REFLEX_OFF) req = REFLEX_ON;
    if (req == g_up.sl_last_reflex_mode) return;
    g_up.sl_last_reflex_mode = req;

    sl::ReflexOptions opt{};
    if (req == REFLEX_ON_BOOST) opt.mode = sl::ReflexMode::eLowLatencyWithBoost;
    else if (req == REFLEX_ON) opt.mode = sl::ReflexMode::eLowLatency;
    else opt.mode = sl::ReflexMode::eOff;
    opt.frameLimitUs = 0;
    opt.useMarkersToOptimize = false;
    g_up.p_slReflexSetOptions(opt);
    g_sh3_config.stats.reflex_active = (opt.mode != sl::ReflexMode::eOff);
}

static void sl_set_dlssg_active(bool enable, uint32_t mvec_w, uint32_t mvec_h, uint32_t disp_w, uint32_t disp_h) {
    if (g_up.active_fg_sc != FG_SC_DLSS_G || !g_up.p_slDLSSGSetOptions) return;
    if (enable && g_up.sl_dlssg_min_dim > 0 && (disp_w < g_up.sl_dlssg_min_dim || disp_h < g_up.sl_dlssg_min_dim)) {
        enable = false;
    }
    if (enable == g_up.sl_dlssg_active_opt &&
        (!enable || (mvec_w == g_up.sl_dlssg_last_mw && mvec_h == g_up.sl_dlssg_last_mh &&
                     disp_w == g_up.sl_dlssg_last_dw && disp_h == g_up.sl_dlssg_last_dh))) {
        return;
    }

    sl::DLSSGOptions opt{};
    opt.mode = enable ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    opt.numFramesToGenerate = 1u;
    opt.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    opt.numBackBuffers = DX12_FRAMES;
    opt.mvecDepthWidth = mvec_w;
    opt.mvecDepthHeight = mvec_h;
    opt.colorWidth = disp_w;
    opt.colorHeight = disp_h;
    opt.colorBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    opt.mvecBufferFormat = DXGI_FORMAT_R16G16_FLOAT;
    opt.depthBufferFormat = DXGI_FORMAT_R32G8X24_TYPELESS;
    opt.hudLessBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    sl::Result r = g_up.p_slDLSSGSetOptions(kSlViewport, opt);
    if (r == sl::Result::eOk) {
        g_up.sl_dlssg_active_opt = enable;
        g_up.sl_dlssg_last_mw = enable ? mvec_w : 0u;
        g_up.sl_dlssg_last_mh = enable ? mvec_h : 0u;
        g_up.sl_dlssg_last_dw = enable ? disp_w : 0u;
        g_up.sl_dlssg_last_dh = enable ? disp_h : 0u;
    } else {
        rt_log("Streamline slDLSSGSetOptions(%s) failed: %s", enable ? "On" : "Off", sl::getResultAsStr(r));
        g_up.sl_dlssg_active_opt = false;
        g_up.sl_dlssg_last_mw = 0u;
        g_up.sl_dlssg_last_mh = 0u;
        g_up.sl_dlssg_last_dw = 0u;
        g_up.sl_dlssg_last_dh = 0u;
    }
}

static void sl_clear_dlssg_tags(void) {
    if (!g_up.sl_dlssg_tags_set || !g_up.sl_init_ok || !g_up.p_slSetTagForFrame || !g_up.cur_frame_token) return;
    sl::ResourceTag tags[3] = {
        sl::ResourceTag(nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent),
    };
    g_up.p_slSetTagForFrame(*g_up.cur_frame_token, kSlViewport, tags, 3u, nullptr);
    g_up.sl_dlssg_tags_set = false;
}

static void restore_dx12_graphics_state(void) {
    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);
    g_dx.cmd->SetGraphicsRootSignature(g_dx.game_rs.Get());
    g_dx.rt_dirty = true;
}

static void update_telemetry(void) {
    auto &st = g_sh3_config.stats;
    st.sl_loaded = g_up.sl_init_ok;
    st.dlss_supported = g_up.sl_dlss_ok;
    st.dlssg_supported = g_up.sl_dlssg_ok;
    st.reflex_supported = g_up.sl_reflex_ok && g_up.sl_reflex_ll_avail;
    st.fsr_loaded = g_up.ffx_loaded;
    st.fsr_upscale_supported = g_up.ffx_upscale_avail;
    st.fsr_fg_supported = g_up.ffx_fg_avail;
    st.dlssg_max_gen_frames = g_up.sl_dlssg_max_gen;

    int um = resolved_upscaler_mode();
    st.upscaler_active = (g_up.dlss_running_now || g_up.fsr_running_now);
    if (um == UPSCALER_DLAA) snprintf(st.active_upscaler_name, sizeof(st.active_upscaler_name), "DLAA");
    else if (um == UPSCALER_DLSS) snprintf(st.active_upscaler_name, sizeof(st.active_upscaler_name), "DLSS");
    else if (um == UPSCALER_FSR) {
        snprintf(st.active_upscaler_name, sizeof(st.active_upscaler_name),
                 map_fsr_quality() == FFX_UPSCALE_QUALITY_MODE_NATIVEAA ? "FSR Native AA" : "FSR");
    } else snprintf(st.active_upscaler_name, sizeof(st.active_upscaler_name), "Off");

    st.fg_active = g_up.fg_running_now;
    if (g_up.active_fg_sc == FG_SC_DLSS_G) {
        snprintf(st.active_fg_name, sizeof(st.active_fg_name), g_up.fg_running_now ? "DLSS-G 2x" : "DLSS-G (Paused)");
    } else if (g_up.active_fg_sc == FG_SC_FSR_FG) {
        snprintf(st.active_fg_name, sizeof(st.active_fg_name), g_up.fg_running_now ? "FSR-FG 2x" : "FSR-FG (Paused)");
    } else {
        snprintf(st.active_fg_name, sizeof(st.active_fg_name), "Off");
    }

    if (g_up.active_fg_sc == FG_SC_FSR_FG && g_up.fg_running_now) {
        st.effective_fps = st.fps * 2.0f;
    } else if (g_up.active_fg_sc != FG_SC_DLSS_G || !g_up.fg_running_now) {
        st.effective_fps = st.fps;
    }
}

static bool is_gameplay_fg_eligible(void) {
    if (!g_sh3_config.dx12_frame_gen) return false;
    if (g_up.active_fg_sc == FG_SC_NONE) return false;
    if (g_sh3_config.dx12_mvec_debug > 0) return false;
    if (!dx_is_scene_3d_eligible()) return false;
    if (g_dx.temporal.camera_cut || g_dx.temporal.frame_mv_draws < 3u) return false;
    if (g_dx.mvec_written_serial != g_dx.frame_serial) return false;
    if (g_up.composite_serial != g_dx.frame_serial) return false;
    if (modern_pause_menu_active() || modern_inventory_active() ||
        modern_options_active() || modern_title_active() ||
        modern_saveload_active() || modern_boot_splash_active() ||
        classic_options_overlay_active() ||
        (g_xbox_mem_offset && MEM8(0x00BCC218u) != 0u)) {
        return false;
    }
    if (modern_pause_blur_strength() > 0.001f || modern_inventory_blur_strength() > 0.001f) {
        return false;
    }
    return true;
}

static void render_hudless_buffer(float vp_x, float vp_y, float vp_w, float vp_h, const float blit_consts[12]) {
    if (g_up.hudless_src_srv < 0 || !g_dx.blit_pso || !g_dx.blit_rs) return;
    ensure_hudless_rt(g_dx.sc_w, g_dx.sc_h);
    if (!g_up.hudless_rt) return;

    if (g_up.composite_used_upscaler && g_up.upscale_rt) {
        dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    } else if (g_up.composite_scene_rt) {
        D3D12_RESOURCE_STATES *st = nullptr;
        ID3D12Resource *res = res_gpu_resource(g_up.composite_scene_rt, &st);
        if (res && st) dx_transition(res, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    dx_transition(g_up.hudless_rt, &g_up.hudless_rt_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx_rtv_cpu(g_up.hudless_rt_rtv);
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    g_dx.cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g_dx.cmd->ClearRenderTargetView(rtv, black, 0, nullptr);

    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);

    uint32_t srv_slot = dx_alloc_frame_srv_block(1);
    g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(srv_slot), dx_srv_cpu(g_up.hudless_src_srv),
                                       D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_VIEWPORT vp{vp_x, vp_y, vp_w, vp_h, 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, static_cast<LONG>(g_dx.sc_w), static_cast<LONG>(g_dx.sc_h)};
    g_dx.cmd->RSSetViewports(1, &vp);
    g_dx.cmd->RSSetScissorRects(1, &sc);
    g_dx.cmd->SetGraphicsRootSignature(g_dx.blit_rs.Get());
    g_dx.cmd->SetPipelineState(g_dx.blit_pso.Get());
    g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(srv_slot));

    float hc[12];
    memcpy(hc, blit_consts, sizeof(hc));
    hc[6] = g_up.hudless_src_w > 0 ? (1.0f / static_cast<float>(g_up.hudless_src_w)) : hc[6];
    hc[7] = g_up.hudless_src_h > 0 ? (1.0f / static_cast<float>(g_up.hudless_src_h)) : hc[7];
    g_dx.cmd->SetGraphicsRoot32BitConstants(1, 12, hc, 0);
    g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx.cmd->DrawInstanced(3, 1, 0, 0);
}

static HRESULT create_swapchain_for_kind(FgSwapchainKind kind, HWND hwnd, uint32_t w, uint32_t h, IDXGISwapChain3 **out_sc) {
    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = w;
    scd.Height = h;
    scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = DX12_FRAMES;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Flags = g_dx.tearing_supported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

    IDXGIFactory6 *nat_fac = g_up.native_factory ? g_up.native_factory.Get() : g_dx.factory.Get();
    ID3D12CommandQueue *nat_q = g_up.native_queue ? g_up.native_queue.Get() : g_dx.queue.Get();

    if (kind == FG_SC_DLSS_G && g_up.sl_dlssg_ok && g_up.p_slSetFeatureLoaded) {
        if (!g_up.sl_dlssg_loaded) {
            sl::Result lr = g_up.p_slSetFeatureLoaded(sl::kFeatureDLSS_G, true);
            if (lr == sl::Result::eOk) {
                g_up.sl_dlssg_loaded = true;
                refresh_dlssg_functions();
            } else {
                rt_log("Streamline slSetFeatureLoaded(DLSS_G, true) failed: %s; falling back to native swapchain", sl::getResultAsStr(lr));
                kind = FG_SC_NONE;
            }
        }
        if (kind == FG_SC_DLSS_G) {
            ComPtr<IDXGISwapChain1> sc1;
            HRESULT hr = g_dx.factory->CreateSwapChainForHwnd(g_dx.queue.Get(), hwnd, &scd, nullptr, nullptr, &sc1);
            if (SUCCEEDED(hr)) {
                g_dx.factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
                hr = sc1.Get()->QueryInterface(IID_PPV_ARGS(out_sc));
                if (SUCCEEDED(hr)) {
                    g_up.active_fg_sc = FG_SC_DLSS_G;
                    g_up.sl_dlssg_active_opt = false;
                    g_up.sl_dlssg_last_mw = 0u;
                    g_up.sl_dlssg_last_mh = 0u;
                    g_up.sl_dlssg_last_dw = 0u;
                    g_up.sl_dlssg_last_dh = 0u;
                    rt_log("DX12 Swapchain created with NVIDIA Streamline DLSS-G proxy (%ux%u)", w, h);
                    return S_OK;
                }
            }
            rt_log("DLSS-G proxy swapchain creation failed (hr=0x%08X); falling back to native swapchain", static_cast<unsigned>(hr));
            g_up.p_slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
            g_up.sl_dlssg_loaded = false;
            kind = FG_SC_NONE;
        }
    }

    if (g_up.sl_dlssg_loaded && g_up.p_slSetFeatureLoaded) {
        g_up.p_slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
        g_up.sl_dlssg_loaded = false;
        g_up.p_slDLSSGSetOptions = nullptr;
        g_up.p_slDLSSGGetState = nullptr;
        g_up.sl_dlssg_active_opt = false;
    }

    if (kind == FG_SC_FSR_FG && g_up.ffx_fg_avail && g_up.p_ffxCreateContext) {
        IDXGISwapChain4 *fg_sc4 = nullptr;
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 ver{};
        ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        ver.header.pNext = nullptr;
        ver.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;

        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 sc_desc{};
        sc_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        sc_desc.header.pNext = &ver.header;
        sc_desc.swapchain = &fg_sc4;
        sc_desc.hwnd = hwnd;
        sc_desc.desc = &scd;
        sc_desc.fullscreenDesc = nullptr;
        sc_desc.dxgiFactory = nat_fac;
        sc_desc.gameQueue = nat_q;

        ffxReturnCode_t rc = g_up.p_ffxCreateContext(&g_up.ffx_fg_sc_ctx, &sc_desc.header, nullptr);
        if (rc == FFX_API_RETURN_OK && fg_sc4 && g_up.ffx_fg_sc_ctx) {
            nat_fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
            HRESULT hr = fg_sc4->QueryInterface(IID_PPV_ARGS(out_sc));
            fg_sc4->Release();
            if (SUCCEEDED(hr)) {
                g_up.active_fg_sc = FG_SC_FSR_FG;
                g_up.ffx_frame_id = 0;
                rt_log("DX12 Swapchain created with AMD FidelityFX FSR FrameGen wrapper (%ux%u)", w, h);
                return S_OK;
            }
        }
        rt_log("FidelityFX FSR-FG swapchain create failed (rc=%u); falling back to native swapchain", rc);
        if (fg_sc4) fg_sc4->Release();
        if (g_up.ffx_fg_sc_ctx && g_up.p_ffxDestroyContext) {
            g_up.p_ffxDestroyContext(&g_up.ffx_fg_sc_ctx, nullptr);
            g_up.ffx_fg_sc_ctx = nullptr;
        }
    }

    IDXGIFactory6 *sc_fac = (g_up.sl_init_ok && g_dx.factory) ? g_dx.factory.Get() : nat_fac;
    ID3D12CommandQueue *sc_q = (g_up.sl_init_ok && g_dx.queue) ? g_dx.queue.Get() : nat_q;
    ComPtr<IDXGISwapChain1> sc1;
    HRESULT hr = sc_fac->CreateSwapChainForHwnd(sc_q, hwnd, &scd, nullptr, nullptr, &sc1);
    if (FAILED(hr)) return hr;
    sc_fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    hr = sc1.Get()->QueryInterface(IID_PPV_ARGS(out_sc));
    if (SUCCEEDED(hr)) {
        g_up.active_fg_sc = FG_SC_NONE;
    }
    return hr;
}

static void destroy_current_swapchain(void) {
    dx_flush_gpu();
    if (g_up.active_fg_sc == FG_SC_DLSS_G) {
        if (g_up.p_slDLSSGSetOptions) {
            sl::DLSSGOptions opt{};
            opt.mode = sl::DLSSGMode::eOff;
            g_up.p_slDLSSGSetOptions(kSlViewport, opt);
        }
        sl_clear_dlssg_tags();
        dx_flush_gpu();
        if (g_up.p_slFreeResources) {
            g_up.p_slFreeResources(sl::kFeatureDLSS_G, kSlViewport);
        }
        g_up.sl_dlssg_active_opt = false;
    } else if (g_up.active_fg_sc == FG_SC_FSR_FG) {
        if (g_up.ffx_fg_ctx && g_up.p_ffxConfigure && g_dx.swapchain) {
            ffxConfigureDescFrameGeneration cfg{};
            cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            cfg.swapChain = g_dx.swapchain.Get();
            cfg.frameGenerationEnabled = false;
            cfg.frameID = ++g_up.ffx_frame_id;
            g_up.p_ffxConfigure(&g_up.ffx_fg_ctx, &cfg.header);
        }
        if (g_up.ffx_fg_sc_ctx && g_up.p_ffxDispatch) {
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait_desc{};
            wait_desc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            g_up.p_ffxDispatch(&g_up.ffx_fg_sc_ctx, &wait_desc.header);
        }
        dx_flush_gpu();
        destroy_ffx_fg_ctx();
    }

    for (uint32_t i = 0; i < DX12_FRAMES; i++) {
        g_dx.sc_buffers[i].Reset();
    }
    g_dx.swapchain.Reset();

    if (g_up.ffx_fg_sc_ctx && g_up.p_ffxDestroyContext) {
        g_up.p_ffxDestroyContext(&g_up.ffx_fg_sc_ctx, nullptr);
        g_up.ffx_fg_sc_ctx = nullptr;
    }
    g_up.active_fg_sc = FG_SC_NONE;
}

}

void dx_upscaler_early_init(void) {
    detect_exe_dir();

    if (!g_up.exe_dir.empty()) {
        std::wstring sl_path = g_up.exe_dir + L"\\sl.interposer.dll";
        g_up.sl_mod = LoadLibraryW(sl_path.c_str());
        if (g_up.sl_mod) {
            g_up.p_slInit = reinterpret_cast<PFun_slInit *>(GetProcAddress(g_up.sl_mod, "slInit"));
            g_up.p_slShutdown = reinterpret_cast<PFun_slShutdown *>(GetProcAddress(g_up.sl_mod, "slShutdown"));
            g_up.p_slIsFeatureSupported = reinterpret_cast<PFun_slIsFeatureSupported *>(GetProcAddress(g_up.sl_mod, "slIsFeatureSupported"));
            g_up.p_slIsFeatureLoaded = reinterpret_cast<PFun_slIsFeatureLoaded *>(GetProcAddress(g_up.sl_mod, "slIsFeatureLoaded"));
            g_up.p_slSetFeatureLoaded = reinterpret_cast<PFun_slSetFeatureLoaded *>(GetProcAddress(g_up.sl_mod, "slSetFeatureLoaded"));
            g_up.p_slGetFeatureRequirements = reinterpret_cast<PFun_slGetFeatureRequirements *>(GetProcAddress(g_up.sl_mod, "slGetFeatureRequirements"));
            g_up.p_slGetFeatureFunction = reinterpret_cast<PFun_slGetFeatureFunction *>(GetProcAddress(g_up.sl_mod, "slGetFeatureFunction"));
            g_up.p_slSetD3DDevice = reinterpret_cast<PFun_slSetD3DDevice *>(GetProcAddress(g_up.sl_mod, "slSetD3DDevice"));
            g_up.p_slGetNativeInterface = reinterpret_cast<PFun_slGetNativeInterface *>(GetProcAddress(g_up.sl_mod, "slGetNativeInterface"));
            g_up.p_slGetNewFrameToken = reinterpret_cast<PFun_slGetNewFrameToken *>(GetProcAddress(g_up.sl_mod, "slGetNewFrameToken"));
            g_up.p_slSetConstants = reinterpret_cast<PFun_slSetConstants *>(GetProcAddress(g_up.sl_mod, "slSetConstants"));
            g_up.p_slSetTagForFrame = reinterpret_cast<PFun_slSetTagForFrame *>(GetProcAddress(g_up.sl_mod, "slSetTagForFrame"));
            g_up.p_slEvaluateFeature = reinterpret_cast<PFun_slEvaluateFeature *>(GetProcAddress(g_up.sl_mod, "slEvaluateFeature"));
            g_up.p_slFreeResources = reinterpret_cast<PFun_slFreeResources *>(GetProcAddress(g_up.sl_mod, "slFreeResources"));
            g_up.p_slCreateDXGIFactory2 = reinterpret_cast<PFN_CreateDXGIFactory2>(GetProcAddress(g_up.sl_mod, "CreateDXGIFactory2"));
            g_up.p_slD3D12CreateDevice = reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(g_up.sl_mod, "D3D12CreateDevice"));

            if (g_up.p_slInit && g_up.p_slSetD3DDevice && g_up.p_slCreateDXGIFactory2 && g_up.p_slD3D12CreateDevice) {
                static const sl::Feature kFeatures[] = {
                    sl::kFeatureDLSS,
                    sl::kFeatureDLSS_G,
                    sl::kFeatureReflex,
                    sl::kFeaturePCL,
                };
                const wchar_t *plugin_paths[1] = {g_up.exe_dir.c_str()};
                sl::Preferences pref{};
                pref.showConsole = false;
                pref.logLevel = sl::LogLevel::eDefault;
                pref.pathsToPlugins = plugin_paths;
                pref.numPathsToPlugins = 1u;
                pref.pathToLogsAndData = g_up.exe_dir.c_str();
                pref.logMessageCallback = sl_log_callback;
                pref.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                             sl::PreferenceFlags::eDisableDebugText |
                             sl::PreferenceFlags::eUseFrameBasedResourceTagging |
                             sl::PreferenceFlags::eUseDXGIFactoryProxy;
                pref.featuresToLoad = kFeatures;
                pref.numFeaturesToLoad = static_cast<uint32_t>(sizeof(kFeatures) / sizeof(kFeatures[0]));
                pref.engine = sl::EngineType::eCustom;
                pref.engineVersion = "1.0.0";
                pref.projectId = "7b8f62a1-4c93-4e2f-9d1a-3f5c8e2b7a03";
                pref.renderAPI = sl::RenderAPI::eD3D12;

                sl::Result res = g_up.p_slInit(pref, sl::kSDKVersion);
                if (res == sl::Result::eOk) {
                    g_up.sl_init_ok = true;
                    rt_log("NVIDIA Streamline SDK v2.14 initialized (production x64)");
                } else {
                    rt_log("NVIDIA Streamline slInit failed (%s); Streamline features disabled", sl::getResultAsStr(res));
                }
            } else {
                rt_log("NVIDIA Streamline sl.interposer.dll missing required exports; disabled");
            }
        } else {
            rt_log("NVIDIA Streamline sl.interposer.dll not found next to sh3de.exe; DLSS/Reflex/DLSS-G disabled");
        }

        std::wstring ffx_path = g_up.exe_dir + L"\\amd_fidelityfx_loader_dx12.dll";
        g_up.ffx_mod = LoadLibraryW(ffx_path.c_str());
        if (g_up.ffx_mod) {
            g_up.p_ffxCreateContext = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(g_up.ffx_mod, "ffxCreateContext"));
            g_up.p_ffxDestroyContext = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(g_up.ffx_mod, "ffxDestroyContext"));
            g_up.p_ffxConfigure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(g_up.ffx_mod, "ffxConfigure"));
            g_up.p_ffxQuery = reinterpret_cast<PfnFfxQuery>(GetProcAddress(g_up.ffx_mod, "ffxQuery"));
            g_up.p_ffxDispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(g_up.ffx_mod, "ffxDispatch"));
            if (g_up.p_ffxCreateContext && g_up.p_ffxDestroyContext && g_up.p_ffxConfigure && g_up.p_ffxQuery && g_up.p_ffxDispatch) {
                g_up.ffx_loaded = true;
                std::wstring up_dll = g_up.exe_dir + L"\\amd_fidelityfx_upscaler_dx12.dll";
                std::wstring fg_dll = g_up.exe_dir + L"\\amd_fidelityfx_framegeneration_dx12.dll";
                g_up.ffx_upscale_avail = (GetFileAttributesW(up_dll.c_str()) != INVALID_FILE_ATTRIBUTES);
                g_up.ffx_fg_avail = (GetFileAttributesW(fg_dll.c_str()) != INVALID_FILE_ATTRIBUTES);
                rt_log("AMD FidelityFX DX12 SDK loaded (FSR Upscale: %s | FSR FrameGen: %s)",
                       g_up.ffx_upscale_avail ? "available" : "missing",
                       g_up.ffx_fg_avail ? "available" : "missing");
            }
        } else {
            rt_log("AMD FidelityFX amd_fidelityfx_loader_dx12.dll not found next to sh3de.exe; FSR disabled");
        }
    }

    update_telemetry();
}

HRESULT dx_upscaler_create_factory(UINT flags, IDXGIFactory6 **out_factory) {
    if (g_up.sl_init_ok && g_up.p_slCreateDXGIFactory2) {
        HRESULT hr = g_up.p_slCreateDXGIFactory2(flags, IID_PPV_ARGS(out_factory));
        if (SUCCEEDED(hr)) return hr;
        rt_log("Streamline CreateDXGIFactory2 failed (hr=0x%08X); falling back to native DXGI", static_cast<unsigned>(hr));
    }
    return CreateDXGIFactory2(flags, IID_PPV_ARGS(out_factory));
}

void dx_upscaler_probe_adapter(IDXGIAdapter1 *adapter) {
    if (!adapter) return;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) return;
    g_up.adapter_luid = desc.AdapterLuid;
    g_up.has_adapter_luid = true;

    if (!g_up.sl_init_ok || !g_up.p_slIsFeatureSupported) return;

    sl::AdapterInfo ai{};
    ai.deviceLUID = reinterpret_cast<uint8_t *>(&g_up.adapter_luid);
    ai.deviceLUIDSizeInBytes = sizeof(LUID);

    sl::Result r_dlss = g_up.p_slIsFeatureSupported(sl::kFeatureDLSS, ai);
    sl::Result r_dlssg = g_up.p_slIsFeatureSupported(sl::kFeatureDLSS_G, ai);
    sl::Result r_reflex = g_up.p_slIsFeatureSupported(sl::kFeatureReflex, ai);
    sl::Result r_pcl = g_up.p_slIsFeatureSupported(sl::kFeaturePCL, ai);

    g_up.sl_dlss_ok = (r_dlss == sl::Result::eOk);
    g_up.sl_dlssg_ok = (r_dlssg == sl::Result::eOk);
    g_up.sl_reflex_ok = (r_reflex == sl::Result::eOk);
    g_up.sl_pcl_ok = (r_pcl == sl::Result::eOk);

    rt_log("Streamline adapter probe: DLSS=%s (%s) | DLSS-G=%s (%s) | Reflex=%s (%s) | PCL=%s",
           g_up.sl_dlss_ok ? "YES" : "NO", sl::getResultAsStr(r_dlss),
           g_up.sl_dlssg_ok ? "YES" : "NO", sl::getResultAsStr(r_dlssg),
           g_up.sl_reflex_ok ? "YES" : "NO", sl::getResultAsStr(r_reflex),
           g_up.sl_pcl_ok ? "YES" : "NO");

    if (!g_up.sl_dlss_ok && (g_sh3_config.dx12_upscaler == UPSCALER_DLSS || g_sh3_config.dx12_upscaler == UPSCALER_DLAA)) {
        rt_log("DLSS/DLAA unsupported on this GPU; automatically switching upscaler to Off");
        g_sh3_config.dx12_upscaler = UPSCALER_OFF;
    }
    update_telemetry();
}

HRESULT dx_upscaler_create_device(IDXGIAdapter1 *adapter, ID3D12Device **out_device) {
    if (g_up.sl_init_ok && g_up.p_slD3D12CreateDevice) {
        HRESULT hr = g_up.p_slD3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(out_device));
        if (SUCCEEDED(hr)) return hr;
        rt_log("Streamline D3D12CreateDevice failed (hr=0x%08X); falling back to native D3D12", static_cast<unsigned>(hr));
    }
    return D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(out_device));
}

void dx_upscaler_post_device_init(ID3D12Device *device, ID3D12CommandQueue *queue) {
    if (g_up.sl_init_ok && g_up.p_slSetD3DDevice && device) {
        sl::Result sr = g_up.p_slSetD3DDevice(device);
        if (sr != sl::Result::eOk) {
            rt_log("Streamline slSetD3DDevice failed: %s; disabling Streamline", sl::getResultAsStr(sr));
            g_up.sl_dlss_ok = false;
            g_up.sl_dlssg_ok = false;
            g_up.sl_reflex_ok = false;
            g_up.sl_pcl_ok = false;
        }
    }

    if (g_up.sl_init_ok && g_up.p_slGetNativeInterface) {
        void *nf = nullptr;
        if (g_dx.factory && g_up.p_slGetNativeInterface(g_dx.factory.Get(), &nf) == sl::Result::eOk && nf) {
            g_up.native_factory.Attach(reinterpret_cast<IDXGIFactory6 *>(nf));
        }
        void *nd = nullptr;
        if (device && g_up.p_slGetNativeInterface(device, &nd) == sl::Result::eOk && nd) {
            g_up.native_device.Attach(reinterpret_cast<ID3D12Device *>(nd));
        }
        void *nq = nullptr;
        if (queue && g_up.p_slGetNativeInterface(queue, &nq) == sl::Result::eOk && nq) {
            g_up.native_queue.Attach(reinterpret_cast<ID3D12CommandQueue *>(nq));
        }
    }
    if (!g_up.native_factory) g_up.native_factory = g_dx.factory;
    if (!g_up.native_device) g_up.native_device = device;
    if (!g_up.native_queue) g_up.native_queue = queue;

    if (g_up.sl_init_ok && g_up.has_adapter_luid && g_up.p_slIsFeatureSupported && g_up.p_slGetFeatureFunction) {
        sl::AdapterInfo ai{};
        ai.deviceLUID = reinterpret_cast<uint8_t *>(&g_up.adapter_luid);
        ai.deviceLUIDSizeInBytes = sizeof(LUID);

        g_up.sl_dlss_ok = g_up.sl_dlss_ok && (g_up.p_slIsFeatureSupported(sl::kFeatureDLSS, ai) == sl::Result::eOk);
        g_up.sl_dlssg_ok = g_up.sl_dlssg_ok && (g_up.p_slIsFeatureSupported(sl::kFeatureDLSS_G, ai) == sl::Result::eOk);
        g_up.sl_reflex_ok = g_up.sl_reflex_ok && (g_up.p_slIsFeatureSupported(sl::kFeatureReflex, ai) == sl::Result::eOk);
        g_up.sl_pcl_ok = g_up.sl_pcl_ok && (g_up.p_slIsFeatureSupported(sl::kFeaturePCL, ai) == sl::Result::eOk);

        if (g_up.sl_dlss_ok) {
            void *fn = nullptr;
            if (g_up.p_slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", fn) == sl::Result::eOk) {
                g_up.p_slDLSSGetOptimalSettings = reinterpret_cast<PFun_slDLSSGetOptimalSettings *>(fn);
            }
            fn = nullptr;
            if (g_up.p_slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", fn) == sl::Result::eOk) {
                g_up.p_slDLSSSetOptions = reinterpret_cast<PFun_slDLSSSetOptions *>(fn);
            }
            if (!g_up.p_slDLSSGetOptimalSettings || !g_up.p_slDLSSSetOptions) {
                g_up.sl_dlss_ok = false;
            }
        }

        if (g_up.sl_reflex_ok) {
            void *fn = nullptr;
            if (g_up.p_slGetFeatureFunction(sl::kFeatureReflex, "slReflexGetState", fn) == sl::Result::eOk) {
                g_up.p_slReflexGetState = reinterpret_cast<PFun_slReflexGetState *>(fn);
            }
            fn = nullptr;
            if (g_up.p_slGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", fn) == sl::Result::eOk) {
                g_up.p_slReflexSleep = reinterpret_cast<PFun_slReflexSleep *>(fn);
            }
            fn = nullptr;
            if (g_up.p_slGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", fn) == sl::Result::eOk) {
                g_up.p_slReflexSetOptions = reinterpret_cast<PFun_slReflexSetOptions *>(fn);
            }
            if (g_up.p_slReflexGetState) {
                sl::ReflexState rs{};
                if (g_up.p_slReflexGetState(rs) == sl::Result::eOk) {
                    g_up.sl_reflex_ll_avail = rs.lowLatencyAvailable;
                }
            }
        }

        if (g_up.sl_pcl_ok) {
            void *fn = nullptr;
            if (g_up.p_slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", fn) == sl::Result::eOk) {
                g_up.p_slPCLSetMarker = reinterpret_cast<PFun_slPCLSetMarker *>(fn);
            }
        }

        if (g_up.sl_dlssg_ok) {
            bool loaded = false;
            if (g_up.p_slIsFeatureLoaded) {
                g_up.p_slIsFeatureLoaded(sl::kFeatureDLSS_G, loaded);
            }
            g_up.sl_dlssg_loaded = loaded;
            if (g_up.p_slGetFeatureRequirements) {
                sl::FeatureRequirements req{};
                if (g_up.p_slGetFeatureRequirements(sl::kFeatureDLSS_G, req) == sl::Result::eOk) {
                    g_up.sl_dlssg_vsync_off_req = (req.flags & sl::FeatureRequirementFlags::eVSyncOffRequired);
                }
            }
            if (g_up.sl_dlssg_loaded) {
                refresh_dlssg_functions();
                if (g_up.p_slDLSSGGetState) {
                    sl::DLSSGState gs{};
                    if (g_up.p_slDLSSGGetState(kSlViewport, gs, nullptr) == sl::Result::eOk) {
                        g_up.sl_dlssg_max_gen = std::max(1u, gs.numFramesToGenerateMax);
                        g_up.sl_dlssg_min_dim = gs.minWidthOrHeight;
                        g_up.sl_dlssg_vsync_ok = (gs.bIsVsyncSupportAvailable == sl::Boolean::eTrue);
                    }
                }
            }
        }

        if (g_up.sl_dlssg_loaded && desired_fg_swapchain() != FG_SC_DLSS_G && g_up.p_slSetFeatureLoaded) {
            g_up.p_slSetFeatureLoaded(sl::kFeatureDLSS_G, false);
            g_up.sl_dlssg_loaded = false;
            g_up.p_slDLSSGSetOptions = nullptr;
            g_up.p_slDLSSGGetState = nullptr;
        }
    }

    if (g_up.ffx_loaded && g_up.p_ffxQuery) {
        if (g_up.ffx_upscale_avail) {
            uint64_t cnt = 0;
            ffxQueryDescGetVersions qv{};
            qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
            qv.device = dx_upscaler_native_device();
            qv.outputCount = &cnt;
            if (g_up.p_ffxQuery(nullptr, &qv.header) != FFX_API_RETURN_OK || cnt == 0) {
                g_up.ffx_upscale_avail = false;
            }
        }
        if (g_up.ffx_fg_avail) {
            uint64_t cnt = 0;
            ffxQueryDescGetVersions qv{};
            qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            qv.device = dx_upscaler_native_device();
            qv.outputCount = &cnt;
            if (g_up.p_ffxQuery(nullptr, &qv.header) != FFX_API_RETURN_OK || cnt == 0) {
                g_up.ffx_fg_avail = false;
            }
        }
    }

    sl_apply_reflex_options(false);
    rt_log("Stage B capabilities: DLSS=%s | DLSS-G=%s (maxGen=%u, vsync=%s) | Reflex=%s | FSR=%s | FSR-FG=%s",
           g_up.sl_dlss_ok ? "ON" : "NO",
           g_up.sl_dlssg_ok ? "ON" : "NO",
           g_up.sl_dlssg_max_gen,
           g_up.sl_dlssg_vsync_ok ? "YES" : "NO",
           (g_up.sl_reflex_ok && g_up.sl_reflex_ll_avail) ? "ON" : "NO",
           g_up.ffx_upscale_avail ? "ON" : "NO",
           g_up.ffx_fg_avail ? "ON" : "NO");
    update_telemetry();
}

ID3D12Device *dx_upscaler_native_device(void) {
    return g_up.native_device ? g_up.native_device.Get() : g_dx.device.Get();
}

HRESULT dx_upscaler_create_swapchain(HWND hwnd, uint32_t w, uint32_t h, IDXGISwapChain3 **out_sc) {
    g_up.hwnd = hwnd;
    FgSwapchainKind want = desired_fg_swapchain();
    HRESULT hr = create_swapchain_for_kind(want, hwnd, w, h, out_sc);
    update_telemetry();
    return hr;
}

void dx_upscaler_pre_resize(void) {
    if (g_up.active_fg_sc == FG_SC_DLSS_G) {
        sl_set_dlssg_active(false, 0, 0, g_dx.sc_w, g_dx.sc_h);
        sl_clear_dlssg_tags();
    } else if (g_up.active_fg_sc == FG_SC_FSR_FG) {
        if (g_up.ffx_fg_ctx && g_up.p_ffxConfigure && g_dx.swapchain) {
            ffxConfigureDescFrameGeneration cfg{};
            cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            cfg.swapChain = g_dx.swapchain.Get();
            cfg.frameGenerationEnabled = false;
            cfg.frameID = ++g_up.ffx_frame_id;
            g_up.p_ffxConfigure(&g_up.ffx_fg_ctx, &cfg.header);
        }
        if (g_up.ffx_fg_sc_ctx && g_up.p_ffxDispatch) {
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait_desc{};
            wait_desc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            g_up.p_ffxDispatch(&g_up.ffx_fg_sc_ctx, &wait_desc.header);
        }
        destroy_ffx_fg_ctx();
    }
    destroy_ffx_upscale_ctx();
    if (g_up.sl_dlss_allocated && g_up.p_slFreeResources) {
        dx_flush_gpu();
        g_up.p_slFreeResources(sl::kFeatureDLSS, kSlViewport);
        g_up.sl_dlss_allocated = false;
        g_up.sl_last_dlss_mode = -1;
    }
    dx_temporal_reset_history();
}

void dx_upscaler_post_resize(uint32_t new_w, uint32_t new_h) {
    (void)new_w;
    (void)new_h;
    g_up.upscaled_serial = 0;
    g_up.composite_serial = 0;
    g_up.noise_scratch_serial = 0;
    update_telemetry();
}

void dx_upscaler_sync_swapchain_if_needed(void) {
    if (!g_dx.initialized || g_dx.in_frame || !g_up.hwnd) return;
    FgSwapchainKind want = desired_fg_swapchain();
    if (want == g_up.active_fg_sc) return;

    rt_log("Switching Frame Generation swapchain mode: %d -> %d", static_cast<int>(g_up.active_fg_sc), static_cast<int>(want));
    destroy_current_swapchain();

    ComPtr<IDXGISwapChain3> new_sc;
    HRESULT hr = create_swapchain_for_kind(want, g_up.hwnd, g_dx.sc_w, g_dx.sc_h, &new_sc);
    if (FAILED(hr) || !new_sc) {
        rt_fatal("DX12 swapchain recreation failed during FG toggle (hr=0x%08X)", static_cast<unsigned>(hr));
    }
    g_dx.swapchain = new_sc;
    g_dx.frame_idx = g_dx.swapchain->GetCurrentBackBufferIndex();
    dx_rebuild_swapchain_rtvs();
    dx_temporal_reset_history();
    g_up.fg_running_now = false;
    g_up.sl_fg_present_accum = 0;
    g_up.sl_fg_frame_accum = 0;
    g_up.sl_fg_fps_t0 = 0;
    update_telemetry();
}

void dx_upscaler_on_rt_resize(void) {
    g_up.upscaled_serial = 0;
    g_up.composite_serial = 0;
    g_up.noise_scratch_serial = 0;
    g_up.composite_scene_rt = nullptr;
    g_up.hudless_src_srv = -1;
}

bool dx_upscaler_wants_mvec(void) {
    if (resolved_upscaler_mode() != UPSCALER_OFF) return true;
    if (g_sh3_config.dx12_frame_gen && desired_fg_swapchain() != FG_SC_NONE) return true;
    return false;
}

bool dx_upscaler_wants_jitter(void) {
    return resolved_upscaler_mode() != UPSCALER_OFF;
}

bool dx_upscaler_is_scaling_active(void) {
    return resolved_upscaler_mode() != UPSCALER_OFF;
}

bool dx_upscaler_get_target_render_res(uint32_t display_w, uint32_t display_h, uint32_t *out_w, uint32_t *out_h) {
    if (display_w < 256u || display_h < 256u) return false;
    int um = resolved_upscaler_mode();
    if (um == UPSCALER_OFF) return false;

    uint32_t rw = display_w;
    uint32_t rh = display_h;

    if (um == UPSCALER_DLAA) {
        rw = display_w;
        rh = display_h;
    } else if (um == UPSCALER_DLSS && g_up.sl_dlss_ok && g_up.p_slDLSSGetOptimalSettings) {
        sl::DLSSOptions opt{};
        opt.mode = map_dlss_mode();
        opt.outputWidth = display_w;
        opt.outputHeight = display_h;
        sl::DLSSOptimalSettings set{};
        if (g_up.p_slDLSSGetOptimalSettings(opt, set) == sl::Result::eOk &&
            set.optimalRenderWidth >= 256u && set.optimalRenderHeight >= 256u) {
            rw = set.optimalRenderWidth;
            rh = set.optimalRenderHeight;
        }
    } else if (um == UPSCALER_FSR && g_up.ffx_upscale_avail && g_up.p_ffxQuery) {
        uint32_t qm = map_fsr_quality();
        if (qm == FFX_UPSCALE_QUALITY_MODE_NATIVEAA) {
            rw = display_w;
            rh = display_h;
        } else {
            ffxQueryDescUpscaleGetRenderResolutionFromQualityMode q{};
            q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
            q.displayWidth = display_w;
            q.displayHeight = display_h;
            q.qualityMode = qm;
            q.pOutRenderWidth = &rw;
            q.pOutRenderHeight = &rh;
            if (g_up.p_ffxQuery(nullptr, &q.header) != FFX_API_RETURN_OK || rw < 256u || rh < 256u) {
                static const float kRatios[5] = {1.5f, 1.7f, 2.0f, 3.0f, 1.0f};
                int qi = std::clamp(g_sh3_config.dx12_upscale_quality, 0, 4);
                rw = std::max(256u, static_cast<uint32_t>(static_cast<float>(display_w) / kRatios[qi] + 0.5f));
                rh = std::max(256u, static_cast<uint32_t>(static_cast<float>(display_h) / kRatios[qi] + 0.5f));
            }
        }
    }

    rw = std::clamp(rw, 256u, 4096u);
    rh = std::clamp(rh, 256u, 4096u);
    if (out_w) *out_w = rw;
    if (out_h) *out_h = rh;
    return true;
}

uint32_t dx_upscaler_get_jitter_phase_count(uint32_t render_w, uint32_t display_w) {
    if (render_w == 0 || display_w == 0) return 16u;
    if (resolved_upscaler_mode() == UPSCALER_FSR && g_up.ffx_upscale_avail && g_up.p_ffxQuery) {
        int32_t pc = 0;
        ffxQueryDescUpscaleGetJitterPhaseCount q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
        q.renderWidth = render_w;
        q.displayWidth = display_w;
        q.pOutPhaseCount = &pc;
        if (g_up.p_ffxQuery(nullptr, &q.header) == FFX_API_RETURN_OK && pc >= 8) {
            return static_cast<uint32_t>(pc);
        }
    }
    float ratio = std::max(1.0f, static_cast<float>(display_w) / static_cast<float>(render_w));
    uint32_t phases = static_cast<uint32_t>(ceilf(8.0f * ratio * ratio));
    return std::clamp(phases, 8u, 72u);
}

float dx_upscaler_get_mip_lod_bias(uint32_t render_w, uint32_t display_w) {
    int um = resolved_upscaler_mode();
    if (um == UPSCALER_OFF || um == UPSCALER_DLAA) return 0.0f;
    if (render_w == 0u || display_w == 0u || render_w >= display_w) return 0.0f;
    float bias = log2f(static_cast<float>(render_w) / static_cast<float>(display_w)) - 1.0f;
    return std::clamp(bias, -4.0f, 0.0f);
}

int dx_upscaler_get_frame_upscaled_srv(void) {
    if (g_up.upscaled_serial != g_dx.frame_serial || !g_up.upscale_rt || g_up.upscale_rt_srv < 0) return -1;
    dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return g_up.upscale_rt_srv;
}

bool dx_upscaler_begin_post_noise_pass(DxRes *target_rt, uint32_t tex0_obj, uint32_t tex1_obj,
                                       D3D12_CPU_DESCRIPTOR_HANDLE *out_rtv, uint32_t *out_w, uint32_t *out_h,
                                       int *out_tex1_srv) {
    if (!target_rt || !g_xbox_mem_offset || !dx_is_scene_3d_eligible()) return false;
    if (g_up.upscaled_serial != g_dx.frame_serial || !g_up.upscale_rt || g_up.upscale_rt_srv < 0) return false;
    if (!g_up.composite_scene_rt) return false;
    uint32_t scene_a = MEM32(0x0072BFC0u);
    uint32_t scene_b = MEM32(0x0072BFC4u);
    if (!scene_a || !scene_b) return false;
    uint32_t cur_scene = g_up.composite_scene_rt->obj;
    uint32_t alt_scene = (cur_scene == scene_a) ? scene_b : ((cur_scene == scene_b) ? scene_a : 0u);
    if (!alt_scene || target_rt->obj != alt_scene) return false;
    if (tex1_obj != cur_scene || tex0_obj == cur_scene) return false;

    uint32_t w = g_up.upscale_rt_w;
    uint32_t h = g_up.upscale_rt_h;
    if (w == 0u || h == 0u) return false;
    ensure_noise_scratch_rt(w, h);
    if (!g_up.noise_scratch_rt || g_up.noise_scratch_rtv < 0) return false;

    dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx_transition(g_up.noise_scratch_rt, &g_up.noise_scratch_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_up.noise_scratch_serial = g_dx.frame_serial;
    if (out_rtv) *out_rtv = dx_rtv_cpu(g_up.noise_scratch_rtv);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_tex1_srv) *out_tex1_srv = g_up.upscale_rt_srv;
    return true;
}

int dx_upscaler_get_post_noise_srv(uint32_t tex_obj) {
    if (!tex_obj || !g_xbox_mem_offset || !dx_is_scene_3d_eligible()) return -1;
    if (g_up.upscaled_serial != g_dx.frame_serial || !g_up.composite_scene_rt) return -1;
    uint32_t scene_a = MEM32(0x0072BFC0u);
    uint32_t scene_b = MEM32(0x0072BFC4u);
    uint32_t cur_scene = g_up.composite_scene_rt->obj;
    uint32_t alt_scene = (cur_scene == scene_a) ? scene_b : ((cur_scene == scene_b) ? scene_a : 0u);
    if (alt_scene && tex_obj == alt_scene && g_up.noise_scratch_serial == g_dx.frame_serial &&
        g_up.noise_scratch_rt && g_up.noise_scratch_srv >= 0) {
        dx_transition(g_up.noise_scratch_rt, &g_up.noise_scratch_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return g_up.noise_scratch_srv;
    }
    if (tex_obj == cur_scene && g_up.upscale_rt && g_up.upscale_rt_srv >= 0) {
        dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return g_up.upscale_rt_srv;
    }
    return -1;
}

void dx_upscaler_begin_frame(void) {
    uint64_t now = SDL_GetTicks();
    if (g_up.last_tick_ms != 0 && now > g_up.last_tick_ms) {
        float dt = static_cast<float>(now - g_up.last_tick_ms);
        g_up.frame_dt_ms = std::clamp(dt, 1.0f, 100.0f);
    } else {
        g_up.frame_dt_ms = 16.667f;
    }
    g_up.last_tick_ms = now;

    g_up.dlss_running_now = false;
    g_up.fsr_running_now = false;
    g_up.composite_scene_rt = nullptr;
    g_up.composite_used_upscaler = false;
    g_up.hudless_src_srv = -1;
    g_up.noise_scratch_serial = 0;

    if (g_up.sl_init_ok && g_up.p_slGetNewFrameToken) {
        g_up.sl_frame_counter++;
        sl::FrameToken *tok = nullptr;
        if (g_up.p_slGetNewFrameToken(tok, &g_up.sl_frame_counter) == sl::Result::eOk && tok) {
            g_up.cur_frame_token = tok;
        }
        bool force_reflex = (g_up.active_fg_sc == FG_SC_DLSS_G && g_sh3_config.dx12_frame_gen);
        sl_apply_reflex_options(force_reflex);
        if (g_up.cur_frame_token) {
            if (g_up.sl_reflex_ok && g_up.p_slReflexSleep) {
                g_up.p_slReflexSleep(*g_up.cur_frame_token);
            }
            if (g_up.sl_pcl_ok && g_up.p_slPCLSetMarker) {
                g_up.p_slPCLSetMarker(sl::PCLMarker::eSimulationStart, *g_up.cur_frame_token);
                g_up.p_slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *g_up.cur_frame_token);
                g_up.p_slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *g_up.cur_frame_token);
            }
        }
    }
}

int dx_upscaler_on_scene_composite(DxRes *scene_rt) {
    if (!scene_rt) return -1;
    DxRes *scene_owner = scene_rt->parent ? scene_rt->parent : scene_rt;
    if (g_up.composite_serial == g_dx.frame_serial) {
        return (g_up.composite_used_upscaler && g_up.composite_scene_rt == scene_owner) ? g_up.upscale_rt_srv : -1;
    }
    if (!dx_is_scene_3d_eligible() || g_dx.mvec_written_serial != g_dx.frame_serial ||
        !g_dx.temporal.cur_cam_valid || g_dx.temporal.frame_mv_draws < 3u) {
        return -1;
    }
    if (!g_dx.scene_color_res || g_dx.scene_color_serial != g_dx.frame_serial ||
        scene_owner != g_dx.scene_color_res) {
        return -1;
    }

    res_ensure_gpu(scene_owner);
    if (!scene_owner->gpu_res) return -1;

    int um = resolved_upscaler_mode();
    if (um == UPSCALER_OFF) {
        g_up.composite_serial = g_dx.frame_serial;
        g_up.composite_scene_rt = scene_owner;
        g_up.composite_used_upscaler = false;
        g_up.hudless_src_srv = scene_owner->srv_cpu_slot;
        g_up.hudless_src_w = scene_owner->w;
        g_up.hudless_src_h = scene_owner->h;
        g_sh3_config.stats.upscale_in_w = scene_owner->w;
        g_sh3_config.stats.upscale_in_h = scene_owner->h;
        g_sh3_config.stats.upscale_out_w = g_dx.sc_w;
        g_sh3_config.stats.upscale_out_h = g_dx.sc_h;
        return -1;
    }

    ID3D12Resource *depth_res = nullptr;
    D3D12_RESOURCE_STATES *depth_state = nullptr;
    uint32_t depth_w = 0, depth_h = 0;
    if (!get_scene_depth_resource(&depth_res, &depth_state, &depth_w, &depth_h) || !g_dx.mvec_rt) {
        return -1;
    }

    uint32_t render_w = scene_owner->w;
    uint32_t render_h = scene_owner->h;
    uint32_t out_w = g_dx.sc_w;
    uint32_t out_h = g_dx.sc_h;
    if (render_w == 0 || render_h == 0 || out_w == 0 || out_h == 0) return -1;
    if (g_dx.mvec_rt_w != render_w || g_dx.mvec_rt_h != render_h) return -1;
    if (depth_w < render_w || depth_h < render_h) return -1;

    ensure_upscale_rt(out_w, out_h);
    if (!g_up.upscale_rt) return -1;

    g_up.composite_serial = g_dx.frame_serial;
    g_up.composite_scene_rt = scene_owner;
    g_up.composite_used_upscaler = false;
    g_up.hudless_src_srv = scene_owner->srv_cpu_slot;
    g_up.hudless_src_w = render_w;
    g_up.hudless_src_h = render_h;

    bool force_reset = g_dx.temporal.camera_cut || (g_up.upscaled_serial + 1u != g_dx.frame_serial);
    bool ok = false;

    if ((um == UPSCALER_DLSS || um == UPSCALER_DLAA) && g_up.sl_dlss_ok &&
        g_up.p_slDLSSSetOptions && g_up.p_slSetTagForFrame && g_up.p_slEvaluateFeature && g_up.cur_frame_token) {
        sl::DLSSMode mode = map_dlss_mode();
        if (static_cast<int>(mode) != g_up.sl_last_dlss_mode ||
            out_w != g_up.sl_last_dlss_out_w || out_h != g_up.sl_last_dlss_out_h) {
            sl::DLSSOptions dopt{};
            dopt.mode = mode;
            dopt.outputWidth = out_w;
            dopt.outputHeight = out_h;
            dopt.preExposure = 1.0f;
            dopt.exposureScale = 1.0f;
            dopt.colorBuffersHDR = sl::Boolean::eFalse;
            dopt.useAutoExposure = sl::Boolean::eTrue;
            dopt.dlaaPreset = sl::DLSSPreset::ePresetK;
            dopt.qualityPreset = sl::DLSSPreset::ePresetK;
            dopt.balancedPreset = sl::DLSSPreset::ePresetK;
            dopt.performancePreset = sl::DLSSPreset::ePresetM;
            dopt.ultraPerformancePreset = sl::DLSSPreset::ePresetL;
            sl::Result or_res = g_up.p_slDLSSSetOptions(kSlViewport, dopt);
            if (or_res == sl::Result::eOk) {
                g_up.sl_last_dlss_mode = static_cast<int>(mode);
                g_up.sl_last_dlss_out_w = out_w;
                g_up.sl_last_dlss_out_h = out_h;
                g_up.sl_dlss_allocated = true;
                force_reset = true;
            } else {
                rt_log("Streamline slDLSSSetOptions failed: %s", sl::getResultAsStr(or_res));
            }
        }

        if (g_up.sl_dlss_allocated) {
            sl_submit_common_constants(render_w, render_h, force_reset);

            dx_transition(scene_owner->gpu_res, &scene_owner->cur_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dx_transition(depth_res, depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            sl::Extent in_ext{0, 0, render_w, render_h};
            sl::Extent out_ext{0, 0, out_w, out_h};

            sl::Resource r_in(sl::ResourceType::eTex2d, scene_owner->gpu_res,
                              static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
            sl::Resource r_out(sl::ResourceType::eTex2d, g_up.upscale_rt,
                               static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            sl::Resource r_depth(sl::ResourceType::eTex2d, depth_res,
                                 static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
            sl::Resource r_mvec(sl::ResourceType::eTex2d, g_dx.mvec_rt,
                                static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));

            sl::ResourceTag tags[4] = {
                sl::ResourceTag(&r_in, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &in_ext),
                sl::ResourceTag(&r_out, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &out_ext),
                sl::ResourceTag(&r_depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &in_ext),
                sl::ResourceTag(&r_mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &in_ext),
            };
            g_up.p_slSetTagForFrame(*g_up.cur_frame_token, kSlViewport, tags, 4u, g_dx.cmd.Get());

            sl::ViewportHandle vp = kSlViewport;
            const sl::BaseStructure *inputs[1] = {&vp};
            sl::Result er = g_up.p_slEvaluateFeature(sl::kFeatureDLSS, *g_up.cur_frame_token, inputs, 1u, g_dx.cmd.Get());
            if (er == sl::Result::eOk) {
                ok = true;
                g_up.dlss_running_now = true;
            } else {
                static uint64_t last_err_frame = 0;
                if (g_dx.frame_serial - last_err_frame > 120u) {
                    rt_log("Streamline DLSS evaluate failed: %s", sl::getResultAsStr(er));
                    last_err_frame = g_dx.frame_serial;
                }
            }
            dx_transition(scene_owner->gpu_res, &scene_owner->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            restore_dx12_graphics_state();
        }
    } else if (um == UPSCALER_FSR && g_up.ffx_upscale_avail && g_up.p_ffxDispatch) {
        uint32_t max_w = std::max(out_w, render_w);
        uint32_t max_h = std::max(out_h, render_h);
        if (ensure_ffx_upscale_ctx(max_w, max_h)) {
            dx_transition(scene_owner->gpu_res, &scene_owner->cur_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dx_transition(depth_res, depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            ffxDispatchDescUpscale dd{};
            dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            dd.commandList = unwrap_native_cmd(g_dx.cmd.Get());
            dd.color = ffxApiGetResourceDX12(scene_owner->gpu_res, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dd.depth = ffxApiGetResourceDX12(depth_res, FFX_API_RESOURCE_STATE_COMPUTE_READ, FFX_API_RESOURCE_USAGE_DEPTHTARGET);
            dd.motionVectors = ffxApiGetResourceDX12(g_dx.mvec_rt, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dd.exposure = ffxApiGetResourceDX12(nullptr, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dd.reactive = ffxApiGetResourceDX12(nullptr, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dd.transparencyAndComposition = ffxApiGetResourceDX12(nullptr, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dd.output = ffxApiGetResourceDX12(g_up.upscale_rt, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            dd.jitterOffset = {g_dx.temporal.jitter_px_x, g_dx.temporal.jitter_px_y};
            dd.motionVectorScale = {1.0f, 1.0f};
            dd.renderSize = {render_w, render_h};
            dd.upscaleSize = {out_w, out_h};
            dd.enableSharpening = !g_sh3_config.dx12_postprocess;
            dd.sharpness = 0.20f;
            dd.frameTimeDelta = g_up.frame_dt_ms;
            dd.preExposure = 1.0f;
            dd.reset = force_reset;
            dd.cameraNear = g_dx.temporal.cam_near;
            dd.cameraFar = g_dx.temporal.cam_far;
            dd.cameraFovAngleVertical = g_dx.temporal.cam_fov_y;
            dd.viewSpaceToMetersFactor = 0.001f;
            dd.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

            ffxReturnCode_t rc = g_up.p_ffxDispatch(&g_up.ffx_upscale_ctx, &dd.header);
            if (rc == FFX_API_RETURN_OK) {
                ok = true;
                g_up.fsr_running_now = true;
            } else {
                static uint64_t last_err_frame = 0;
                if (g_dx.frame_serial - last_err_frame > 120u) {
                    rt_log("FidelityFX FSR upscale dispatch failed (rc=%u)", rc);
                    last_err_frame = g_dx.frame_serial;
                }
            }
            dx_transition(scene_owner->gpu_res, &scene_owner->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            dx_transition(g_up.upscale_rt, &g_up.upscale_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            restore_dx12_graphics_state();
        }
    }

    if (ok) {
        g_up.upscaled_serial = g_dx.frame_serial;
        g_up.composite_used_upscaler = true;
        g_up.hudless_src_srv = g_up.upscale_rt_srv;
        g_up.hudless_src_w = out_w;
        g_up.hudless_src_h = out_h;
        g_sh3_config.stats.upscale_in_w = render_w;
        g_sh3_config.stats.upscale_in_h = render_h;
        g_sh3_config.stats.upscale_out_w = out_w;
        g_sh3_config.stats.upscale_out_h = out_h;
        return g_up.upscale_rt_srv;
    }
    return -1;
}

void dx_upscaler_prepare_present(float vp_x, float vp_y, float vp_w, float vp_h, const float blit_consts[12]) {
    bool eligible = is_gameplay_fg_eligible();
    g_up.fg_running_now = false;

    ID3D12Resource *depth_res = nullptr;
    D3D12_RESOURCE_STATES *depth_state = nullptr;
    uint32_t depth_w = 0, depth_h = 0;
    bool has_depth = eligible && get_scene_depth_resource(&depth_res, &depth_state, &depth_w, &depth_h);
    bool has_mv = eligible && (g_dx.mvec_rt != nullptr) && (g_dx.mvec_rt_w > 0) && (g_dx.mvec_rt_h > 0);
    if (!has_depth || !has_mv) eligible = false;

    if (g_up.active_fg_sc == FG_SC_DLSS_G) {
        if (eligible && g_up.cur_frame_token && g_up.p_slSetTagForFrame) {
            render_hudless_buffer(vp_x, vp_y, vp_w, vp_h, blit_consts);
            if (g_up.hudless_rt) {
                uint32_t rw = g_dx.mvec_rt_w;
                uint32_t rh = g_dx.mvec_rt_h;
                sl_submit_common_constants(rw, rh);

                D3D12_RESOURCE_STATES read_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                dx_transition(depth_res, depth_state, read_state);
                dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, read_state);
                dx_transition(g_up.hudless_rt, &g_up.hudless_rt_state, read_state);

                sl::Extent mv_ext{0, 0, rw, rh};
                sl::Extent disp_ext{0, 0, g_dx.sc_w, g_dx.sc_h};
                sl::Resource r_depth(sl::ResourceType::eTex2d, depth_res, static_cast<uint32_t>(read_state));
                sl::Resource r_mvec(sl::ResourceType::eTex2d, g_dx.mvec_rt, static_cast<uint32_t>(read_state));
                sl::Resource r_hudless(sl::ResourceType::eTex2d, g_up.hudless_rt, static_cast<uint32_t>(read_state));

                sl::ResourceTag tags[3] = {
                    sl::ResourceTag(&r_depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &mv_ext),
                    sl::ResourceTag(&r_mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &mv_ext),
                    sl::ResourceTag(&r_hudless, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &disp_ext),
                };
                sl::Result tr = g_up.p_slSetTagForFrame(*g_up.cur_frame_token, kSlViewport, tags, 3u, g_dx.cmd.Get());
                if (tr == sl::Result::eOk) {
                    g_up.sl_dlssg_tags_set = true;
                    sl_set_dlssg_active(true, rw, rh, g_dx.sc_w, g_dx.sc_h);
                    g_up.fg_running_now = g_up.sl_dlssg_active_opt;
                } else {
                    sl_set_dlssg_active(false, rw, rh, g_dx.sc_w, g_dx.sc_h);
                }
            }
        } else {
            sl_set_dlssg_active(false, g_dx.mvec_rt_w, g_dx.mvec_rt_h, g_dx.sc_w, g_dx.sc_h);
            sl_clear_dlssg_tags();
        }
    } else if (g_up.active_fg_sc == FG_SC_FSR_FG && g_up.p_ffxConfigure && g_up.p_ffxDispatch) {
        uint32_t rw = g_dx.mvec_rt_w ? g_dx.mvec_rt_w : g_dx.sc_w;
        uint32_t rh = g_dx.mvec_rt_h ? g_dx.mvec_rt_h : g_dx.sc_h;
        if (ensure_ffx_fg_ctx(g_dx.sc_w, g_dx.sc_h, rw, rh)) {
            uint64_t fid = ++g_up.ffx_frame_id;
            bool run_fg = false;
            if (eligible) {
                render_hudless_buffer(vp_x, vp_y, vp_w, vp_h, blit_consts);
                if (g_up.hudless_rt) {
                    dx_transition(depth_res, depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    dx_transition(g_up.hudless_rt, &g_up.hudless_rt_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    run_fg = true;
                }
            }

            ffxConfigureDescFrameGeneration cfg{};
            cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            cfg.swapChain = g_dx.swapchain.Get();
            cfg.presentCallback = nullptr;
            cfg.presentCallbackUserContext = nullptr;
            cfg.frameGenerationCallback = ffx_fg_dispatch_callback;
            cfg.frameGenerationCallbackUserContext = &g_up.ffx_fg_ctx;
            cfg.frameGenerationEnabled = run_fg;
            cfg.allowAsyncWorkloads = false;
            cfg.HUDLessColor = run_fg ? ffxApiGetResourceDX12(g_up.hudless_rt, FFX_API_RESOURCE_STATE_COMPUTE_READ) : FfxApiResource{};
            cfg.flags = 0u;
            cfg.onlyPresentGenerated = false;
            cfg.generationRect.left = static_cast<int32_t>(vp_x);
            cfg.generationRect.top = static_cast<int32_t>(vp_y);
            cfg.generationRect.width = static_cast<int32_t>(vp_w);
            cfg.generationRect.height = static_cast<int32_t>(vp_h);
            cfg.frameID = fid;

            ffxReturnCode_t cr = g_up.p_ffxConfigure(&g_up.ffx_fg_ctx, &cfg.header);
            if (cr == FFX_API_RETURN_OK && run_fg) {
                ffxDispatchDescFrameGenerationPrepareV2 prep{};
                prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
                prep.frameID = fid;
                prep.flags = 0u;
                prep.commandList = unwrap_native_cmd(g_dx.cmd.Get());
                prep.renderSize = {rw, rh};
                prep.jitterOffset = {g_dx.temporal.jitter_px_x, g_dx.temporal.jitter_px_y};
                prep.motionVectorScale = {1.0f, 1.0f};
                prep.frameTimeDelta = g_up.frame_dt_ms;
                prep.reset = g_dx.temporal.camera_cut;
                prep.cameraNear = g_dx.temporal.cam_near;
                prep.cameraFar = g_dx.temporal.cam_far;
                prep.cameraFovAngleVertical = g_dx.temporal.cam_fov_y;
                prep.viewSpaceToMetersFactor = 0.001f;
                prep.depth = ffxApiGetResourceDX12(depth_res, FFX_API_RESOURCE_STATE_COMPUTE_READ, FFX_API_RESOURCE_USAGE_DEPTHTARGET);
                prep.motionVectors = ffxApiGetResourceDX12(g_dx.mvec_rt, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                extract_camera_basis(g_dx.temporal.cur_view, g_dx.temporal.cur_proj,
                                     prep.cameraPosition, prep.cameraRight, prep.cameraUp, prep.cameraForward);

                ffxReturnCode_t pr = g_up.p_ffxDispatch(&g_up.ffx_fg_ctx, &prep.header);
                if (pr == FFX_API_RETURN_OK) {
                    g_up.fg_running_now = true;
                } else {
                    static uint64_t last_fg_err = 0;
                    if (g_dx.frame_serial - last_fg_err > 120u) {
                        rt_log("FidelityFX FSR-FG PrepareV2 failed (rc=%u)", pr);
                        last_fg_err = g_dx.frame_serial;
                    }
                }
                restore_dx12_graphics_state();
            }
        }
    }

    update_telemetry();
}

bool dx_upscaler_force_vsync_off(void) {
    if (g_up.active_fg_sc == FG_SC_DLSS_G && g_up.sl_dlssg_active_opt) {
        if (!g_up.sl_dlssg_vsync_ok || g_up.sl_dlssg_vsync_off_req) return true;
    }
    return false;
}

void dx_upscaler_pre_present(void) {
    if (g_up.sl_pcl_ok && g_up.p_slPCLSetMarker && g_up.cur_frame_token) {
        g_up.p_slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *g_up.cur_frame_token);
        g_up.p_slPCLSetMarker(sl::PCLMarker::ePresentStart, *g_up.cur_frame_token);
    }
}

void dx_upscaler_post_present(void) {
    if (g_up.sl_pcl_ok && g_up.p_slPCLSetMarker && g_up.cur_frame_token) {
        g_up.p_slPCLSetMarker(sl::PCLMarker::ePresentEnd, *g_up.cur_frame_token);
    }
    if (g_up.active_fg_sc == FG_SC_DLSS_G && g_up.p_slDLSSGGetState && g_up.sl_dlssg_active_opt) {
        sl::DLSSGState gs{};
        if (g_up.p_slDLSSGGetState(kSlViewport, gs, nullptr) == sl::Result::eOk) {
            if (gs.status != sl::DLSSGStatus::eOk) {
                static uint32_t last_bad_status = 0;
                uint32_t sv = static_cast<uint32_t>(gs.status);
                if (sv != last_bad_status) {
                    rt_log("Streamline DLSS-G status error 0x%X; disabling FG for safety", sv);
                    last_bad_status = sv;
                }
                sl_set_dlssg_active(false, g_dx.mvec_rt_w, g_dx.mvec_rt_h, g_dx.sc_w, g_dx.sc_h);
            } else {
                uint32_t presented = std::max(1u, gs.numFramesActuallyPresented);
                g_sh3_config.stats.dlssg_presented_frames = presented;
                g_up.sl_fg_present_accum += presented;
                g_up.sl_fg_frame_accum++;
                uint64_t now = SDL_GetTicks();
                if (g_up.sl_fg_fps_t0 == 0) g_up.sl_fg_fps_t0 = now;
                if (now - g_up.sl_fg_fps_t0 >= 500u) {
                    g_sh3_config.stats.effective_fps = static_cast<float>(g_up.sl_fg_present_accum) * 1000.0f /
                                                       static_cast<float>(now - g_up.sl_fg_fps_t0);
                    g_up.sl_fg_present_accum = 0;
                    g_up.sl_fg_frame_accum = 0;
                    g_up.sl_fg_fps_t0 = now;
                }
            }
        }
    }
}

void dx_upscaler_shutdown(void) {
    destroy_ffx_upscale_ctx();
    destroy_current_swapchain();

    if (g_up.upscale_rt) { g_up.upscale_rt->Release(); g_up.upscale_rt = nullptr; }
    if (g_up.upscale_rt_alloc) { g_up.upscale_rt_alloc->Release(); g_up.upscale_rt_alloc = nullptr; }
    if (g_up.hudless_rt) { g_up.hudless_rt->Release(); g_up.hudless_rt = nullptr; }
    if (g_up.hudless_rt_alloc) { g_up.hudless_rt_alloc->Release(); g_up.hudless_rt_alloc = nullptr; }
    if (g_up.noise_scratch_rt) { g_up.noise_scratch_rt->Release(); g_up.noise_scratch_rt = nullptr; }
    if (g_up.noise_scratch_alloc) { g_up.noise_scratch_alloc->Release(); g_up.noise_scratch_alloc = nullptr; }

    if (g_up.sl_init_ok) {
        if (g_up.sl_dlss_allocated && g_up.p_slFreeResources) {
            g_up.p_slFreeResources(sl::kFeatureDLSS, kSlViewport);
            g_up.sl_dlss_allocated = false;
        }
        if (g_up.p_slShutdown) {
            g_up.p_slShutdown();
        }
        g_up.sl_init_ok = false;
    }

    g_up.native_queue.Reset();
    g_up.native_device.Reset();
    g_up.native_factory.Reset();

    if (g_up.ffx_mod) {
        FreeLibrary(g_up.ffx_mod);
        g_up.ffx_mod = nullptr;
    }
    if (g_up.sl_mod) {
        FreeLibrary(g_up.sl_mod);
        g_up.sl_mod = nullptr;
    }
}

bool dx_upscaler_dlss_available(void) { return g_up.sl_dlss_ok; }
bool dx_upscaler_dlssg_available(void) { return g_up.sl_dlssg_ok; }
bool dx_upscaler_reflex_available(void) { return g_up.sl_reflex_ok && g_up.sl_reflex_ll_avail; }
bool dx_upscaler_fsr_available(void) { return g_up.ffx_upscale_avail; }
bool dx_upscaler_fsr_fg_available(void) { return g_up.ffx_fg_avail; }
bool dx_upscaler_fg_any_available(void) { return g_up.sl_dlssg_ok || g_up.ffx_fg_avail; }

const char *dx_upscaler_fg_resolved_label(void) {
    FgSwapchainKind k = desired_fg_swapchain();
    if (k == FG_SC_DLSS_G) return "On (DLSS)";
    if (k == FG_SC_FSR_FG) return "On (FSR)";
    return "Off";
}
