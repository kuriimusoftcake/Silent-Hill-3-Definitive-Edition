#include "d3d12_backend.h"
#include "d3d12_aa.h"
#include "d3d12_upscaler.h"
#include "../game/definitive_ui.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

struct AaTex {
    ID3D12Resource *res = nullptr;
    D3D12MA::Allocation *alloc = nullptr;
    int rtv = -1;
    int dsv = -1;
    int srv = -1;
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t samples = 1;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct AaState {
    bool initialized = false;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> fxaa_pso;
    ComPtr<ID3D12PipelineState> smaa_edge_pso;
    ComPtr<ID3D12PipelineState> smaa_weight_pso;
    ComPtr<ID3D12PipelineState> smaa_blend_pso;
    ComPtr<ID3D12PipelineState> msaa_depth_pso;

    AaTex smaa_area_tex;
    AaTex smaa_search_tex;
    AaTex smaa_edges_rt;
    AaTex smaa_weights_rt;
    AaTex aa_out_rt;

    AaTex msaa_color;
    AaTex msaa_ds;
    AaTex msaa_mvec;
    DxRes *msaa_target_rt = nullptr;
    bool msaa_bound = false;
    bool msaa_needs_resolve = false;
    bool msaa_has_mvec = false;
    uint32_t msaa_bound_n = 1;
    uint64_t msaa_mvec_cleared_serial = 0;
};

static AaState g_aa;

static void free_aa_tex(AaTex &t, bool defer) {
    if (!t.res) return;
    if (defer && g_dx.initialized) {
        dx_defer_release({t.res, t.alloc, t.rtv, t.dsv, t.srv});
    } else {
        t.res->Release();
        if (t.alloc) t.alloc->Release();
    }
    t = AaTex{};
}

static bool ensure_aa_rt(AaTex &t, uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t samples = 1u) {
    if (w == 0 || h == 0) return false;
    if (t.res && t.w == w && t.h == h && t.fmt == fmt && t.samples == samples) return true;
    free_aa_tex(t, true);

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = samples;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE cv{};
    cv.Format = fmt;
    cv.Color[0] = cv.Color[1] = cv.Color[2] = cv.Color[3] = 0.0f;

    D3D12_RESOURCE_STATES init_st = (samples > 1u)
        ? D3D12_RESOURCE_STATE_RENDER_TARGET
        : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, init_st, &cv, &t.alloc, IID_PPV_ARGS(&t.res));
    if (FAILED(hr)) {
        rt_log("DX12 AA RT alloc failed (%ux%u fmt=%u msaa=%u hr=0x%08X)", w, h, static_cast<unsigned>(fmt), samples, static_cast<unsigned>(hr));
        return false;
    }
    t.w = w;
    t.h = h;
    t.samples = samples;
    t.fmt = fmt;
    t.state = init_st;

    t.rtv = dx_alloc_rtv_slot();
    D3D12_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = fmt;
    rtvd.ViewDimension = (samples > 1u) ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
    g_dx.device->CreateRenderTargetView(t.res, &rtvd, dx_rtv_cpu(t.rtv));

    if (samples == 1u) {
        t.srv = dx_alloc_srv_cpu_slot();
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = fmt;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = 1;
        g_dx.device->CreateShaderResourceView(t.res, &srvd, dx_srv_cpu(t.srv));
    }
    return true;
}

static bool ensure_msaa_ds(AaTex &t, uint32_t w, uint32_t h, uint32_t samples) {
    if (w == 0 || h == 0 || samples <= 1u) return false;
    if (t.res && t.w == w && t.h == h && t.samples == samples) return true;
    free_aa_tex(t, true);

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    rd.SampleDesc.Count = samples;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    cv.DepthStencil.Depth = 1.0f;
    cv.DepthStencil.Stencil = 0;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, &t.alloc, IID_PPV_ARGS(&t.res));
    if (FAILED(hr)) {
        rt_log("DX12 MSAA DS alloc failed (%ux%u msaa=%u hr=0x%08X)", w, h, samples, static_cast<unsigned>(hr));
        return false;
    }
    t.w = w;
    t.h = h;
    t.samples = samples;
    t.fmt = DXGI_FORMAT_R32G8X24_TYPELESS;
    t.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;

    t.dsv = dx_alloc_dsv_slot();
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
    dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
    g_dx.device->CreateDepthStencilView(t.res, &dsvd, dx_dsv_cpu(t.dsv));

    t.srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    g_dx.device->CreateShaderResourceView(t.res, &srvd, dx_srv_cpu(t.srv));
    return true;
}

static void smaa_calc_area(int e1, int e2, float d1, float d2, float &out_a1, float &out_a2) {
    out_a1 = 0.0f;
    out_a2 = 0.0f;
    float d = d1 + d2;
    if (d <= 0.001f) return;

    auto trap = [](float y1, float y2) -> float {
        return 0.5f * (fabsf(y1) + fabsf(y2));
    };

    float y_left = 0.0f;
    float y_right = 0.0f;
    if (e1 == 0 && e2 == 0) return;

    if (e1 == 1 && e2 == 0) {
        y_left = 0.5f; y_right = 0.0f;
    } else if (e1 == 0 && e2 == 1) {
        y_left = 0.0f; y_right = 0.5f;
    } else if (e1 == 3 && e2 == 0) {
        y_left = -0.5f; y_right = 0.0f;
    } else if (e1 == 0 && e2 == 3) {
        y_left = 0.0f; y_right = -0.5f;
    } else if (e1 == 1 && e2 == 3) {
        y_left = 0.5f; y_right = -0.5f;
    } else if (e1 == 3 && e2 == 1) {
        y_left = -0.5f; y_right = 0.5f;
    } else if (e1 == 1 && e2 == 1) {
        y_left = 0.5f; y_right = 0.5f;
    } else if (e1 == 3 && e2 == 3) {
        y_left = -0.5f; y_right = -0.5f;
    } else if (e1 == 4 && e2 == 0) {
        y_left = 0.5f; y_right = 0.0f;
    } else if (e1 == 0 && e2 == 4) {
        y_left = 0.0f; y_right = 0.5f;
    } else if (e1 == 4 && e2 == 4) {
        y_left = 0.5f; y_right = 0.5f;
    } else {
        return;
    }

    float t0 = d1 / d;
    float t1 = (d1 + 1.0f) / d;
    t0 = std::clamp(t0, 0.0f, 1.0f);
    t1 = std::clamp(t1, 0.0f, 1.0f);
    float y0 = y_left + (y_right - y_left) * t0;
    float y1 = y_left + (y_right - y_left) * t1;
    if (y0 * y1 < 0.0f) {
        float x_cross = fabsf(y0) / (fabsf(y0) + fabsf(y1));
        float a_neg = 0.5f * fabsf(y0) * x_cross;
        float a_pos = 0.5f * fabsf(y1) * (1.0f - x_cross);
        if (y0 > 0.0f) { out_a1 = a_neg; out_a2 = a_pos; }
        else { out_a2 = a_neg; out_a1 = a_pos; }
    } else {
        float a = trap(y0, y1);
        if (y0 + y1 > 0.0f) out_a1 = a;
        else out_a2 = a;
    }
    out_a1 = std::clamp(out_a1, 0.0f, 1.0f);
    out_a2 = std::clamp(out_a2, 0.0f, 1.0f);
}

static void upload_static_lut(AaTex &t, uint32_t w, uint32_t h, DXGI_FORMAT fmt, const uint8_t *data, uint32_t bpp) {
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, &t.alloc, IID_PPV_ARGS(&t.res)))) {
        return;
    }
    t.w = w; t.h = h; t.fmt = fmt; t.samples = 1;

    UINT row_pitch = ((w * bpp) + 255u) & ~255u;
    UINT total_bytes = row_pitch * h;
    D3D12_RESOURCE_DESC ud{};
    ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ud.Width = total_bytes;
    ud.Height = 1;
    ud.DepthOrArraySize = 1;
    ud.MipLevels = 1;
    ud.SampleDesc.Count = 1;
    ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12MA::ALLOCATION_DESC uad{};
    uad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
    ID3D12Resource *up = nullptr;
    D3D12MA::Allocation *up_alloc = nullptr;
    if (FAILED(g_dx.allocator->CreateResource(&uad, &ud, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &up_alloc, IID_PPV_ARGS(&up)))) {
        return;
    }
    uint8_t *mapped = nullptr;
    D3D12_RANGE nr{0, 0};
    up->Map(0, &nr, reinterpret_cast<void **>(&mapped));
    for (uint32_t y = 0; y < h; y++) {
        memcpy(mapped + static_cast<size_t>(y) * row_pitch, data + static_cast<size_t>(y) * w * bpp, w * bpp);
    }
    up->Unmap(0, nullptr);

    dx_begin_frame_if_needed();
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = t.res;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = up;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = fmt;
    src.PlacedFootprint.Footprint.Width = w;
    src.PlacedFootprint.Footprint.Height = h;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = row_pitch;
    g_dx.cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    t.state = D3D12_RESOURCE_STATE_COPY_DEST;
    dx_transition(t.res, &t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx_flush_and_reopen_cmd();
    up->Release();
    up_alloc->Release();

    t.srv = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = fmt;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    g_dx.device->CreateShaderResourceView(t.res, &srvd, dx_srv_cpu(t.srv));
}

static void build_smaa_luts(void) {
    static constexpr uint32_t kAreaW = 160u;
    static constexpr uint32_t kAreaH = 560u;
    std::vector<uint8_t> area(static_cast<size_t>(kAreaW) * kAreaH * 2u, 0u);
    static const int kPat[5] = {0, 1, 2, 3, 4};
    for (int py = 0; py < 5; py++) {
        for (int px = 0; px < 5; px++) {
            for (int dy = 0; dy < 16; dy++) {
                for (int dx = 0; dx < 16; dx++) {
                    float d1 = static_cast<float>(dx * dx);
                    float d2 = static_cast<float>(dy * dy);
                    float a1 = 0.0f, a2 = 0.0f;
                    smaa_calc_area(kPat[px], kPat[py], d1, d2, a1, a2);
                    uint32_t x = static_cast<uint32_t>(px * 16 + dx);
                    uint32_t y = static_cast<uint32_t>(py * 16 + dy);
                    if (x < kAreaW && y < kAreaH) {
                        size_t off = (static_cast<size_t>(y) * kAreaW + x) * 2u;
                        area[off + 0] = static_cast<uint8_t>(a1 * 255.0f + 0.5f);
                        area[off + 1] = static_cast<uint8_t>(a2 * 255.0f + 0.5f);
                    }
                }
            }
        }
    }
    upload_static_lut(g_aa.smaa_area_tex, kAreaW, kAreaH, DXGI_FORMAT_R8G8_UNORM, area.data(), 2u);

    std::vector<uint8_t> search(66u * 33u, 0u);
    upload_static_lut(g_aa.smaa_search_tex, 66u, 33u, DXGI_FORMAT_R8_UNORM, search.data(), 1u);
}

static const char *kAaShadersHlsl = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}

Texture2D gTex0 : register(t0);
Texture2D gTex1 : register(t1);
Texture2D gTex2 : register(t2);
Texture2DMS<float> gDepthMs : register(t3);
SamplerState gLin : register(s0);
SamplerState gPt : register(s1);

cbuffer AaParams : register(b0) {
    float4 p0;
    float4 p1;
};

float luma(float3 c) {
    return dot(c, float3(0.299, 0.587, 0.114));
}

float4 ps_fxaa(VSOut inp) : SV_Target {
    float2 rcp = p0.xy;
    float2 uv = inp.uv;
    float3 rgbM  = gTex0.SampleLevel(gLin, uv, 0).rgb;
    float3 rgbNW = gTex0.SampleLevel(gLin, uv + float2(-rcp.x, -rcp.y), 0).rgb;
    float3 rgbNE = gTex0.SampleLevel(gLin, uv + float2( rcp.x, -rcp.y), 0).rgb;
    float3 rgbSW = gTex0.SampleLevel(gLin, uv + float2(-rcp.x,  rcp.y), 0).rgb;
    float3 rgbSE = gTex0.SampleLevel(gLin, uv + float2( rcp.x,  rcp.y), 0).rgb;
    float3 rgbN  = gTex0.SampleLevel(gLin, uv + float2( 0.0,   -rcp.y), 0).rgb;
    float3 rgbS  = gTex0.SampleLevel(gLin, uv + float2( 0.0,    rcp.y), 0).rgb;
    float3 rgbW  = gTex0.SampleLevel(gLin, uv + float2(-rcp.x,  0.0),   0).rgb;
    float3 rgbE  = gTex0.SampleLevel(gLin, uv + float2( rcp.x,  0.0),   0).rgb;

    float lM = luma(rgbM);
    float lN = luma(rgbN); float lS = luma(rgbS);
    float lW = luma(rgbW); float lE = luma(rgbE);
    float lNW = luma(rgbNW); float lNE = luma(rgbNE);
    float lSW = luma(rgbSW); float lSE = luma(rgbSE);

    float lMin = min(lM, min(min(lN, lS), min(lW, lE)));
    float lMax = max(lM, max(max(lN, lS), max(lW, lE)));
    float range = lMax - lMin;
    if (range < max(0.055, lMax * 0.125)) {
        return float4(rgbM, 1.0);
    }

    float lAvg = (2.0 * (lN + lS + lW + lE) + (lNW + lNE + lSW + lSE)) / 12.0;
    float subpixA = saturate(abs(lAvg - lM) / range);
    float subpixB = (-2.0 * subpixA + 3.0) * subpixA * subpixA;
    float subpixBlend = subpixB * subpixB * 0.72;

    float edgeH = abs(-2.0 * lW + lNW + lSW) + abs(-2.0 * lM + lN + lS) * 2.0 + abs(-2.0 * lE + lNE + lSE);
    float edgeV = abs(-2.0 * lN + lNW + lNE) + abs(-2.0 * lM + lW + lE) * 2.0 + abs(-2.0 * lS + lSW + lSE);
    bool isHorz = (edgeH >= edgeV);

    float l1 = isHorz ? lN : lW;
    float l2 = isHorz ? lS : lE;
    float g1 = abs(l1 - lM);
    float g2 = abs(l2 - lM);
    bool is1Steep = (g1 >= g2);
    float gradScaled = 0.25 * max(g1, g2);
    float stepLen = isHorz ? rcp.y : rcp.x;
    float lLocalAvg = is1Steep ? (0.5 * (l1 + lM)) : (0.5 * (l2 + lM));
    if (is1Steep) stepLen = -stepLen;

    float2 curUv = uv;
    if (isHorz) curUv.y += stepLen * 0.5;
    else curUv.x += stepLen * 0.5;

    float2 off = isHorz ? float2(rcp.x, 0.0) : float2(0.0, rcp.y);
    float2 uv1 = curUv - off;
    float2 uv2 = curUv + off;
    float lEnd1 = luma(gTex0.SampleLevel(gLin, uv1, 0).rgb) - lLocalAvg;
    float lEnd2 = luma(gTex0.SampleLevel(gLin, uv2, 0).rgb) - lLocalAvg;
    bool done1 = abs(lEnd1) >= gradScaled;
    bool done2 = abs(lEnd2) >= gradScaled;
    if (!done1) uv1 -= off;
    if (!done2) uv2 += off;

    static const float kSteps[7] = {1.0, 1.5, 2.0, 2.0, 2.0, 4.0, 8.0};
    for (int i = 0; i < 7; i++) {
        if (done1 && done2) break;
        if (!done1) {
            lEnd1 = luma(gTex0.SampleLevel(gLin, uv1, 0).rgb) - lLocalAvg;
            done1 = abs(lEnd1) >= gradScaled;
            if (!done1) uv1 -= off * kSteps[i];
        }
        if (!done2) {
            lEnd2 = luma(gTex0.SampleLevel(gLin, uv2, 0).rgb) - lLocalAvg;
            done2 = abs(lEnd2) >= gradScaled;
            if (!done2) uv2 += off * kSteps[i];
        }
    }

    float d1 = isHorz ? (uv.x - uv1.x) : (uv.y - uv1.y);
    float d2 = isHorz ? (uv2.x - uv.x) : (uv2.y - uv.y);
    bool isD1Closer = (d1 < d2);
    float dMin = min(d1, d2);
    float span = max(d1 + d2, 1e-6);
    float pxOff = -dMin / span + 0.5;
    bool lMltAvg = (lM < lLocalAvg);
    bool goodSpan = ((isD1Closer ? lEnd1 : lEnd2) < 0.0) != lMltAvg;
    float finalOff = max(goodSpan ? pxOff : 0.0, subpixBlend);

    float2 finalUv = uv;
    if (isHorz) finalUv.y += finalOff * stepLen;
    else finalUv.x += finalOff * stepLen;
    return float4(gTex0.SampleLevel(gLin, finalUv, 0).rgb, 1.0);
}

float4 ps_smaa_edge(VSOut inp) : SV_Target {
    float2 rcp = p0.xy;
    float2 uv = inp.uv;
    float thr = 0.075;
    float3 c  = gTex0.SampleLevel(gPt, uv, 0).rgb;
    float3 cL = gTex0.SampleLevel(gPt, uv + float2(-rcp.x, 0.0), 0).rgb;
    float3 cT = gTex0.SampleLevel(gPt, uv + float2(0.0, -rcp.y), 0).rgb;
    float3 cR = gTex0.SampleLevel(gPt, uv + float2( rcp.x, 0.0), 0).rgb;
    float3 cB = gTex0.SampleLevel(gPt, uv + float2(0.0,  rcp.y), 0).rgb;
    float3 cLL = gTex0.SampleLevel(gPt, uv + float2(-2.0 * rcp.x, 0.0), 0).rgb;
    float3 cTT = gTex0.SampleLevel(gPt, uv + float2(0.0, -2.0 * rcp.y), 0).rgb;

    float3 dL3 = abs(c - cL); float dL = max(dL3.r, max(dL3.g, dL3.b));
    float3 dT3 = abs(c - cT); float dT = max(dT3.r, max(dT3.g, dT3.b));
    float2 edges = step(float2(thr, thr), float2(dL, dT));
    if (dot(edges, float2(1.0, 1.0)) == 0.0) return float4(0.0, 0.0, 0.0, 0.0);

    float3 dR3 = abs(c - cR); float dR = max(dR3.r, max(dR3.g, dR3.b));
    float3 dB3 = abs(c - cB); float dB = max(dB3.r, max(dB3.g, dB3.b));
    float3 dLL3 = abs(cL - cLL); float dLL = max(dLL3.r, max(dLL3.g, dLL3.b));
    float3 dTT3 = abs(cT - cTT); float dTT = max(dTT3.r, max(dTT3.g, dTT3.b));
    float maxD = max(max(dL, dT), max(max(dR, dB), max(dLL, dTT)));
    edges *= step(maxD * 0.5, float2(dL, dT));
    return float4(edges, 0.0, 0.0);
}

float smaa_search_x(float2 uv, float dir, float2 rcp) {
    float2 p = uv;
    float dist = 0.0;
    for (int i = 0; i < 16; i++) {
        p.x += dir * rcp.x;
        float2 e = gTex0.SampleLevel(gPt, p, 0).rg;
        if (e.g < 0.5) break;
        dist += 1.0;
    }
    return dist;
}

float smaa_search_y(float2 uv, float dir, float2 rcp) {
    float2 p = uv;
    float dist = 0.0;
    for (int i = 0; i < 16; i++) {
        p.y += dir * rcp.y;
        float2 e = gTex0.SampleLevel(gPt, p, 0).rg;
        if (e.r < 0.5) break;
        dist += 1.0;
    }
    return dist;
}

float2 smaa_area_lookup(float d1, float d2, float e1, float e2) {
    float tot = d1 + d2;
    if (tot < 0.5) return float2(0.0, 0.0);
    float2 tc = float2(round(4.0 * e1) * 16.0 + sqrt(d1) * 4.0,
                       round(4.0 * e2) * 16.0 + sqrt(d2) * 4.0);
    tc = (tc + 0.5) / float2(160.0, 560.0);
    return gTex1.SampleLevel(gLin, tc, 0).rg;
}

float4 ps_smaa_weight(VSOut inp) : SV_Target {
    float2 rcp = p0.xy;
    float2 uv = inp.uv;
    float4 w = float4(0.0, 0.0, 0.0, 0.0);
    float2 e = gTex0.SampleLevel(gPt, uv, 0).rg;

    if (e.g > 0.5) {
        float dL = smaa_search_x(uv, -1.0, rcp);
        float dR = smaa_search_x(uv,  1.0, rcp);
        float e1 = gTex0.SampleLevel(gLin, uv + float2(-(dL + 0.25) * rcp.x, -0.25 * rcp.y), 0).r;
        float e2 = gTex0.SampleLevel(gLin, uv + float2( (dR + 1.25) * rcp.x, -0.25 * rcp.y), 0).r;
        w.rg = smaa_area_lookup(dL, dR, e1, e2);
    }
    if (e.r > 0.5) {
        float dU = smaa_search_y(uv, -1.0, rcp);
        float dD = smaa_search_y(uv,  1.0, rcp);
        float e1 = gTex0.SampleLevel(gLin, uv + float2(-0.25 * rcp.x, -(dU + 0.25) * rcp.y), 0).g;
        float e2 = gTex0.SampleLevel(gLin, uv + float2(-0.25 * rcp.x,  (dD + 1.25) * rcp.y), 0).g;
        w.ba = smaa_area_lookup(dU, dD, e1, e2);
    }
    return w;
}

float4 ps_smaa_blend(VSOut inp) : SV_Target {
    float2 rcp = p0.xy;
    float2 uv = inp.uv;
    float4 a;
    a.x = gTex1.SampleLevel(gPt, uv + float2(rcp.x, 0.0), 0).a;
    a.y = gTex1.SampleLevel(gPt, uv + float2(0.0, rcp.y), 0).g;
    a.wz = gTex1.SampleLevel(gPt, uv, 0).xz;

    if (dot(a, float4(1.0, 1.0, 1.0, 1.0)) < 1e-5) {
        return gTex0.SampleLevel(gPt, uv, 0);
    }
    bool h = max(a.x, a.z) > max(a.y, a.w);
    float4 bOff = float4(0.0, a.y, 0.0, a.w);
    float2 bW = a.yw;
    if (h) {
        bOff = float4(a.x, 0.0, a.z, 0.0);
        bW = a.xz;
    }
    bW /= max(dot(bW, float2(1.0, 1.0)), 1e-5);
    float2 uv1 = uv + bOff.xy * rcp;
    float2 uv2 = uv - bOff.zw * rcp;
    float4 col = bW.x * gTex0.SampleLevel(gLin, uv1, 0) + bW.y * gTex0.SampleLevel(gLin, uv2, 0);
    return float4(col.rgb, 1.0);
}

float ps_msaa_depth_resolve(VSOut inp) : SV_Depth {
    uint2 dim;
    uint nsamp;
    gDepthMs.GetDimensions(dim.x, dim.y, nsamp);
    int2 pix = clamp(int2(inp.pos.xy), int2(0, 0), int2(dim) - 1);
    float best = 1.0;
    for (uint s = 0u; s < nsamp; s++) {
        best = min(best, gDepthMs.Load(pix, s));
    }
    return best;
}
)";

}

uint32_t dx_aa_msaa_samples(void) {
    if (dx_upscaler_is_scaling_active()) return 1u;
    if (g_sh3_config.dx12_aa_mode == AA_MSAA_2X) return 2u;
    if (g_sh3_config.dx12_aa_mode == AA_MSAA_4X) return 4u;
    return 1u;
}

bool dx_aa_is_msaa_bound(void) {
    return g_aa.msaa_bound;
}

uint32_t dx_aa_bound_sample_count(void) {
    return g_aa.msaa_bound ? g_aa.msaa_bound_n : 1u;
}

void dx_aa_init(void) {
    if (g_aa.initialized || !g_dx.device) return;

    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 4;
    srv_range.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &srv_range;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.ShaderRegister = 0;
    params[1].Constants.Num32BitValues = 8;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC samps[2] = {};
    samps[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samps[0].AddressU = samps[0].AddressV = samps[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samps[0].MaxLOD = D3D12_FLOAT32_MAX;
    samps[0].ShaderRegister = 0;
    samps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    samps[1] = samps[0];
    samps[1].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samps[1].ShaderRegister = 1;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = params;
    rsd.NumStaticSamplers = 2;
    rsd.pStaticSamplers = samps;

    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return;
    if (FAILED(g_dx.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_aa.rs)))) return;

    ComPtr<ID3DBlob> vs;
    if (FAILED(D3DCompile(kAaShadersHlsl, strlen(kAaShadersHlsl), "aa.hlsl", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs, &err))) {
        rt_fatal("AA VS compile failed: %s", err ? static_cast<const char *>(err->GetBufferPointer()) : "");
    }

    auto make_pso = [&](const char *ps_entry, DXGI_FORMAT rtv_fmt, DXGI_FORMAT dsv_fmt, ComPtr<ID3D12PipelineState> &out) {
        ComPtr<ID3DBlob> ps;
        err.Reset();
        if (FAILED(D3DCompile(kAaShadersHlsl, strlen(kAaShadersHlsl), "aa.hlsl", nullptr, nullptr, ps_entry, "ps_5_0", 0, 0, &ps, &err))) {
            rt_fatal("AA PS %s compile failed: %s", ps_entry, err ? static_cast<const char *>(err->GetBufferPointer()) : "");
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_aa.rs.Get();
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.SampleDesc.Count = 1;
        if (rtv_fmt != DXGI_FORMAT_UNKNOWN) {
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = rtv_fmt;
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        if (dsv_fmt != DXGI_FORMAT_UNKNOWN) {
            pd.DSVFormat = dsv_fmt;
            pd.DepthStencilState.DepthEnable = TRUE;
            pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        }
        if (FAILED(g_dx.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&out)))) {
            rt_fatal("CreateGraphicsPipelineState(%s) failed", ps_entry);
        }
    };

    make_pso("ps_fxaa", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, g_aa.fxaa_pso);
    make_pso("ps_smaa_edge", DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_UNKNOWN, g_aa.smaa_edge_pso);
    make_pso("ps_smaa_weight", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, g_aa.smaa_weight_pso);
    make_pso("ps_smaa_blend", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, g_aa.smaa_blend_pso);
    make_pso("ps_msaa_depth_resolve", DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, g_aa.msaa_depth_pso);

    build_smaa_luts();
    g_aa.initialized = true;
    rt_log("DX12 Anti-Aliasing suite ready (FXAA 3.11 | 3-Pass SMAA 1x | MSAA 2x/4x | DLAA | FSR Native AA)");
}

void dx_aa_shutdown(void) {
    free_aa_tex(g_aa.smaa_area_tex, false);
    free_aa_tex(g_aa.smaa_search_tex, false);
    free_aa_tex(g_aa.smaa_edges_rt, false);
    free_aa_tex(g_aa.smaa_weights_rt, false);
    free_aa_tex(g_aa.aa_out_rt, false);
    free_aa_tex(g_aa.msaa_color, false);
    free_aa_tex(g_aa.msaa_ds, false);
    free_aa_tex(g_aa.msaa_mvec, false);
    g_aa.fxaa_pso.Reset();
    g_aa.smaa_edge_pso.Reset();
    g_aa.smaa_weight_pso.Reset();
    g_aa.smaa_blend_pso.Reset();
    g_aa.msaa_depth_pso.Reset();
    g_aa.rs.Reset();
    g_aa.initialized = false;
}

void dx_aa_on_rt_resize(void) {
    g_aa.msaa_target_rt = nullptr;
    g_aa.msaa_bound = false;
    g_aa.msaa_needs_resolve = false;
    g_aa.msaa_has_mvec = false;
    g_aa.msaa_bound_n = 1;
}

void dx_aa_on_sc_resize(void) {
    free_aa_tex(g_aa.smaa_edges_rt, true);
    free_aa_tex(g_aa.smaa_weights_rt, true);
    free_aa_tex(g_aa.aa_out_rt, true);
}

void dx_aa_begin_frame(void) {
    g_aa.msaa_bound = false;
    g_aa.msaa_needs_resolve = false;
    g_aa.msaa_has_mvec = false;
    g_aa.msaa_bound_n = 1;
    g_aa.msaa_target_rt = nullptr;

    uint32_t ms = dx_aa_msaa_samples();
    g_sh3_config.stats.msaa_samples = ms;
    static const char *kAaNames[7] = {"Off", "FXAA", "SMAA", "MSAA 2x", "MSAA 4x", "DLAA", "FSR Native AA"};
    int mode = std::clamp(g_sh3_config.dx12_aa_mode, 0, 6);
    if (dx_upscaler_is_scaling_active()) {
        snprintf(g_sh3_config.stats.active_aa_name, sizeof(g_sh3_config.stats.active_aa_name), "%s", g_sh3_config.stats.active_upscaler_name);
    } else {
        snprintf(g_sh3_config.stats.active_aa_name, sizeof(g_sh3_config.stats.active_aa_name), "%s", kAaNames[mode]);
    }
}

bool dx_aa_try_bind_msaa(DxRes *rt, DxRes *ds, bool bind_mvec,
                         D3D12_CPU_DESCRIPTOR_HANDLE *out_rtv0,
                         D3D12_CPU_DESCRIPTOR_HANDLE *out_rtv1,
                         D3D12_CPU_DESCRIPTOR_HANDLE *out_dsv) {
    g_aa.msaa_bound = false;
    g_aa.msaa_bound_n = 1;
    if (!g_aa.initialized || !rt || !ds) return false;
    uint32_t n = dx_aa_msaa_samples();
    if (n <= 1u) return false;

    DxRes *owner = rt->parent ? rt->parent : rt;
    if (!ensure_aa_rt(g_aa.msaa_color, owner->w, owner->h, owner->dxgi_fmt, n) ||
        !ensure_msaa_ds(g_aa.msaa_ds, owner->w, owner->h, n)) {
        return false;
    }

    dx_transition(g_aa.msaa_color.res, &g_aa.msaa_color.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    dx_transition(g_aa.msaa_ds.res, &g_aa.msaa_ds.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    *out_rtv0 = dx_rtv_cpu(g_aa.msaa_color.rtv);
    *out_dsv = dx_dsv_cpu(g_aa.msaa_ds.dsv);

    bool mv_ok = false;
    if (bind_mvec && g_dx.mvec_rt) {
        if (ensure_aa_rt(g_aa.msaa_mvec, owner->w, owner->h, DXGI_FORMAT_R16G16_FLOAT, n)) {
            dx_transition(g_aa.msaa_mvec.res, &g_aa.msaa_mvec.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (g_aa.msaa_mvec_cleared_serial != g_dx.frame_serial) {
                const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                g_dx.cmd->ClearRenderTargetView(dx_rtv_cpu(g_aa.msaa_mvec.rtv), zero, 0, nullptr);
                g_aa.msaa_mvec_cleared_serial = g_dx.frame_serial;
            }
            *out_rtv1 = dx_rtv_cpu(g_aa.msaa_mvec.rtv);
            mv_ok = true;
        }
    }

    g_aa.msaa_target_rt = owner;
    g_aa.msaa_bound = true;
    g_aa.msaa_needs_resolve = true;
    g_aa.msaa_has_mvec = mv_ok;
    g_aa.msaa_bound_n = n;
    return true;
}

void dx_aa_clear_msaa(uint32_t flags, const float rgba[4], float z, uint8_t stencil,
                      UINT nrects, const D3D12_RECT *rects) {
    if (!g_aa.msaa_bound) return;
    if ((flags & 1u) && g_aa.msaa_color.res) {
        g_dx.cmd->ClearRenderTargetView(dx_rtv_cpu(g_aa.msaa_color.rtv), rgba, nrects, rects);
    }
    D3D12_CLEAR_FLAGS dcf = static_cast<D3D12_CLEAR_FLAGS>(0);
    if (flags & 2u) dcf |= D3D12_CLEAR_FLAG_DEPTH;
    if (flags & 4u) dcf |= D3D12_CLEAR_FLAG_STENCIL;
    if (dcf != 0 && g_aa.msaa_ds.res) {
        g_dx.cmd->ClearDepthStencilView(dx_dsv_cpu(g_aa.msaa_ds.dsv), dcf, z, stencil, nrects, rects);
        if ((flags & 2u) && g_aa.msaa_has_mvec && g_aa.msaa_mvec.res) {
            const float mv_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            g_dx.cmd->ClearRenderTargetView(dx_rtv_cpu(g_aa.msaa_mvec.rtv), mv_zero, nrects, rects);
            g_aa.msaa_mvec_cleared_serial = g_dx.frame_serial;
        }
    }
}

void dx_aa_resolve_msaa_if_needed(void) {
    if (!g_aa.msaa_needs_resolve || !g_aa.msaa_target_rt || !g_aa.msaa_color.res) return;
    g_aa.msaa_needs_resolve = false;
    g_aa.msaa_bound = false;
    g_aa.msaa_bound_n = 1;

    DxRes *dst = g_aa.msaa_target_rt;
    res_ensure_gpu(dst);
    if (!dst->gpu_res) return;

    dx_transition(g_aa.msaa_color.res, &g_aa.msaa_color.state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    dx_transition(dst->gpu_res, &dst->cur_state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    g_dx.cmd->ResolveSubresource(dst->gpu_res, 0, g_aa.msaa_color.res, 0, dst->dxgi_fmt);
    dx_transition(dst->gpu_res, &dst->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    if (g_aa.msaa_has_mvec && g_aa.msaa_mvec.res && g_dx.mvec_rt &&
        g_aa.msaa_mvec.w == g_dx.mvec_rt_w && g_aa.msaa_mvec.h == g_dx.mvec_rt_h) {
        dx_transition(g_aa.msaa_mvec.res, &g_aa.msaa_mvec.state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        g_dx.cmd->ResolveSubresource(g_dx.mvec_rt, 0, g_aa.msaa_mvec.res, 0, DXGI_FORMAT_R16G16_FLOAT);
        dx_transition(g_dx.mvec_rt, &g_dx.mvec_rt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    if (g_aa.msaa_ds.res && g_aa.msaa_depth_pso && g_dx.scene_depth_serial == g_dx.frame_serial) {
        ID3D12Resource *dst_ds = nullptr;
        D3D12_RESOURCE_STATES *dst_ds_st = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE dst_dsv{};
        uint32_t dw = 0, dh = 0;
        if (g_dx.scene_depth_is_spare && g_dx.spare_ds) {
            dst_ds = g_dx.spare_ds;
            dst_ds_st = &g_dx.spare_ds_state;
            dst_dsv = dx_dsv_cpu(g_dx.spare_ds_dsv);
            dw = g_dx.spare_ds_w;
            dh = g_dx.spare_ds_h;
        } else if (g_dx.scene_depth_res) {
            DxRes *do_res = g_dx.scene_depth_res->parent ? g_dx.scene_depth_res->parent : g_dx.scene_depth_res;
            if (do_res->gpu_res) {
                dst_ds = do_res->gpu_res;
                dst_ds_st = &do_res->cur_state;
                dst_dsv = res_get_dsv(do_res);
                dw = do_res->w;
                dh = do_res->h;
            }
        }
        if (dst_ds && dw >= g_aa.msaa_ds.w && dh >= g_aa.msaa_ds.h) {
            dx_transition(g_aa.msaa_ds.res, &g_aa.msaa_ds.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            dx_transition(dst_ds, dst_ds_st, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            g_dx.cmd->OMSetRenderTargets(0, nullptr, FALSE, &dst_dsv);
            D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(g_aa.msaa_ds.w), static_cast<float>(g_aa.msaa_ds.h), 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, static_cast<LONG>(g_aa.msaa_ds.w), static_cast<LONG>(g_aa.msaa_ds.h)};
            g_dx.cmd->RSSetViewports(1, &vp);
            g_dx.cmd->RSSetScissorRects(1, &sc);
            ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
            g_dx.cmd->SetDescriptorHeaps(2, heaps);
            uint32_t blk = dx_alloc_frame_srv_block(4);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 0), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 1), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 2), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 3), dx_srv_cpu(g_aa.msaa_ds.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_dx.cmd->SetGraphicsRootSignature(g_aa.rs.Get());
            g_dx.cmd->SetPipelineState(g_aa.msaa_depth_pso.Get());
            g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(blk));
            g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_dx.cmd->DrawInstanced(3, 1, 0, 0);
            g_dx.cmd->SetGraphicsRootSignature(g_dx.game_rs.Get());
            g_dx.rt_dirty = true;
        }
    }
}

int dx_aa_apply_post_aa(int src_srv_cpu_slot, uint32_t w, uint32_t h) {
    if (!g_aa.initialized || src_srv_cpu_slot < 0 || w < 64u || h < 64u) {
        return src_srv_cpu_slot;
    }
    if (dx_upscaler_is_scaling_active()) return src_srv_cpu_slot;
    int mode = g_sh3_config.dx12_aa_mode;
    if (mode != AA_FXAA && mode != AA_SMAA) return src_srv_cpu_slot;

    if (!ensure_aa_rt(g_aa.aa_out_rt, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 1u)) {
        return src_srv_cpu_slot;
    }

    ID3D12DescriptorHeap *heaps[2] = {g_dx.srv_gpu_heap.Get(), g_dx.sampler_heap.Get()};
    g_dx.cmd->SetDescriptorHeaps(2, heaps);
    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    g_dx.cmd->RSSetViewports(1, &vp);
    g_dx.cmd->RSSetScissorRects(1, &sc);
    g_dx.cmd->SetGraphicsRootSignature(g_aa.rs.Get());
    g_dx.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    float consts[8] = {
        1.0f / static_cast<float>(w),
        1.0f / static_cast<float>(h),
        static_cast<float>(w),
        static_cast<float>(h),
        0.0f, 0.0f, 0.0f, 0.0f,
    };

    if (mode == AA_FXAA) {
        dx_transition(g_aa.aa_out_rt.res, &g_aa.aa_out_rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx_rtv_cpu(g_aa.aa_out_rt.rtv);
        g_dx.cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

        uint32_t blk = dx_alloc_frame_srv_block(4);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 0), dx_srv_cpu(src_srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 1), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 2), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 3), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        g_dx.cmd->SetPipelineState(g_aa.fxaa_pso.Get());
        g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(blk));
        g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, consts, 0);
        g_dx.cmd->DrawInstanced(3, 1, 0, 0);
        dx_transition(g_aa.aa_out_rt.res, &g_aa.aa_out_rt.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return g_aa.aa_out_rt.srv;
    }

    if (!ensure_aa_rt(g_aa.smaa_edges_rt, w, h, DXGI_FORMAT_R8G8_UNORM, 1u) ||
        !ensure_aa_rt(g_aa.smaa_weights_rt, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 1u) ||
        g_aa.smaa_area_tex.srv < 0) {
        return src_srv_cpu_slot;
    }

    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    {
        dx_transition(g_aa.smaa_edges_rt.res, &g_aa.smaa_edges_rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx_rtv_cpu(g_aa.smaa_edges_rt.rtv);
        g_dx.cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        g_dx.cmd->ClearRenderTargetView(rtv, zero, 0, nullptr);
        uint32_t blk = dx_alloc_frame_srv_block(4);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 0), dx_srv_cpu(src_srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 1), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 2), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 3), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.cmd->SetPipelineState(g_aa.smaa_edge_pso.Get());
        g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(blk));
        g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, consts, 0);
        g_dx.cmd->DrawInstanced(3, 1, 0, 0);
        dx_transition(g_aa.smaa_edges_rt.res, &g_aa.smaa_edges_rt.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    {
        dx_transition(g_aa.smaa_weights_rt.res, &g_aa.smaa_weights_rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx_rtv_cpu(g_aa.smaa_weights_rt.rtv);
        g_dx.cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        g_dx.cmd->ClearRenderTargetView(rtv, zero, 0, nullptr);
        uint32_t blk = dx_alloc_frame_srv_block(4);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 0), dx_srv_cpu(g_aa.smaa_edges_rt.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 1), dx_srv_cpu(g_aa.smaa_area_tex.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 2), dx_srv_cpu(g_aa.smaa_search_tex.srv >= 0 ? g_aa.smaa_search_tex.srv : g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 3), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.cmd->SetPipelineState(g_aa.smaa_weight_pso.Get());
        g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(blk));
        g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, consts, 0);
        g_dx.cmd->DrawInstanced(3, 1, 0, 0);
        dx_transition(g_aa.smaa_weights_rt.res, &g_aa.smaa_weights_rt.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    {
        dx_transition(g_aa.aa_out_rt.res, &g_aa.aa_out_rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx_rtv_cpu(g_aa.aa_out_rt.rtv);
        g_dx.cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        uint32_t blk = dx_alloc_frame_srv_block(4);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 0), dx_srv_cpu(src_srv_cpu_slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 1), dx_srv_cpu(g_aa.smaa_weights_rt.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 2), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.device->CopyDescriptorsSimple(1, dx_srv_gpu_cpu(blk + 3), dx_srv_cpu(g_dx.dummy_2d_srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_dx.cmd->SetPipelineState(g_aa.smaa_blend_pso.Get());
        g_dx.cmd->SetGraphicsRootDescriptorTable(0, dx_srv_gpu_gpu(blk));
        g_dx.cmd->SetGraphicsRoot32BitConstants(1, 8, consts, 0);
        g_dx.cmd->DrawInstanced(3, 1, 0, 0);
        dx_transition(g_aa.aa_out_rt.res, &g_aa.aa_out_rt.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    return g_aa.aa_out_rt.srv;
}
