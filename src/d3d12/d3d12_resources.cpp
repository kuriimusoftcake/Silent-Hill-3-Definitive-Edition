#include "d3d12_backend.h"

#include <algorithm>
#include <cstring>
#include <vector>

static DxRes *g_res_table[65536] = {};
static uint32_t g_next_slot = 1;
static uint32_t g_active_textures = 0;

uint32_t res_active_texture_count(void) { return g_active_textures; }

DxRes *res_of(uint32_t obj) {
    if (!obj) return nullptr;
    uint32_t slot = MEM32(obj + 4);
    DxRes *r = (slot < 65536u) ? g_res_table[slot] : nullptr;
    if (r && r->obj == obj) return r;
    static uint32_t warned = 0;
    if (warned != obj) {
        rt_log("D3D12: 0x%08X is not a live resource (slot=0x%08X)", obj, slot);
        warned = obj;
    }
    return nullptr;
}

struct FmtInfo {
    uint32_t fmt;
    uint32_t bpp;
    uint32_t block;
    DXGI_FORMAT dxgi;
};

static const FmtInfo kFmts[] = {
    {FMT_A8R8G8B8,     4, 0,  DXGI_FORMAT_B8G8R8A8_UNORM},
    {FMT_X8R8G8B8,     4, 0,  DXGI_FORMAT_B8G8R8A8_UNORM},
    {FMT_R8G8B8,       3, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_R5G6B5,       2, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_X1R5G5B5,     2, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_A1R5G5B5,     2, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_A4R4G4B4,     2, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_X4R4G4B4,     2, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_A8,           1, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_L8,           1, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_A8L8,         2, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_A4L4,         1, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_V8U8,         2, 0,  DXGI_FORMAT_R8G8_SNORM},
    {FMT_P8,           1, 0,  DXGI_FORMAT_R8G8B8A8_UNORM},
    {FMT_DXT1,         0, 8,  DXGI_FORMAT_BC1_UNORM},
    {FMT_DXT2,         0, 16, DXGI_FORMAT_BC2_UNORM},
    {FMT_DXT3,         0, 16, DXGI_FORMAT_BC2_UNORM},
    {FMT_DXT4,         0, 16, DXGI_FORMAT_BC3_UNORM},
    {FMT_DXT5,         0, 16, DXGI_FORMAT_BC3_UNORM},
    {FMT_D16_LOCKABLE, 2, 0,  DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
    {FMT_D32,          4, 0,  DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
    {FMT_D15S1,        2, 0,  DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
    {FMT_D24S8,        4, 0,  DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
    {FMT_D24X8,        4, 0,  DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
    {FMT_D24X4S4,      4, 0,  DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
    {FMT_D16,          2, 0,  DXGI_FORMAT_D32_FLOAT_S8X24_UINT},
};

static const FmtInfo *fmt_info(uint32_t fmt) {
    for (const auto &f : kFmts) {
        if (f.fmt == fmt) return &f;
    }
    rt_fatal("unsupported D3D8 format %u (0x%08X)", fmt, fmt);
}

static bool is_depth_fmt(uint32_t f) {
    return f >= FMT_D16_LOCKABLE && f <= FMT_D16;
}

static void level_size(const FmtInfo *f, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *size) {
    if (f->block) {
        *pitch = ((w + 3u) / 4u) * f->block;
        *size = (*pitch) * ((h + 3u) / 4u);
    } else {
        *pitch = w * f->bpp;
        *size = (*pitch) * h;
    }
}

static uint32_t g_vt_tex = 0, g_vt_cube = 0, g_vt_surf = 0, g_vt_vb = 0, g_vt_ib = 0;

static DxRes *new_res(int kind, uint32_t vtable) {
    uint32_t slot = 0;
    for (uint32_t i = 0; i < 65536u && !slot; i++) {
        uint32_t s = (g_next_slot + i) & 0xFFFFu;
        if (s && !g_res_table[s]) slot = s;
    }
    if (!slot) rt_fatal("too many live D3D8 resources");
    g_next_slot = slot + 1u;
    DxRes *r = new DxRes();
    r->kind = kind;
    r->refs = 1;
    r->obj = com_new(vtable, 16);
    MEM32(r->obj + 4) = slot;
    g_res_table[slot] = r;
    if (kind == RES_TEXTURE || kind == RES_CUBE) g_active_textures++;
    return r;
}

static void free_res(DxRes *r) {
    if (!r) return;
    if (r->kind == RES_TEXTURE || r->kind == RES_CUBE) {
        if (g_active_textures > 0) g_active_textures--;
    }
    if (g_dx.bound_rt == r) { g_dx.bound_rt = nullptr; g_dx.rt_dirty = true; }
    if (g_dx.bound_ds == r) { g_dx.bound_ds = nullptr; g_dx.rt_dirty = true; }
    if (g_dx.scene_color_res == r) { g_dx.scene_color_res = nullptr; g_dx.scene_color_serial = 0; }
    if (g_dx.scene_depth_res == r) { g_dx.scene_depth_res = nullptr; g_dx.scene_depth_serial = 0; }

    if (r->gpu_res && !r->parent) {
        dx_defer_release({r->gpu_res, r->gpu_alloc, r->rtv_slot, r->dsv_slot, r->srv_cpu_slot});
        r->gpu_res = nullptr;
        r->gpu_alloc = nullptr;
        r->rtv_slot = -1;
        r->dsv_slot = -1;
        r->srv_cpu_slot = -1;
    } else if (r->rtv_slot >= 0 || r->dsv_slot >= 0 || r->srv_cpu_slot >= 0) {
        dx_defer_release({nullptr, nullptr, r->rtv_slot, r->dsv_slot, r->srv_cpu_slot});
        r->rtv_slot = -1;
        r->dsv_slot = -1;
        r->srv_cpu_slot = -1;
    }

    if (r->mem) {
        gfree(r->mem);
        r->mem = 0;
    }
    for (int f = 0; f < 6; f++) {
        for (int l = 0; l < 14; l++) {
            if (r->surf[f][l]) {
                free_res(res_of(r->surf[f][l]));
                r->surf[f][l] = 0;
            }
        }
    }
    g_res_table[MEM32(r->obj + 4)] = nullptr;
    gfree(r->obj);
    delete r;
}

void res_addref(uint32_t obj) {
    DxRes *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;
    r->refs++;
}

void res_release(uint32_t obj) {
    DxRes *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;
    if (--r->refs == 0) free_res(r);
}

uint32_t res_surface(uint32_t w, uint32_t h, uint32_t fmt, int is_rt, int is_depth) {
    DxRes *r = new_res(RES_SURFACE, g_vt_surf);
    r->fmt = fmt;
    r->w = w ? w : 1u;
    r->h = h ? h : 1u;
    r->levels = 1;
    r->is_rt = is_rt != 0;
    r->is_depth = (is_depth != 0) || is_depth_fmt(fmt);
    level_size(fmt_info(fmt), r->w, r->h, &r->pitch, &r->size);
    if (!r->is_rt && !r->is_depth) {
        r->mem = galloc(r->size ? r->size : 4u);
    }
    return r->obj;
}

uint32_t res_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, int cube) {
    DxRes *t = new_res(cube ? RES_CUBE : RES_TEXTURE, cube ? g_vt_cube : g_vt_tex);
    w = w ? w : 1u;
    h = h ? h : 1u;
    uint32_t max_l = 1;
    while ((w >> max_l) || (h >> max_l)) max_l++;
    if (!levels || levels > max_l) levels = max_l;
    if (levels > 14) levels = 14;
    t->fmt = fmt;
    t->usage = usage;
    t->pool = pool;
    t->w = w;
    t->h = h;
    t->levels = levels;
    t->is_rt = (usage & 1u) != 0;
    t->is_depth = ((usage & 2u) != 0) || is_depth_fmt(fmt);

    const FmtInfo *fi = fmt_info(fmt);
    for (int face = 0; face < (cube ? 6 : 1); face++) {
        for (uint32_t l = 0; l < levels; l++) {
            DxRes *s = new_res(RES_SURFACE, g_vt_surf);
            s->fmt = fmt;
            s->w = (w >> l) ? (w >> l) : 1u;
            s->h = (h >> l) ? (h >> l) : 1u;
            s->parent = t;
            s->level = static_cast<int>(l);
            s->face = face;
            s->is_rt = t->is_rt;
            s->is_depth = t->is_depth;
            level_size(fi, s->w, s->h, &s->pitch, &s->size);
            if (!s->is_rt && !s->is_depth) {
                s->mem = galloc(s->size ? s->size : 4u);
            }
            t->surf[face][l] = s->obj;
        }
    }
    return t->obj;
}

uint32_t res_buffer(int kind, uint32_t size, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool) {
    DxRes *b = new_res(kind, kind == RES_VB ? g_vt_vb : g_vt_ib);
    b->size = size ? size : 4u;
    b->usage = usage;
    b->fmt = fmt_or_fvf;
    b->pool = pool;
    b->mem = galloc(b->size);
    b->dirty = true;
    b->dirty_gen = 1;
    return b->obj;
}

void res_ensure_gpu(DxRes *t) {
    if (!t) return;
    if (t->parent) t = t->parent;
    if (t->gpu_res) return;

    const FmtInfo *fi = fmt_info(t->fmt);
    DXGI_FORMAT fmt = fi->dxgi;
    if (fi->block && (t->w < 4 || t->h < 4)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = t->w;
    rd.Height = t->h;
    rd.DepthOrArraySize = (t->kind == RES_CUBE) ? 6 : 1;
    rd.MipLevels = static_cast<UINT16>(t->kind == RES_SURFACE ? 1 : t->levels);
    rd.Format = t->is_depth ? DXGI_FORMAT_R32G8X24_TYPELESS : fmt;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (t->is_rt) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (t->is_depth) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE cv{};
    D3D12_CLEAR_VALUE *pcv = nullptr;
    D3D12_RESOURCE_STATES init_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (t->is_depth) {
        cv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        cv.DepthStencil.Depth = 1.0f;
        cv.DepthStencil.Stencil = 0;
        pcv = &cv;
        init_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    } else if (t->is_rt) {
        cv.Format = fmt;
        cv.Color[0] = cv.Color[1] = cv.Color[2] = 0.0f;
        cv.Color[3] = 1.0f;
        pcv = &cv;
        init_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    D3D12MA::ALLOCATION_DESC ad{};
    ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, init_state, pcv, &t->gpu_alloc, IID_PPV_ARGS(&t->gpu_res));
    if (FAILED(hr)) {
        rt_fatal("DX12 CreateResource texture (%ux%u fmt=%u dxgi=%d rt=%d ds=%d) failed (hr=0x%08X)",
                 t->w, t->h, t->fmt, static_cast<int>(fmt), t->is_rt ? 1 : 0, t->is_depth ? 1 : 0, static_cast<unsigned>(hr));
    }
    t->dxgi_fmt = fmt;
    t->cur_state = init_state;

    t->srv_cpu_slot = dx_alloc_srv_cpu_slot();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = t->is_depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : fmt;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (t->kind == RES_CUBE && !t->is_depth) {
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        srvd.TextureCube.MipLevels = rd.MipLevels;
    } else {
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = rd.MipLevels;
    }
    g_dx.device->CreateShaderResourceView(t->gpu_res, &srvd, dx_srv_cpu(t->srv_cpu_slot));
}

ID3D12Resource *res_gpu_resource(DxRes *s, D3D12_RESOURCE_STATES **out_state) {
    DxRes *owner = s->parent ? s->parent : s;
    res_ensure_gpu(owner);
    if (out_state) *out_state = &owner->cur_state;
    return owner->gpu_res;
}

D3D12_CPU_DESCRIPTOR_HANDLE res_get_rtv(DxRes *s) {
    DxRes *owner = s->parent ? s->parent : s;
    res_ensure_gpu(owner);
    if (s->rtv_slot < 0) {
        s->rtv_slot = dx_alloc_rtv_slot();
        D3D12_RENDER_TARGET_VIEW_DESC vd{};
        vd.Format = owner->dxgi_fmt;
        if (owner->kind == RES_CUBE) {
            vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            vd.Texture2DArray.MipSlice = static_cast<UINT>(s->level);
            vd.Texture2DArray.FirstArraySlice = static_cast<UINT>(s->face);
            vd.Texture2DArray.ArraySize = 1;
        } else {
            vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipSlice = static_cast<UINT>(s->level);
        }
        g_dx.device->CreateRenderTargetView(owner->gpu_res, &vd, dx_rtv_cpu(s->rtv_slot));
    }
    return dx_rtv_cpu(s->rtv_slot);
}

D3D12_CPU_DESCRIPTOR_HANDLE res_get_dsv(DxRes *s) {
    DxRes *owner = s->parent ? s->parent : s;
    res_ensure_gpu(owner);
    if (s->dsv_slot < 0) {
        s->dsv_slot = dx_alloc_dsv_slot();
        D3D12_DEPTH_STENCIL_VIEW_DESC vd{};
        vd.Format = owner->dxgi_fmt;
        vd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipSlice = static_cast<UINT>(s->level);
        g_dx.device->CreateDepthStencilView(owner->gpu_res, &vd, dx_dsv_cpu(s->dsv_slot));
    }
    return dx_dsv_cpu(s->dsv_slot);
}

static void convert_row_to_dxgi(uint32_t fmt, const uint8_t *src, uint8_t *dst, uint32_t w, const uint32_t *pal, uint32_t pal_opaque) {
    switch (fmt) {
    case FMT_A8R8G8B8:
        memcpy(dst, src, w * 4u);
        break;
    case FMT_X8R8G8B8:
        for (uint32_t x = 0; x < w; x++) {
            dst[4 * x + 0] = src[4 * x + 0];
            dst[4 * x + 1] = src[4 * x + 1];
            dst[4 * x + 2] = src[4 * x + 2];
            dst[4 * x + 3] = 0xFF;
        }
        break;
    case FMT_R8G8B8:
        for (uint32_t x = 0; x < w; x++) {
            dst[4 * x + 0] = src[3 * x + 2];
            dst[4 * x + 1] = src[3 * x + 1];
            dst[4 * x + 2] = src[3 * x + 0];
            dst[4 * x + 3] = 0xFF;
        }
        break;
    case FMT_R5G6B5: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(src);
        for (uint32_t x = 0; x < w; x++) {
            uint16_t v = p[x];
            dst[4 * x + 0] = static_cast<uint8_t>(((v >> 11) & 31) * 255 / 31);
            dst[4 * x + 1] = static_cast<uint8_t>(((v >> 5) & 63) * 255 / 63);
            dst[4 * x + 2] = static_cast<uint8_t>((v & 31) * 255 / 31);
            dst[4 * x + 3] = 0xFF;
        }
        break;
    }
    case FMT_A1R5G5B5:
    case FMT_X1R5G5B5: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(src);
        bool has_a = (fmt == FMT_A1R5G5B5);
        for (uint32_t x = 0; x < w; x++) {
            uint16_t v = p[x];
            dst[4 * x + 0] = static_cast<uint8_t>(((v >> 10) & 31) * 255 / 31);
            dst[4 * x + 1] = static_cast<uint8_t>(((v >> 5) & 31) * 255 / 31);
            dst[4 * x + 2] = static_cast<uint8_t>((v & 31) * 255 / 31);
            dst[4 * x + 3] = has_a ? ((v & 0x8000u) ? 0xFF : 0x00) : 0xFF;
        }
        break;
    }
    case FMT_A4R4G4B4:
    case FMT_X4R4G4B4: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(src);
        bool has_a = (fmt == FMT_A4R4G4B4);
        for (uint32_t x = 0; x < w; x++) {
            uint16_t v = p[x];
            dst[4 * x + 0] = static_cast<uint8_t>(((v >> 8) & 15) * 17);
            dst[4 * x + 1] = static_cast<uint8_t>(((v >> 4) & 15) * 17);
            dst[4 * x + 2] = static_cast<uint8_t>((v & 15) * 17);
            dst[4 * x + 3] = has_a ? static_cast<uint8_t>(((v >> 12) & 15) * 17) : 0xFF;
        }
        break;
    }
    case FMT_A8:
        for (uint32_t x = 0; x < w; x++) {
            dst[4 * x + 0] = 0; dst[4 * x + 1] = 0; dst[4 * x + 2] = 0; dst[4 * x + 3] = src[x];
        }
        break;
    case FMT_L8:
        for (uint32_t x = 0; x < w; x++) {
            dst[4 * x + 0] = src[x]; dst[4 * x + 1] = src[x]; dst[4 * x + 2] = src[x]; dst[4 * x + 3] = 0xFF;
        }
        break;
    case FMT_A8L8:
        for (uint32_t x = 0; x < w; x++) {
            uint8_t l = src[2 * x + 0], a = src[2 * x + 1];
            dst[4 * x + 0] = l; dst[4 * x + 1] = l; dst[4 * x + 2] = l; dst[4 * x + 3] = a;
        }
        break;
    case FMT_A4L4:
        for (uint32_t x = 0; x < w; x++) {
            uint8_t l = static_cast<uint8_t>((src[x] & 15) * 17);
            uint8_t a = static_cast<uint8_t>(((src[x] >> 4) & 15) * 17);
            dst[4 * x + 0] = l; dst[4 * x + 1] = l; dst[4 * x + 2] = l; dst[4 * x + 3] = a;
        }
        break;
    case FMT_V8U8:
        memcpy(dst, src, w * 2u);
        break;
    case FMT_P8: {
        uint32_t *d32 = reinterpret_cast<uint32_t *>(dst);
        for (uint32_t x = 0; x < w; x++) {
            d32[x] = pal[src[x]] | pal_opaque;
        }
        break;
    }
    default:
        memset(dst, 0xFF, w * 4u);
        break;
    }
}

static void upload_subresource(DxRes *t, DxRes *s) {
    if (!s->mem || t->is_depth) { s->dirty = false; return; }
    dx_begin_frame_if_needed();
    res_ensure_gpu(t);

    UINT sub_idx = static_cast<UINT>(s->face * static_cast<int>(t->levels) + s->level);
    D3D12_RESOURCE_DESC rd = t->gpu_res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT nrows = 0;
    UINT64 row_sz = 0, total = 0;
    g_dx.device->GetCopyableFootprints(&rd, sub_idx, 1, 0, &fp, &nrows, &row_sz, &total);

    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    uint8_t *cpu = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    uint32_t off = 0;
    if (!fc.geo_ring.alloc_slice(static_cast<uint32_t>(total), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &cpu, &gpu, &off)) {
        dx_flush_and_reopen_cmd();
        if (!fc.geo_ring.alloc_slice(static_cast<uint32_t>(total), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &cpu, &gpu, &off)) {
            rt_fatal("DX12 upload ring too small for texture (%u bytes)", static_cast<uint32_t>(total));
        }
    }

    const FmtInfo *fi = fmt_info(s->fmt);
    const uint8_t *src = static_cast<const uint8_t *>(GPTR(s->mem));
    if (fi->block && t->dxgi_fmt == fi->dxgi) {
        UINT copy_rows = std::min<UINT>(nrows, (s->h + 3u) / 4u);
        UINT copy_bytes = std::min<UINT>(static_cast<UINT>(row_sz), s->pitch);
        for (UINT r = 0; r < copy_rows; r++) {
            memcpy(cpu + r * fp.Footprint.RowPitch, src + r * s->pitch, copy_bytes);
        }
    } else {
        static const uint32_t kEmptyPal[256] = {};
        const uint32_t *pal = kEmptyPal;
        uint32_t pal_opaque = 0xFF000000u;
        if (s->fmt == FMT_P8 && g_dev->palette[g_dev->cur_palette]) {
            pal = g_dev->palette[g_dev->cur_palette];
            uint32_t has_alpha = 0;
            for (int i = 0; i < 256; i++) has_alpha |= (pal[i] & 0xFF000000u);
            pal_opaque = has_alpha ? 0u : 0xFF000000u;
        }
        for (uint32_t y = 0; y < s->h; y++) {
            convert_row_to_dxgi(s->fmt, src + y * s->pitch, cpu + y * fp.Footprint.RowPitch, s->w, pal, pal_opaque);
        }
    }

    dx_transition(t->gpu_res, &t->cur_state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = t->gpu_res;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = sub_idx;

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = fc.geo_ring.buf.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = fp;
    src_loc.PlacedFootprint.Offset += off;

    g_dx.cmd->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    dx_transition(t->gpu_res, &t->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    s->dirty = false;
}

void res_upload_dirty(DxRes *t) {
    if (!t) return;
    res_ensure_gpu(t);
    if (t->fmt == FMT_P8) {
        uint32_t ver = g_dev->pal_version[g_dev->cur_palette];
        if (t->pal_idx != g_dev->cur_palette || t->pal_ver != ver) {
            t->pal_idx = g_dev->cur_palette;
            t->pal_ver = ver;
            t->dirty = true;
            for (int f = 0; f < (t->kind == RES_CUBE ? 6 : 1); f++)
                for (uint32_t l = 0; l < t->levels; l++)
                    if (DxRes *s = res_of(t->surf[f][l])) s->dirty = true;
        }
    }
    if (!t->dirty) {
        if (!t->is_depth) dx_transition(t->gpu_res, &t->cur_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return;
    }
    t->dirty = false;
    if (t->kind == RES_SURFACE) {
        upload_subresource(t, t);
    } else {
        for (int f = 0; f < (t->kind == RES_CUBE ? 6 : 1); f++)
            for (uint32_t l = 0; l < t->levels; l++)
                if (DxRes *s = res_of(t->surf[f][l]); s && s->dirty) upload_subresource(t, s);
    }
}

static void gpu_readback_to_mem(ID3D12Resource *src_gpu, D3D12_RESOURCE_STATES *src_state, UINT sub_idx,
                                uint32_t copy_w, uint32_t copy_h, uint32_t dst_va, uint32_t dst_pitch, uint32_t dst_bpp) {
    dx_begin_frame_if_needed();
    D3D12_RESOURCE_DESC rd = src_gpu->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT nrows = 0;
    UINT64 row_sz = 0, total = 0;
    g_dx.device->GetCopyableFootprints(&rd, sub_idx, 1, 0, &fp, &nrows, &row_sz, &total);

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
    HRESULT hr = g_dx.allocator->CreateResource(&ad, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, &rb_alloc, IID_PPV_ARGS(&rb_buf));
    if (FAILED(hr)) rt_fatal("DX12 readback buffer alloc failed");

    D3D12_RESOURCE_STATES prev = *src_state;
    dx_transition(src_gpu, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = src_gpu;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = sub_idx;

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = rb_buf.Get();
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint = fp;
    g_dx.cmd->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    dx_transition(src_gpu, src_state, prev);

    dx_flush_and_reopen_cmd();

    uint8_t *mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(total)};
    if (SUCCEEDED(rb_buf->Map(0, &range, reinterpret_cast<void **>(&mapped)))) {
        uint8_t *dst = static_cast<uint8_t *>(GPTR(dst_va));
        uint32_t rows = std::min<uint32_t>(copy_h, nrows);
        uint32_t row_bytes = std::min<uint32_t>(copy_w * dst_bpp, static_cast<uint32_t>(fp.Footprint.RowPitch));
        for (uint32_t y = 0; y < rows; y++) {
            memcpy(dst + y * dst_pitch, mapped + y * fp.Footprint.RowPitch, row_bytes);
        }
        D3D12_RANGE no_write{0, 0};
        rb_buf->Unmap(0, &no_write);
    }
    rb_buf.Reset();
    rb_alloc->Release();
}

void res_snapshot_front(void) {
    DxRes *bb = res_of(g_dev->backbuffer);
    if (!bb) return;
    res_ensure_gpu(bb);
    if (!g_dx.front_tex || g_dx.front_w != bb->w || g_dx.front_h != bb->h) {
        if (g_dx.front_tex) {
            dx_defer_release({g_dx.front_tex, g_dx.front_alloc, -1, -1, -1});
            g_dx.front_tex = nullptr;
            g_dx.front_alloc = nullptr;
        }
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = bb->w;
        rd.Height = bb->h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = bb->dxgi_fmt;
        rd.SampleDesc.Count = 1;
        D3D12MA::ALLOCATION_DESC ad{};
        ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
        HRESULT hr = g_dx.allocator->CreateResource(&ad, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, &g_dx.front_alloc, IID_PPV_ARGS(&g_dx.front_tex));
        if (FAILED(hr)) return;
        g_dx.front_w = bb->w;
        g_dx.front_h = bb->h;
        g_dx.front_state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    D3D12_RESOURCE_STATES *bb_st = nullptr;
    ID3D12Resource *bb_gpu = res_gpu_resource(bb, &bb_st);
    D3D12_RESOURCE_STATES prev = *bb_st;
    dx_transition(bb_gpu, bb_st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    dx_transition(g_dx.front_tex, &g_dx.front_state, D3D12_RESOURCE_STATE_COPY_DEST);
    g_dx.cmd->CopyResource(g_dx.front_tex, bb_gpu);
    dx_transition(bb_gpu, bb_st, prev);
    dx_transition(g_dx.front_tex, &g_dx.front_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
}

uint32_t res_read_front(uint32_t dst_o) {
    DxRes *bb = res_of(g_dev->backbuffer);
    DxRes *dst = res_of(dst_o);
    if (!bb || !dst || !dst->mem || dst->fmt != FMT_A8R8G8B8) return SH3_D3DERR_INVALIDCALL;

    ID3D12Resource *src_gpu = nullptr;
    D3D12_RESOURCE_STATES *src_st = nullptr;
    if (g_dx.front_tex && g_dx.front_w == bb->w && g_dx.front_h == bb->h) {
        src_gpu = g_dx.front_tex;
        src_st = &g_dx.front_state;
    } else {
        src_gpu = res_gpu_resource(bb, &src_st);
    }
    uint32_t cw = std::min(bb->w, dst->w);
    uint32_t ch = std::min(bb->h, dst->h);
    gpu_readback_to_mem(src_gpu, src_st, 0, cw, ch, dst->mem, dst->pitch, 4);
    uint8_t *p = static_cast<uint8_t *>(GPTR(dst->mem));
    for (uint32_t i = 0; i < dst->size; i += 4) p[i + 3] = 0xFF;
    dst->dirty = true;
    if (dst->parent) dst->parent->dirty = true;
    return 0;
}

uint32_t res_copy_rects(uint32_t src_o, uint32_t rects, uint32_t n, uint32_t dst_o, uint32_t points) {
    DxRes *src = res_of(src_o), *dst = res_of(dst_o);
    if (!src || !dst) return SH3_D3DERR_INVALIDCALL;
    if (src->fmt != dst->fmt && !(src->is_rt && dst->is_rt)) return SH3_D3DERR_INVALIDCALL;

    int32_t whole[4] = {0, 0, static_cast<int32_t>(src->w), static_cast<int32_t>(src->h)};
    if (!n) n = 1;
    for (uint32_t i = 0; i < n; i++) {
        const int32_t *r = rects ? static_cast<const int32_t *>(GPTR(rects + 16u * i)) : whole;
        int32_t dx = points ? static_cast<const int32_t *>(GPTR(points + 8u * i))[0] : r[0];
        int32_t dy = points ? static_cast<const int32_t *>(GPTR(points + 8u * i))[1] : r[1];
        int32_t w = r[2] - r[0], h = r[3] - r[1];
        if (w <= 0 || h <= 0) continue;

        if (src->is_rt && dst->is_rt) {
            dx_begin_frame_if_needed();
            D3D12_RESOURCE_STATES *ss = nullptr, *ds = nullptr;
            ID3D12Resource *sg = res_gpu_resource(src, &ss);
            ID3D12Resource *dg = res_gpu_resource(dst, &ds);
            D3D12_RESOURCE_STATES sprev = *ss, dprev = *ds;
            dx_transition(sg, ss, D3D12_RESOURCE_STATE_COPY_SOURCE);
            dx_transition(dg, ds, D3D12_RESOURCE_STATE_COPY_DEST);

            UINT ssub = static_cast<UINT>(src->face * static_cast<int>(src->parent ? src->parent->levels : 1u) + src->level);
            UINT dsub = static_cast<UINT>(dst->face * static_cast<int>(dst->parent ? dst->parent->levels : 1u) + dst->level);
            D3D12_TEXTURE_COPY_LOCATION sloc{};
            sloc.pResource = sg;
            sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sloc.SubresourceIndex = ssub;
            D3D12_TEXTURE_COPY_LOCATION dloc{};
            dloc.pResource = dg;
            dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dloc.SubresourceIndex = dsub;
            D3D12_BOX box{static_cast<UINT>(r[0]), static_cast<UINT>(r[1]), 0,
                          static_cast<UINT>(r[2]), static_cast<UINT>(r[3]), 1};
            g_dx.cmd->CopyTextureRegion(&dloc, static_cast<UINT>(dx), static_cast<UINT>(dy), 0, &sloc, &box);
            dx_transition(sg, ss, sprev);
            dx_transition(dg, ds, dprev);
            continue;
        }
        if (src->is_rt) {
            if (!src->mem) src->mem = galloc(src->size);
            D3D12_RESOURCE_STATES *ss = nullptr;
            ID3D12Resource *sg = res_gpu_resource(src, &ss);
            UINT ssub = static_cast<UINT>(src->face * static_cast<int>(src->parent ? src->parent->levels : 1u) + src->level);
            gpu_readback_to_mem(sg, ss, ssub, src->w, src->h, src->mem, src->pitch, fmt_info(src->fmt)->bpp);
        }
        const FmtInfo *fi = fmt_info(src->fmt);
        if (dst->mem && src->mem) {
            uint32_t bpp = fi->block ? fi->block : fi->bpp;
            uint32_t div = fi->block ? 4u : 1u;
            for (int32_t y = 0; y < h / static_cast<int32_t>(div); y++) {
                memcpy(GPTR(dst->mem + static_cast<uint32_t>(dy / static_cast<int32_t>(div) + y) * dst->pitch +
                            static_cast<uint32_t>(dx / static_cast<int32_t>(div)) * bpp),
                       GPTR(src->mem + static_cast<uint32_t>(r[1] / static_cast<int32_t>(div) + y) * src->pitch +
                            static_cast<uint32_t>(r[0] / static_cast<int32_t>(div)) * bpp),
                       static_cast<size_t>(w / static_cast<int32_t>(div)) * bpp);
            }
            dst->dirty = true;
            if (dst->parent) dst->parent->dirty = true;
        } else if (dst->is_rt && src->mem) {
            if (!dst->mem) dst->mem = galloc(dst->size);
            uint32_t bpp = fi->bpp ? fi->bpp : 4u;
            for (int32_t y = 0; y < h; y++) {
                memcpy(GPTR(dst->mem + static_cast<uint32_t>(dy + y) * dst->pitch + static_cast<uint32_t>(dx) * bpp),
                       GPTR(src->mem + static_cast<uint32_t>(r[1] + y) * src->pitch + static_cast<uint32_t>(r[0]) * bpp),
                       static_cast<size_t>(w) * bpp);
            }
            upload_subresource(dst->parent ? dst->parent : dst, dst);
        }
    }
    return 0;
}

#define RES res_of(THIS)

SH3_METHOD(r_QueryInterface, 3) { return SH3_E_NOINTERFACE; }
SH3_METHOD(r_AddRef, 1) { res_addref(THIS); DxRes *r = RES; return r->parent ? r->parent->refs : r->refs; }
SH3_METHOD(r_Release, 1) {
    DxRes *r = RES;
    if (!r) return 0;
    DxRes *owner = r->parent ? r->parent : r;
    uint32_t left = owner->refs - 1u;
    res_release(THIS);
    return left;
}
SH3_METHOD(r_GetDevice, 2) { MEM32(ARG(1)) = g_dev->obj; return 0; }
SH3_METHOD(r_SetPrivateData, 5) { return 0; }
SH3_METHOD(r_GetPrivateData, 4) { return SH3_D3DERR_NOTAVAILABLE; }
SH3_METHOD(r_FreePrivateData, 2) { return 0; }
SH3_METHOD(r_SetPriority, 2) { return 0; }
SH3_METHOD(r_GetPriority, 1) { return 0; }
SH3_METHOD(r_PreLoad, 1) { return 0; }
SH3_METHOD(r_GetType, 1) {
    static const uint32_t kTypes[] = {0, 3, 5, 1, 6, 7};
    return kTypes[RES->kind];
}
SH3_METHOD(t_SetLOD, 2) { return 0; }
SH3_METHOD(t_GetLOD, 1) { return 0; }
SH3_METHOD(t_GetLevelCount, 1) { return RES->levels; }

static void fill_surface_desc(DxRes *s, uint32_t d) {
    uint32_t usage = s->is_rt ? 1u : (s->is_depth ? 2u : 0u);
    uint32_t v[8] = {s->fmt, 1, usage, s->parent ? s->parent->pool : 0u, s->size, 0, s->w, s->h};
    memcpy(GPTR(d), v, 32);
}

static DxRes *level_of(DxRes *t, int face, uint32_t l) {
    return (t && l < t->levels) ? res_of(t->surf[face][l]) : nullptr;
}

static uint32_t lock_surface(DxRes *s, uint32_t locked, uint32_t rect) {
    if (!s) return SH3_D3DERR_INVALIDCALL;
    if (!s->mem) {
        s->mem = galloc(s->size);
        if (s->is_rt) {
            D3D12_RESOURCE_STATES *st = nullptr;
            ID3D12Resource *gpu = res_gpu_resource(s, &st);
            UINT sub = static_cast<UINT>(s->face * static_cast<int>(s->parent ? s->parent->levels : 1u) + s->level);
            gpu_readback_to_mem(gpu, st, sub, s->w, s->h, s->mem, s->pitch, fmt_info(s->fmt)->bpp);
        }
    }
    uint32_t off = 0;
    if (rect) {
        const int32_t *r = static_cast<const int32_t *>(GPTR(rect));
        const FmtInfo *fi = fmt_info(s->fmt);
        off = fi->block ? static_cast<uint32_t>(r[1] / 4) * s->pitch + static_cast<uint32_t>(r[0] / 4) * fi->block
                        : static_cast<uint32_t>(r[1]) * s->pitch + static_cast<uint32_t>(r[0]) * fi->bpp;
    }
    MEM32(locked + 0) = s->pitch;
    MEM32(locked + 4) = s->mem + off;
    return 0;
}

static uint32_t unlock_surface(DxRes *s) {
    if (!s) return SH3_D3DERR_INVALIDCALL;
    s->dirty = true;
    if (s->parent) {
        s->parent->dirty = true;
    } else if (s->is_rt) {
        upload_subresource(s, s);
    }
    return 0;
}

SH3_METHOD(t_GetLevelDesc, 3) {
    DxRes *s = level_of(RES, 0, ARG(1));
    if (!s) return SH3_D3DERR_INVALIDCALL;
    fill_surface_desc(s, ARG(2));
    return 0;
}
SH3_METHOD(t_GetSurfaceLevel, 3) {
    DxRes *s = level_of(RES, 0, ARG(1));
    if (!s) return SH3_D3DERR_INVALIDCALL;
    res_addref(s->obj);
    MEM32(ARG(2)) = s->obj;
    return 0;
}
SH3_METHOD(t_LockRect, 5) { return lock_surface(level_of(RES, 0, ARG(1)), ARG(2), ARG(3)); }
SH3_METHOD(t_UnlockRect, 2) { return unlock_surface(level_of(RES, 0, ARG(1))); }
SH3_METHOD(t_AddDirtyRect, 2) { RES->dirty = true; return 0; }

SH3_METHOD(c_GetCubeMapSurface, 4) {
    DxRes *s = level_of(RES, static_cast<int>(ARG(1) % 6u), ARG(2));
    if (!s) return SH3_D3DERR_INVALIDCALL;
    res_addref(s->obj);
    MEM32(ARG(3)) = s->obj;
    return 0;
}
SH3_METHOD(c_LockRect, 6) { return lock_surface(level_of(RES, static_cast<int>(ARG(1) % 6u), ARG(2)), ARG(3), ARG(4)); }
SH3_METHOD(c_UnlockRect, 3) { return unlock_surface(level_of(RES, static_cast<int>(ARG(1) % 6u), ARG(2))); }
SH3_METHOD(c_AddDirtyRect, 3) { RES->dirty = true; return 0; }

SH3_METHOD(s_GetContainer, 3) {
    DxRes *p = RES->parent;
    if (!p) return SH3_E_NOINTERFACE;
    res_addref(p->obj);
    MEM32(ARG(2)) = p->obj;
    return 0;
}
SH3_METHOD(s_GetDesc, 2) { fill_surface_desc(RES, ARG(1)); return 0; }
SH3_METHOD(s_LockRect, 4) { return lock_surface(RES, ARG(1), ARG(2)); }
SH3_METHOD(s_UnlockRect, 1) { return unlock_surface(RES); }

SH3_METHOD(b_Lock, 5) {
    DxRes *b = RES;
    MEM32(ARG(3)) = b->mem + (ARG(1) < b->size ? ARG(1) : 0u);
    return 0;
}
SH3_METHOD(b_Unlock, 1) {
    DxRes *b = RES;
    b->dirty = true;
    b->dirty_gen++;
    return 0;
}
SH3_METHOD(vb_GetDesc, 2) {
    DxRes *b = RES;
    uint32_t v[6] = {FMT_VERTEXDATA, 6, b->usage, b->pool, b->size, b->fmt};
    memcpy(GPTR(ARG(1)), v, 24);
    return 0;
}
SH3_METHOD(ib_GetDesc, 2) {
    DxRes *b = RES;
    uint32_t v[5] = {b->fmt, 7, b->usage, b->pool, b->size};
    memcpy(GPTR(ARG(1)), v, 20);
    return 0;
}

#define RES_COMMON(i) \
    {i "::QueryInterface", r_QueryInterface}, {i "::AddRef", r_AddRef}, {i "::Release", r_Release}, \
    {i "::GetDevice", r_GetDevice}, {i "::SetPrivateData", r_SetPrivateData}, {i "::GetPrivateData", r_GetPrivateData}, \
    {i "::FreePrivateData", r_FreePrivateData}, {i "::SetPriority", r_SetPriority}, {i "::GetPriority", r_GetPriority}, \
    {i "::PreLoad", r_PreLoad}, {i "::GetType", r_GetType}

static const ComEntry kTexVt[] = {
    RES_COMMON("IDirect3DTexture8"),
    {"IDirect3DTexture8::SetLOD", t_SetLOD}, {"IDirect3DTexture8::GetLOD", t_GetLOD},
    {"IDirect3DTexture8::GetLevelCount", t_GetLevelCount}, {"IDirect3DTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DTexture8::GetSurfaceLevel", t_GetSurfaceLevel}, {"IDirect3DTexture8::LockRect", t_LockRect},
    {"IDirect3DTexture8::UnlockRect", t_UnlockRect}, {"IDirect3DTexture8::AddDirtyRect", t_AddDirtyRect},
};
static const ComEntry kCubeVt[] = {
    RES_COMMON("IDirect3DCubeTexture8"),
    {"IDirect3DCubeTexture8::SetLOD", t_SetLOD}, {"IDirect3DCubeTexture8::GetLOD", t_GetLOD},
    {"IDirect3DCubeTexture8::GetLevelCount", t_GetLevelCount}, {"IDirect3DCubeTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DCubeTexture8::GetCubeMapSurface", c_GetCubeMapSurface},
    {"IDirect3DCubeTexture8::LockRect", c_LockRect}, {"IDirect3DCubeTexture8::UnlockRect", c_UnlockRect},
    {"IDirect3DCubeTexture8::AddDirtyRect", c_AddDirtyRect},
};
static const ComEntry kSurfVt[] = {
    {"IDirect3DSurface8::QueryInterface", r_QueryInterface}, {"IDirect3DSurface8::AddRef", r_AddRef},
    {"IDirect3DSurface8::Release", r_Release}, {"IDirect3DSurface8::GetDevice", r_GetDevice},
    {"IDirect3DSurface8::SetPrivateData", r_SetPrivateData}, {"IDirect3DSurface8::GetPrivateData", r_GetPrivateData},
    {"IDirect3DSurface8::FreePrivateData", r_FreePrivateData}, {"IDirect3DSurface8::GetContainer", s_GetContainer},
    {"IDirect3DSurface8::GetDesc", s_GetDesc}, {"IDirect3DSurface8::LockRect", s_LockRect},
    {"IDirect3DSurface8::UnlockRect", s_UnlockRect},
};
static const ComEntry kVbVt[] = {
    RES_COMMON("IDirect3DVertexBuffer8"),
    {"IDirect3DVertexBuffer8::Lock", b_Lock}, {"IDirect3DVertexBuffer8::Unlock", b_Unlock},
    {"IDirect3DVertexBuffer8::GetDesc", vb_GetDesc},
};
static const ComEntry kIbVt[] = {
    RES_COMMON("IDirect3DIndexBuffer8"),
    {"IDirect3DIndexBuffer8::Lock", b_Lock}, {"IDirect3DIndexBuffer8::Unlock", b_Unlock},
    {"IDirect3DIndexBuffer8::GetDesc", ib_GetDesc},
};

void res_init_vtables(void) {
    g_vt_tex = com_vtable(kTexVt, static_cast<int>(sizeof(kTexVt) / sizeof(kTexVt[0])));
    g_vt_cube = com_vtable(kCubeVt, static_cast<int>(sizeof(kCubeVt) / sizeof(kCubeVt[0])));
    g_vt_surf = com_vtable(kSurfVt, static_cast<int>(sizeof(kSurfVt) / sizeof(kSurfVt[0])));
    g_vt_vb = com_vtable(kVbVt, static_cast<int>(sizeof(kVbVt) / sizeof(kVbVt[0])));
    g_vt_ib = com_vtable(kIbVt, static_cast<int>(sizeof(kIbVt) / sizeof(kIbVt[0])));
}
