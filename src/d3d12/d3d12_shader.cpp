#include "d3d12_backend.h"
#include "d3d12_upscaler.h"
#include "d3d12_raytracing.h"
#include "d3d12_aa.h"
#include "../game/definitive_ui.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

static void sp(std::string &out, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (static_cast<size_t>(n) < sizeof(buf)) {
        out.append(buf, static_cast<size_t>(n));
    } else {
        std::string big(static_cast<size_t>(n) + 1, '\0');
        va_start(ap, fmt);
        vsnprintf(big.data(), big.size(), fmt, ap);
        va_end(ap);
        out.append(big.data(), static_cast<size_t>(n));
    }
}

struct alignas(256) DrawCB {
    float c[96][4];
    float pc[8][4];
    float uWVP[16];
    float uWV[16];
    float uViewProj[16];
    float uWorld[4][16];
    float uTexM[8][16];
    float uNormalM[3][4];
    float uMat[4][4];
    float uAmbient[4];
    float uLtDiffuse[8][4];
    float uLtSpecular[8][4];
    float uLtAmbient[8][4];
    float uLtPos[8][4];
    float uLtDir[8][4];
    float uLtAtt[8][4];
    float uLtSpot[8][4];
    float uVp[4];
    float uHalfPix[4];
    float uTFactor[4];
    float uFogColor[4];
    float uFogParams[4];
    float prev_c[96][4];
    float uPrevWVP[16];
    float uPrevViewProj[16];
    float uPrevWorld[4][16];
    float uClipToPrevClip[16];
    float uJitterNdc[4];
    float uMvParams[4];
};
static constexpr uint32_t kDrawCBSize = (sizeof(DrawCB) + 255u) & ~255u;

static const char *kHlslCBAndHelpers = R"(
cbuffer DrawCB : register(b0) {
    float4 c[96];
    float4 pc[8];
    row_major float4x4 uWVP;
    row_major float4x4 uWV;
    row_major float4x4 uViewProj;
    row_major float4x4 uWorld[4];
    row_major float4x4 uTexM[8];
    float4 uNormalM[3];
    float4 uMat[4];
    float4 uAmbient;
    float4 uLtDiffuse[8];
    float4 uLtSpecular[8];
    float4 uLtAmbient[8];
    float4 uLtPos[8];
    float4 uLtDir[8];
    float4 uLtAtt[8];
    float4 uLtSpot[8];
    float4 uVp;
    float4 uHalfPix;
    float4 uTFactor;
    float4 uFogColor;
    float4 uFogParams;
    float4 prev_c[96];
    row_major float4x4 uPrevWVP;
    row_major float4x4 uPrevViewProj;
    row_major float4x4 uPrevWorld[4];
    row_major float4x4 uClipToPrevClip;
    float4 uJitterNdc;
    float4 uMvParams;
};
float4 to4_(float4 v) { return v; }
float4 to4_(float s)  { return float4(s, s, s, s); }
float rcp_(float x) { return x == 0.0 ? 3.0e38 : 1.0 / x; }
float rsq_(float x) { x = abs(x); return x == 0.0 ? 3.0e38 : rsqrt(x); }
float log_(float x) { x = abs(x); return x == 0.0 ? -3.0e38 : log2(x); }
float4 lit_(float4 s) {
    float d = max(s.x, 0.0);
    float p = clamp(s.w, -127.9961, 127.9961);
    return float4(1.0, d, (s.x > 0.0 && s.y > 0.0) ? pow(s.y, p) : 0.0, 1.0);
}
float4 expp_(float x) { float f = floor(x); return float4(exp2(f), x - f, exp2(x), 1.0); }
)";

struct VsSrcOp {
    uint8_t type = 0;
    uint8_t n = 0;
    uint8_t rel = 0;
    uint8_t mod = 0;
    uint8_t sw[4] = {0, 1, 2, 3};
};

struct VsPosOp {
    uint8_t op = 0;
    uint8_t np = 0;
    uint8_t dst_type = 0;
    uint8_t dst_n = 0;
    uint8_t dst_mask = 0xFu;
    uint8_t dst_sat = 0;
    VsSrcOp src[3];
};

struct D3d8VShader {
    bool used = false;
    bool has_func = false;
    std::string hlsl_body;
    std::string hlsl_prev_pos_body;
    std::vector<uint32_t> tokens;
    std::vector<VsPosOp> pos_ops;
    uint16_t pos_in_mask = 0;
    bool fast_mat4_ok = false;
    uint32_t fast_mat4_stream = 0;
    uint32_t fast_mat4_offset = 0;
    int fast_mat4_type = 0;
    uint32_t fast_mat4_cbase = 0;
    VsInput in[16];
    float consts[96][4] = {};
    uint8_t const_set[96] = {};
    uint32_t hash = 0;
};
struct D3d8PShader {
    bool used = false;
    std::string hlsl_body;
    uint32_t hash = 0;
};

static D3d8VShader g_vshaders[1024];
static D3d8PShader g_pshaders[256];
static constexpr uint32_t VS_BASE = 0xF0000001u;

static uint32_t fnv1a(const void *data, size_t len) {
    uint32_t h = 2166136261u;
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; i++) h = (h ^ p[i]) * 16777619u;
    return h ? h : 1u;
}

static D3d8VShader *vs_of(uint32_t h) {
    return (h >= VS_BASE && h - VS_BASE < 1024u && g_vshaders[h - VS_BASE].used) ? &g_vshaders[h - VS_BASE] : nullptr;
}
static D3d8PShader *ps_of(uint32_t h) {
    return (h > 0 && h < 256u && g_pshaders[h].used) ? &g_pshaders[h] : nullptr;
}

const VsInput *shader_vs_inputs(uint32_t h) {
    D3d8VShader *v = vs_of(h);
    if (!v) rt_fatal("draw with unknown vertex shader handle 0x%08X", h);
    return v->in;
}

bool shader_vs_has_func(uint32_t h) {
    const D3d8VShader *v = vs_of(h);
    return v != nullptr && v->has_func;
}

uint16_t shader_vs_pos_input_mask(uint32_t h) {
    const D3d8VShader *v = vs_of(h);
    return v ? v->pos_in_mask : 0u;
}

bool shader_vs_get_fast_mat4(uint32_t h, uint32_t *out_stream, uint32_t *out_offset, int *out_type, uint32_t *out_cbase) {
    const D3d8VShader *v = vs_of(h);
    if (!v || !v->fast_mat4_ok) return false;
    if (out_stream) *out_stream = v->fast_mat4_stream;
    if (out_offset) *out_offset = v->fast_mat4_offset;
    if (out_type) *out_type = v->fast_mat4_type;
    if (out_cbase) *out_cbase = v->fast_mat4_cbase;
    return true;
}

static const int8_t kNParams[90] = {
    0, 2, 3, 3, 4, 3, 2, 2, 3, 3, 3, 3, 3, 3, 2, 2, 2, 3, 4, 2, 3, 3, 3, 3, 3,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 2, 2, 4, 5, 2, 2, 2, 2, 2, 1, 4, 3
};

static std::string mask_str(uint32_t tok) {
    uint32_t w = (tok >> 16) & 0xFu;
    if (w == 0xFu || w == 0u) return "";
    std::string m = ".";
    for (int c = 0; c < 4; c++) if (w & (1u << c)) m.push_back("xyzw"[c]);
    return m;
}

static std::string reg_name(uint32_t tok, bool vs, bool rel, const char *c_arr = "c") {
    uint32_t type = (tok >> 28) & 7u, n = tok & 0x7FFu;
    char buf[64];
    switch (type) {
    case 0: snprintf(buf, sizeof(buf), "r%u", n); break;
    case 1: snprintf(buf, sizeof(buf), vs ? "v%u" : "vC%u", n); break;
    case 2:
        if (vs && rel) snprintf(buf, sizeof(buf), "%s[clamp(a0 + %u, 0, 95)]", c_arr, n);
        else if (vs) snprintf(buf, sizeof(buf), "%s[%u]", c_arr, n);
        else snprintf(buf, sizeof(buf), "c%u", n);
        break;
    case 3: snprintf(buf, sizeof(buf), vs ? "a0f" : "t%u", n); break;
    case 4: snprintf(buf, sizeof(buf), n == 0 ? "oPos" : (n == 1 ? "oFog" : "oPts")); break;
    case 5: snprintf(buf, sizeof(buf), "oD%u", n); break;
    case 6: snprintf(buf, sizeof(buf), "oT%u", n); break;
    default: snprintf(buf, sizeof(buf), "r0"); break;
    }
    return buf;
}

static std::string src_expr(uint32_t tok, bool vs, const char *c_arr = "c") {
    std::string r = reg_name(tok, vs, ((tok >> 13) & 1u) != 0, c_arr);
    uint32_t s = (tok >> 16) & 0xFFu;
    if (s != 0xE4u) {
        r.push_back('.');
        for (int i = 0; i < 4; i++) r.push_back("xyzw"[(s >> (2 * i)) & 3u]);
    }
    switch ((tok >> 24) & 0xFu) {
    case 1: return "(-" + r + ")";
    case 2: return "(" + r + " - 0.5)";
    case 3: return "(0.5 - " + r + ")";
    case 4: return "(2.0 * " + r + " - 1.0)";
    case 5: return "(1.0 - 2.0 * " + r + ")";
    case 6: return "(1.0 - " + r + ")";
    case 7: return "(2.0 * " + r + ")";
    case 8: return "(-2.0 * " + r + ")";
    default: return r;
    }
}

static void emit_dst(std::string &b, uint32_t tok, bool vs, const std::string &expr) {
    std::string d = reg_name(tok, vs, false);
    int shift = static_cast<int>((tok >> 24) & 0xFu);
    static const char *kScale[16] = {"", " * 2.0", " * 4.0", " * 8.0", "", "", "", "", "", "", "", "", "", " * 0.125", " * 0.25", " * 0.5"};
    std::string e = "(" + expr + ")" + (vs ? "" : kScale[shift]);
    if ((tok >> 20) & 1u) e = "saturate(" + e + ")";
    std::string m = mask_str(tok);
    if (d == "oFog" || d == "oPts") sp(b, "  %s = to4_(%s).x;\n", d.c_str(), e.c_str());
    else if (d == "a0f") sp(b, "  a0 = (int)floor(to4_(%s).x);\n", e.c_str());
    else sp(b, "  %s%s = to4_(%s)%s;\n", d.c_str(), m.c_str(), e.c_str(), m.c_str());
}

static bool emit_alu(std::string &b, uint32_t op, const uint32_t *p, bool vs, const char *c_arr = "c") {
    int np = kNParams[op];
    std::string s0 = (np > 1) ? src_expr(p[1], vs, c_arr) : "";
    std::string s1 = (np > 2) ? src_expr(p[2], vs, c_arr) : "";
    std::string s2 = (np > 3) ? src_expr(p[3], vs, c_arr) : "";
    std::string e;
    switch (op) {
    case 1: e = s0; break;
    case 2: e = s0 + " + " + s1; break;
    case 3: e = s0 + " - " + s1; break;
    case 4: e = s0 + " * " + s1 + " + " + s2; break;
    case 5: e = s0 + " * " + s1; break;
    case 6: e = "to4_(rcp_(" + s0 + ".w))"; break;
    case 7: e = "to4_(rsq_(" + s0 + ".w))"; break;
    case 8: e = "to4_(dot((" + s0 + ").xyz, (" + s1 + ").xyz))"; break;
    case 9: e = "to4_(dot(" + s0 + ", " + s1 + "))"; break;
    case 10: e = "min(" + s0 + ", " + s1 + ")"; break;
    case 11: e = "max(" + s0 + ", " + s1 + ")"; break;
    case 12: e = "float4((" + s0 + ") < (" + s1 + "))"; break;
    case 13: e = "float4((" + s0 + ") >= (" + s1 + "))"; break;
    case 14: e = "to4_(exp2((" + s0 + ").w))"; break;
    case 15: e = "to4_(log_((" + s0 + ").w))"; break;
    case 16: e = "lit_(" + s0 + ")"; break;
    case 17: e = "float4(1.0, (" + s0 + ").y * (" + s1 + ").y, (" + s0 + ").z, (" + s1 + ").w)"; break;
    case 18: e = "lerp(" + s2 + ", " + s1 + ", " + s0 + ")"; break;
    case 19: e = "frac(" + s0 + ")"; break;
    case 78: e = "expp_((" + s0 + ").w)"; break;
    case 79: e = "to4_(log_((" + s0 + ").w))"; break;
    case 20: case 21: case 22: case 23: case 24: {
        static const int kRows[] = {4, 3, 4, 3, 2}, kDims[] = {4, 4, 3, 3, 3};
        int nr = kRows[op - 20], dim = kDims[op - 20];
        bool rel = ((p[2] >> 13) & 1u) != 0;
        uint32_t reg_idx = p[2] & 0x7FFu;
        uint32_t reg_type = (p[2] >> 28) & 7u;
        e = "float4(";
        for (int i = 0; i < 4; i++) {
            if (i < nr) {
                char row[64];
                if (reg_type == 2 && vs) {
                    if (rel) snprintf(row, sizeof(row), "%s[clamp(a0 + %u, 0, 95)]", c_arr, reg_idx + static_cast<uint32_t>(i));
                    else snprintf(row, sizeof(row), "%s[%u]", c_arr, (reg_idx + static_cast<uint32_t>(i)) % 96u);
                } else {
                    snprintf(row, sizeof(row), "r%u", reg_idx + static_cast<uint32_t>(i));
                }
                if (dim == 4) e += "dot(" + s0 + ", " + row + ")";
                else e += "dot((" + s0 + ").xyz, (" + std::string(row) + ").xyz)";
            } else {
                e += "0.0";
            }
            e += (i < 3) ? ", " : ")";
        }
        break;
    }
    case 80: e = "((" + s0 + ").w > 0.5 ? (" + s1 + ") : (" + s2 + "))"; break;
    case 88: e = "(((" + s0 + ") >= 0.0) ? (" + s1 + ") : (" + s2 + "))"; break;
    default: return false;
    }
    emit_dst(b, p[0], vs, e);
    return true;
}

static void parse_decl(D3d8VShader &v, uint32_t decl) {
    for (int i = 0; i < 16; i++) v.in[i] = {-1, 0, 0};
    int stream = 0, off = 0;
    static const int kTSize[8] = {4, 8, 12, 16, 4, 4, 4, 8};
    for (uint32_t p = decl;; p += 4) {
        uint32_t t = MEM32(p), kind = t >> 29;
        if (t == 0xFFFFFFFFu) break;
        if (kind == 1) { stream = static_cast<int>(t & 0xFu); off = 0; }
        else if (kind == 2) {
            if (t & (1u << 28)) off += 4 * static_cast<int>((t >> 16) & 0xFu);
            else {
                uint32_t type = (t >> 16) & 0xFu, reg = t & 0x1Fu;
                if (reg < 16) v.in[reg] = {stream, off, static_cast<int>(type)};
                off += kTSize[type & 7u];
            }
        } else if (kind == 4) {
            uint32_t n = (t >> 25) & 0xFu, addr = t & 0x7Fu;
            for (uint32_t i = 0; i < n * 4 && addr + i / 4 < 96; i++) {
                v.consts[addr + i / 4][i % 4] = MEMF(p + 4 + 4 * i);
                v.const_set[addr + i / 4] = 1;
            }
            p += 16u * n;
        }
    }
}

static std::string translate_vs_body(const D3d8VShader &v, uint32_t func, bool prev_only) {
    std::string b;
    const char *c_arr = prev_only ? "prev_c" : "c";
    if (prev_only) {
        sp(b, "float4 vs_prev_pos(VSIn inp) {\n"
              "  int a0 = 0;\n"
              "  float4 oPos = 0, oD0 = 0, oD1 = 0;\n"
              "  float4 oT0 = 0, oT1 = 0, oT2 = 0, oT3 = 0, oT4 = 0, oT5 = 0, oT6 = 0, oT7 = 0;\n"
              "  float oFog = 1.0, oPts = 1.0;\n");
    } else {
        sp(b, "void vs_main(VSIn inp, out float4 oPos, out float4 oD0, out float4 oD1,\n"
              "  out float4 oT0, out float4 oT1, out float4 oT2, out float4 oT3,\n"
              "  out float4 oT4, out float4 oT5, out float4 oT6, out float4 oT7,\n"
              "  out float oFog, out float oPts) {\n"
              "  int a0 = 0;\n");
    }
    for (int i = 0; i < 16; i++) {
        if (v.in[i].stream >= 0) sp(b, "  float4 v%d = float4(inp.v%d);\n", i, i);
        else sp(b, "  float4 v%d = float4(0.0, 0.0, 0.0, 1.0);\n", i);
    }
    sp(b, "  float4 r0=0, r1=0, r2=0, r3=0, r4=0, r5=0, r6=0, r7=0, r8=0, r9=0, r10=0, r11=0;\n");
    if (!prev_only) {
        sp(b, "  oPos = 0; oD0 = float4(1,1,1,1); oD1 = 0; oFog = 1.0; oPts = 1.0;\n"
              "  oT0 = oT1 = oT2 = oT3 = oT4 = oT5 = oT6 = oT7 = float4(0,0,0,1);\n");
    }
    for (uint32_t p = func + 4;;) {
        uint32_t t = MEM32(p), op = t & 0xFFFFu;
        if (t == 0x0000FFFFu) break;
        if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
        if (op >= 90 || (op && !kNParams[op])) rt_fatal("vs: unknown opcode %u", op);
        uint32_t prm[8] = {};
        for (int i = 0; i < kNParams[op]; i++) prm[i] = MEM32(p + 4 + 4 * i);
        if (op && !emit_alu(b, op, prm, true, c_arr)) rt_fatal("vs: unsupported opcode %u", op);
        p += 4 + 4 * static_cast<uint32_t>(kNParams[op]);
    }
    if (prev_only) sp(b, "  return oPos;\n}\n");
    else sp(b, "}\n");
    return b;
}

static void build_vs_pos_program(D3d8VShader &v) {
    v.pos_ops.clear();
    v.pos_in_mask = 0;
    v.fast_mat4_ok = false;

    std::vector<VsPosOp> all_ops;
    size_t pc = 0;
    const size_t ntok = v.tokens.size();
    while (pc < ntok) {
        uint32_t t = v.tokens[pc++];
        if (t == 0x0000FFFFu) break;
        uint32_t op = t & 0xFFFFu;
        int np = (op < 90) ? kNParams[op] : 0;
        if (pc + static_cast<size_t>(np) > ntok) break;
        const uint32_t *p = &v.tokens[pc];
        pc += static_cast<size_t>(np);
        if (op == 0u || np < 1) continue;

        VsPosOp ins{};
        ins.op = static_cast<uint8_t>(op);
        ins.np = static_cast<uint8_t>(np);
        ins.dst_type = static_cast<uint8_t>((p[0] >> 28) & 7u);
        ins.dst_n = static_cast<uint8_t>(p[0] & 0xFFu);
        uint32_t w = (p[0] >> 16) & 0xFu;
        ins.dst_mask = static_cast<uint8_t>(w ? w : 0xFu);
        ins.dst_sat = static_cast<uint8_t>((p[0] >> 20) & 1u);
        for (int s = 0; s < 3 && (s + 1) < np; s++) {
            uint32_t st = p[s + 1];
            ins.src[s].type = static_cast<uint8_t>((st >> 28) & 7u);
            ins.src[s].n = static_cast<uint8_t>(st & 0xFFu);
            ins.src[s].rel = static_cast<uint8_t>((st >> 13) & 1u);
            ins.src[s].mod = static_cast<uint8_t>((st >> 24) & 0xFu);
            uint32_t sw = (st >> 16) & 0xFFu;
            for (int c = 0; c < 4; c++) ins.src[s].sw[c] = static_cast<uint8_t>((sw >> (2 * c)) & 3u);
        }
        all_ops.push_back(ins);
    }

    uint16_t live_r = 0u;
    bool live_a0 = false;
    std::vector<uint8_t> keep(all_ops.size(), 0u);
    for (int i = static_cast<int>(all_ops.size()) - 1; i >= 0; i--) {
        const VsPosOp &ins = all_ops[static_cast<size_t>(i)];
        bool needed = false;
        if (ins.dst_type == 4u && ins.dst_n == 0u) {
            needed = true;
        } else if (ins.dst_type == 0u && ins.dst_n < 12u) {
            if (live_r & static_cast<uint16_t>(1u << ins.dst_n)) needed = true;
        } else if (ins.dst_type == 3u) {
            if (live_a0) needed = true;
        }
        if (!needed) continue;

        keep[static_cast<size_t>(i)] = 1u;
        if (ins.dst_type == 0u && ins.dst_n < 12u && ins.dst_mask == 0xFu) {
            live_r &= static_cast<uint16_t>(~(1u << ins.dst_n));
        } else if (ins.dst_type == 3u) {
            live_a0 = false;
        }

        int nsrc = std::min(static_cast<int>(ins.np) - 1, 3);
        for (int s = 0; s < nsrc; s++) {
            const VsSrcOp &so = ins.src[s];
            if (so.type == 0u && so.n < 12u) {
                live_r |= static_cast<uint16_t>(1u << so.n);
                if (s == 1 && ins.op >= 20u && ins.op <= 24u) {
                    static const int kRows[] = {4, 3, 4, 3, 2};
                    int nr = kRows[ins.op - 20u];
                    for (int rr = 1; rr < nr; rr++) {
                        if (so.n + rr < 12u) live_r |= static_cast<uint16_t>(1u << (so.n + rr));
                    }
                }
            } else if (so.type == 1u && so.n < 16u) {
                v.pos_in_mask |= static_cast<uint16_t>(1u << so.n);
            } else if (so.type == 2u && so.rel) {
                live_a0 = true;
            }
        }
    }

    for (size_t i = 0; i < all_ops.size(); i++) {
        if (keep[i]) v.pos_ops.push_back(all_ops[i]);
    }

    auto is_ident_src = [](const VsSrcOp &s) -> bool {
        return s.mod == 0u && s.rel == 0u && s.sw[0] == 0u && s.sw[1] == 1u && s.sw[2] == 2u && s.sw[3] == 3u;
    };

    if (v.pos_ops.size() == 1u) {
        const VsPosOp &ins = v.pos_ops[0];
        if (ins.op == 20u && ins.dst_type == 4u && ins.dst_n == 0u && ins.dst_mask == 0xFu && ins.dst_sat == 0u &&
            ins.src[0].type == 1u && ins.src[0].n < 16u && is_ident_src(ins.src[0]) &&
            ins.src[1].type == 2u && ins.src[1].rel == 0u && ins.src[1].n <= 92u) {
            const VsInput &inp = v.in[ins.src[0].n];
            if (inp.stream >= 0 && inp.stream < 16 && (inp.type == 2 || inp.type == 3)) {
                v.fast_mat4_ok = true;
                v.fast_mat4_stream = static_cast<uint32_t>(inp.stream);
                v.fast_mat4_offset = static_cast<uint32_t>(inp.offset);
                v.fast_mat4_type = inp.type;
                v.fast_mat4_cbase = ins.src[1].n;
            }
        }
    } else if (v.pos_ops.size() == 4u) {
        int vreg_idx = -1;
        int c_for_comp[4] = {-1, -1, -1, -1};
        bool ok4 = true;
        for (size_t i = 0; i < 4u; i++) {
            const VsPosOp &ins = v.pos_ops[i];
            if (ins.op != 9u || ins.dst_type != 4u || ins.dst_n != 0u || ins.dst_sat != 0u) { ok4 = false; break; }
            int comp = -1;
            if (ins.dst_mask == 1u) comp = 0;
            else if (ins.dst_mask == 2u) comp = 1;
            else if (ins.dst_mask == 4u) comp = 2;
            else if (ins.dst_mask == 8u) comp = 3;
            else { ok4 = false; break; }
            const VsSrcOp *sv = nullptr;
            const VsSrcOp *sc = nullptr;
            if (ins.src[0].type == 1u && ins.src[1].type == 2u) { sv = &ins.src[0]; sc = &ins.src[1]; }
            else if (ins.src[1].type == 1u && ins.src[0].type == 2u) { sv = &ins.src[1]; sc = &ins.src[0]; }
            else { ok4 = false; break; }
            if (!is_ident_src(*sv) || !is_ident_src(*sc) || sv->n >= 16u || sc->n >= 96u) { ok4 = false; break; }
            if (vreg_idx < 0) vreg_idx = sv->n;
            else if (vreg_idx != sv->n) { ok4 = false; break; }
            c_for_comp[comp] = sc->n;
        }
        if (ok4 && vreg_idx >= 0 && c_for_comp[0] >= 0 &&
            c_for_comp[1] == c_for_comp[0] + 1 &&
            c_for_comp[2] == c_for_comp[0] + 2 &&
            c_for_comp[3] == c_for_comp[0] + 3 &&
            c_for_comp[0] <= 92) {
            const VsInput &inp = v.in[vreg_idx];
            if (inp.stream >= 0 && inp.stream < 16 && (inp.type == 2 || inp.type == 3)) {
                v.fast_mat4_ok = true;
                v.fast_mat4_stream = static_cast<uint32_t>(inp.stream);
                v.fast_mat4_offset = static_cast<uint32_t>(inp.offset);
                v.fast_mat4_type = inp.type;
                v.fast_mat4_cbase = static_cast<uint32_t>(c_for_comp[0]);
            }
        }
    }
}

uint32_t shader_create_vs(uint32_t decl, uint32_t func) {
    for (uint32_t i = 0; i < 1024u; i++) {
        if (!g_vshaders[i].used) {
            D3d8VShader &v = g_vshaders[i];
            v = D3d8VShader{};
            v.used = true;
            parse_decl(v, decl);
            v.has_func = (func != 0);
            if (func) {
                v.hlsl_body = translate_vs_body(v, func, false);
                v.hlsl_prev_pos_body = translate_vs_body(v, func, true);
                v.hash = fnv1a(v.hlsl_body.data(), v.hlsl_body.size());
                v.tokens.clear();
                for (uint32_t p = func + 4;;) {
                    uint32_t t = MEM32(p), op = t & 0xFFFFu;
                    if (t == 0x0000FFFFu) { v.tokens.push_back(t); break; }
                    if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
                    v.tokens.push_back(t);
                    int np = (op < 90) ? kNParams[op] : 0;
                    for (int k = 0; k < np; k++) {
                        uint32_t w = MEM32(p + 4 + 4 * static_cast<uint32_t>(k));
                        v.tokens.push_back(w);
                    }
                    p += 4 + 4 * static_cast<uint32_t>(np);
                }
                build_vs_pos_program(v);
            }
            return VS_BASE + i;
        }
    }
    rt_fatal("too many vertex shaders");
}

void shader_delete_vs(uint32_t h) {
    if (D3d8VShader *v = vs_of(h)) {
        v->hlsl_body.clear();
        v->hlsl_prev_pos_body.clear();
        v->tokens.clear();
        v->pos_ops.clear();
        v->pos_in_mask = 0;
        v->fast_mat4_ok = false;
        v->used = false;
    }
}

bool shader_eval_vs_clip_pos(uint32_t vs_handle, const float vsc[96][4],
                             const uint8_t *vtx_streams[16], const uint32_t strides[16],
                             uint32_t vtx_idx, float out_clip[4]) {
    const D3d8VShader *v = vs_of(vs_handle);
    if (!v || !v->has_func || v->pos_ops.empty()) return false;

    float vreg[16][4];
    uint16_t mask = v->pos_in_mask;
    while (mask) {
        int i = 0;
        uint16_t bit = mask & static_cast<uint16_t>(-static_cast<int16_t>(mask));
        while ((bit >> i) > 1u) i++;
        mask ^= bit;

        vreg[i][0] = 0.0f; vreg[i][1] = 0.0f; vreg[i][2] = 0.0f; vreg[i][3] = 1.0f;
        int st = v->in[i].stream;
        if (st < 0 || st >= 16 || !vtx_streams[st] || strides[st] == 0u) continue;
        const uint8_t *ptr = vtx_streams[st] + static_cast<size_t>(vtx_idx) * strides[st] + static_cast<size_t>(v->in[i].offset);
        switch (v->in[i].type) {
        case 0: memcpy(&vreg[i][0], ptr, 4); break;
        case 1: memcpy(vreg[i], ptr, 8); break;
        case 2: memcpy(vreg[i], ptr, 12); break;
        case 3: memcpy(vreg[i], ptr, 16); break;
        case 4:
            vreg[i][0] = static_cast<float>(ptr[2]) * (1.0f / 255.0f);
            vreg[i][1] = static_cast<float>(ptr[1]) * (1.0f / 255.0f);
            vreg[i][2] = static_cast<float>(ptr[0]) * (1.0f / 255.0f);
            vreg[i][3] = static_cast<float>(ptr[3]) * (1.0f / 255.0f);
            break;
        case 5:
            vreg[i][0] = static_cast<float>(ptr[0]);
            vreg[i][1] = static_cast<float>(ptr[1]);
            vreg[i][2] = static_cast<float>(ptr[2]);
            vreg[i][3] = static_cast<float>(ptr[3]);
            break;
        case 6: {
            int16_t s[2]; memcpy(s, ptr, 4);
            vreg[i][0] = static_cast<float>(s[0]);
            vreg[i][1] = static_cast<float>(s[1]);
            break;
        }
        case 7: {
            int16_t s[4]; memcpy(s, ptr, 8);
            vreg[i][0] = static_cast<float>(s[0]);
            vreg[i][1] = static_cast<float>(s[1]);
            vreg[i][2] = static_cast<float>(s[2]);
            vreg[i][3] = static_cast<float>(s[3]);
            break;
        }
        default: break;
        }
    }

    float r[12][4] = {};
    float oPos[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    int a0 = 0;

    auto read_src = [&](const VsSrcOp &so, float out[4]) {
        const float *base = r[0];
        if (so.type == 0u) base = r[so.n < 12u ? so.n : 0u];
        else if (so.type == 1u) base = vreg[so.n < 16u ? so.n : 0u];
        else if (so.type == 2u) {
            int idx = so.rel ? std::clamp(a0 + static_cast<int>(so.n), 0, 95) : static_cast<int>(so.n % 96u);
            base = vsc[idx];
        }
        out[0] = base[so.sw[0]];
        out[1] = base[so.sw[1]];
        out[2] = base[so.sw[2]];
        out[3] = base[so.sw[3]];
        if (so.mod) {
            for (int c = 0; c < 4; c++) {
                float x = out[c];
                switch (so.mod) {
                case 1: x = -x; break;
                case 2: x = x - 0.5f; break;
                case 3: x = 0.5f - x; break;
                case 4: x = 2.0f * x - 1.0f; break;
                case 5: x = 1.0f - 2.0f * x; break;
                case 6: x = 1.0f - x; break;
                case 7: x = 2.0f * x; break;
                case 8: x = -2.0f * x; break;
                default: break;
                }
                out[c] = x;
            }
        }
    };

    const size_t nops = v->pos_ops.size();
    const VsPosOp *ops = v->pos_ops.data();
    for (size_t oi = 0; oi < nops; oi++) {
        const VsPosOp &ins = ops[oi];
        float s0[4], s1[4], s2[4], res[4];
        if (ins.np > 1u) read_src(ins.src[0], s0);
        if (ins.np > 2u && (ins.op < 20u || ins.op > 24u)) read_src(ins.src[1], s1);
        if (ins.np > 3u) read_src(ins.src[2], s2);

        switch (ins.op) {
        case 1: res[0] = s0[0]; res[1] = s0[1]; res[2] = s0[2]; res[3] = s0[3]; break;
        case 2: res[0] = s0[0] + s1[0]; res[1] = s0[1] + s1[1]; res[2] = s0[2] + s1[2]; res[3] = s0[3] + s1[3]; break;
        case 3: res[0] = s0[0] - s1[0]; res[1] = s0[1] - s1[1]; res[2] = s0[2] - s1[2]; res[3] = s0[3] - s1[3]; break;
        case 4: res[0] = s0[0]*s1[0] + s2[0]; res[1] = s0[1]*s1[1] + s2[1]; res[2] = s0[2]*s1[2] + s2[2]; res[3] = s0[3]*s1[3] + s2[3]; break;
        case 5: res[0] = s0[0]*s1[0]; res[1] = s0[1]*s1[1]; res[2] = s0[2]*s1[2]; res[3] = s0[3]*s1[3]; break;
        case 6: { float x = (s0[3] == 0.0f) ? 3.0e38f : (1.0f / s0[3]); res[0] = res[1] = res[2] = res[3] = x; break; }
        case 7: { float ax = fabsf(s0[3]); float x = (ax == 0.0f) ? 3.0e38f : (1.0f / sqrtf(ax)); res[0] = res[1] = res[2] = res[3] = x; break; }
        case 8: { float d = s0[0]*s1[0] + s0[1]*s1[1] + s0[2]*s1[2]; res[0] = res[1] = res[2] = res[3] = d; break; }
        case 9: { float d = s0[0]*s1[0] + s0[1]*s1[1] + s0[2]*s1[2] + s0[3]*s1[3]; res[0] = res[1] = res[2] = res[3] = d; break; }
        case 10: for (int c = 0; c < 4; c++) res[c] = std::min(s0[c], s1[c]); break;
        case 11: for (int c = 0; c < 4; c++) res[c] = std::max(s0[c], s1[c]); break;
        case 12: for (int c = 0; c < 4; c++) res[c] = (s0[c] < s1[c]) ? 1.0f : 0.0f; break;
        case 13: for (int c = 0; c < 4; c++) res[c] = (s0[c] >= s1[c]) ? 1.0f : 0.0f; break;
        case 14: { float x = exp2f(s0[3]); res[0] = res[1] = res[2] = res[3] = x; break; }
        case 15:
        case 79: { float ax = fabsf(s0[3]); float x = (ax == 0.0f) ? -3.0e38f : log2f(ax); res[0] = res[1] = res[2] = res[3] = x; break; }
        case 16: {
            float d = std::max(s0[0], 0.0f);
            float pw = std::clamp(s0[3], -127.9961f, 127.9961f);
            res[0] = 1.0f; res[1] = d; res[2] = (s0[0] > 0.0f && s0[1] > 0.0f) ? powf(s0[1], pw) : 0.0f; res[3] = 1.0f;
            break;
        }
        case 17: res[0] = 1.0f; res[1] = s0[1] * s1[1]; res[2] = s0[2]; res[3] = s1[3]; break;
        case 18: for (int c = 0; c < 4; c++) res[c] = s2[c] + (s1[c] - s2[c]) * s0[c]; break;
        case 19: for (int c = 0; c < 4; c++) res[c] = s0[c] - floorf(s0[c]); break;
        case 78: { float f = floorf(s0[3]); res[0] = exp2f(f); res[1] = s0[3] - f; res[2] = exp2f(s0[3]); res[3] = 1.0f; break; }
        case 20: case 21: case 22: case 23: case 24: {
            static const int kRows[] = {4, 3, 4, 3, 2}, kDims[] = {4, 4, 3, 3, 3};
            int nr = kRows[ins.op - 20u], dim = kDims[ins.op - 20u];
            const VsSrcOp &sm = ins.src[1];
            for (int i = 0; i < 4; i++) {
                if (i < nr) {
                    const float *row = r[0];
                    if (sm.type == 2u) {
                        int idx = sm.rel ? std::clamp(a0 + static_cast<int>(sm.n) + i, 0, 95)
                                         : static_cast<int>((static_cast<uint32_t>(sm.n) + static_cast<uint32_t>(i)) % 96u);
                        row = vsc[idx];
                    } else {
                        uint32_t ri = static_cast<uint32_t>(sm.n) + static_cast<uint32_t>(i);
                        row = r[ri < 12u ? ri : 0u];
                    }
                    float d = s0[0]*row[0] + s0[1]*row[1] + s0[2]*row[2];
                    if (dim == 4) d += s0[3]*row[3];
                    res[i] = d;
                } else {
                    res[i] = 0.0f;
                }
            }
            break;
        }
        case 80: for (int c = 0; c < 4; c++) res[c] = (s0[3] > 0.5f) ? s1[c] : s2[c]; break;
        case 88: for (int c = 0; c < 4; c++) res[c] = (s0[c] >= 0.0f) ? s1[c] : s2[c]; break;
        default: res[0] = res[1] = res[2] = res[3] = 0.0f; break;
        }

        if (ins.dst_type == 3u) {
            float x = ins.dst_sat ? std::clamp(res[0], 0.0f, 1.0f) : res[0];
            a0 = static_cast<int>(floorf(x));
        } else {
            float *dst = (ins.dst_type == 0u && ins.dst_n < 12u) ? r[ins.dst_n]
                       : ((ins.dst_type == 4u && ins.dst_n == 0u) ? oPos : nullptr);
            if (dst) {
                if (ins.dst_mask == 0xFu && !ins.dst_sat) {
                    dst[0] = res[0]; dst[1] = res[1]; dst[2] = res[2]; dst[3] = res[3];
                } else {
                    for (int c = 0; c < 4; c++) {
                        if (ins.dst_mask & (1u << c)) dst[c] = ins.dst_sat ? std::clamp(res[c], 0.0f, 1.0f) : res[c];
                    }
                }
            }
        }
    }

    out_clip[0] = oPos[0];
    out_clip[1] = oPos[1];
    out_clip[2] = oPos[2];
    out_clip[3] = oPos[3];
    return std::isfinite(oPos[0]) && std::isfinite(oPos[1]) && std::isfinite(oPos[2]) &&
           std::isfinite(oPos[3]) && fabsf(oPos[3]) > 1e-5f;
}

static std::string translate_ps_body(uint32_t func) {
    std::string b;
    uint32_t ver = MEM32(func) & 0xFFFFu;
    sp(b, "float4 ps_main(PSIn inp) {\n"
          "  float4 vC0 = inp.vD0, vC1 = inp.vD1;\n"
          "  float4 r0=0, r1=0, r2=0, r3=0, r4=0, r5=0;\n"
          "  float4 t0=0, t1=0, t2=0, t3=0, t4=0, t5=0;\n"
          "  float4 c0=pc[0], c1=pc[1], c2=pc[2], c3=pc[3], c4=pc[4], c5=pc[5], c6=pc[6], c7=pc[7];\n");
    for (uint32_t p = func + 4;;) {
        uint32_t t = MEM32(p), op = t & 0xFFFFu;
        if (t == 0x0000FFFFu) break;
        if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
        if (op == 0xFFFDu) { p += 4; continue; }
        if (op >= 90 || (op && !kNParams[op])) rt_fatal("ps: unknown opcode %u", op);
        uint32_t prm[8] = {};
        for (int i = 0; i < kNParams[op]; i++) prm[i] = MEM32(p + 4 + 4 * i);
        uint32_t n = prm[0] & 0x7FFu;
        switch (op) {
        case 0: break;
        case 81: {
            float x, y, z, w;
            memcpy(&x, &prm[1], 4); memcpy(&y, &prm[2], 4); memcpy(&z, &prm[3], 4); memcpy(&w, &prm[4], 4);
            sp(b, "  c%u = float4(%.9g, %.9g, %.9g, %.9g);\n", n, x, y, z, w);
            break;
        }
        case 66: sp(b, "  t%u = sample_stage%u(inp.vT%u);\n", n, n, n); break;
        case 64: sp(b, "  t%u = float4(saturate(inp.vT%u.xyz), 1.0);\n", n, n); break;
        case 65: sp(b, "  if (any(inp.vT%u.xyz < 0.0)) discard;\n", n); break;
        case 69: sp(b, "  t%u = sample_stage%u(float4(t%u.wx, 0.0, 1.0));\n", n, n, prm[1] & 0x7FFu); break;
        case 70: sp(b, "  t%u = sample_stage%u(float4(t%u.yz, 0.0, 1.0));\n", n, n, prm[1] & 0x7FFu); break;
        case 82: sp(b, "  t%u = sample_stage%u(float4(t%u.xyz, 1.0));\n", n, n, prm[1] & 0x7FFu); break;
        default:
            if (!emit_alu(b, op, prm, false)) rt_fatal("ps %X: unsupported opcode %u", ver, op);
        }
        p += 4 + 4 * static_cast<uint32_t>(kNParams[op]);
    }
    sp(b, "  return r0;\n}\n");
    return b;
}

uint32_t shader_create_ps(uint32_t func) {
    for (uint32_t i = 1; i < 256u; i++) {
        if (!g_pshaders[i].used) {
            g_pshaders[i].used = true;
            g_pshaders[i].hlsl_body = translate_ps_body(func);
            g_pshaders[i].hash = fnv1a(g_pshaders[i].hlsl_body.data(), g_pshaders[i].hlsl_body.size());
            return i;
        }
    }
    rt_fatal("too many pixel shaders");
}

void shader_delete_ps(uint32_t h) {
    if (D3d8PShader *p = ps_of(h)) { p->hlsl_body.clear(); p->used = false; }
}

struct VsKey {
    uint32_t vs_handle = 0;
    uint8_t ffp = 1;
    uint8_t mvec_out = 0;
    uint8_t rhw = 0, is_point = 0, normal = 0, diffuse = 0, specular = 0, lighting = 0, normalize = 0, localviewer = 0, colorvertex = 0;
    uint8_t diffsrc = 0, ambsrc = 0, specsrc = 0, emissrc = 0, vblend = 0, specenable = 0, fogmode = 0;
    uint8_t light[8] = {};
    uint8_t tci[8] = {}, tcgen[8] = {}, ttff[8] = {}, tcsize[8] = {}, colorop[8] = {};
    uint16_t present_mask = 0;
    uint8_t input_types[16] = {};
    bool operator==(const VsKey &o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
};

struct PsKey {
    uint32_t ps_handle = 0;
    uint8_t colorop[8] = {}, ca[8][3] = {}, alphaop[8] = {}, aa[8][3] = {}, result[8] = {}, textype[8] = {}, ttff[8] = {};
    uint8_t alphatest = 0, alphafunc = 0, fogenable = 0, fogtable = 0, specenable = 0, mvec_out = 0, mvec_alpha_clip = 0;
    bool operator==(const PsKey &o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
};

struct PsoKey {
    uint64_t vs_hash = 0;
    uint64_t ps_hash = 0;
    uint32_t layout_hash = 0;
    uint8_t topo = 0;
    uint8_t cull = 0, fill = 0, depth_clip = 1;
    int8_t zbias = 0;
    uint8_t zenable = 0, zwrite = 0, zfunc = 0;
    uint8_t stencil_en = 0, stencil_func = 0, stencil_fail = 0, stencil_zfail = 0, stencil_pass = 0;
    uint8_t stencil_rmask = 0xFF, stencil_wmask = 0xFF;
    uint8_t blend_en = 0, src_blend = 0, dst_blend = 0, blend_op = 0, color_mask = 0xF;
    uint8_t rtv_fmt = 0, dsv_fmt = 0;
    uint8_t mvec_bound = 0, mvec_write = 0;
    uint8_t sample_count = 1, alpha_to_cov = 0;
    bool operator==(const PsoKey &o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
};

struct BytesHash {
    template <typename T>
    size_t operator()(const T &k) const {
        uint64_t h = 14695981039346656037ULL;
        const uint8_t *p = reinterpret_cast<const uint8_t *>(&k);
        for (size_t i = 0; i < sizeof(T); i++) h = (h ^ p[i]) * 1099511628211ULL;
        return static_cast<size_t>(h);
    }
};

static std::unordered_map<VsKey, ComPtr<ID3DBlob>, BytesHash> g_vs_cache;
static std::unordered_map<PsKey, ComPtr<ID3DBlob>, BytesHash> g_ps_cache;
static std::unordered_map<PsoKey, ComPtr<ID3D12PipelineState>, BytesHash> g_pso_cache;

struct SamplerKey {
    uint8_t addr_u, addr_v, addr_w;
    uint8_t mag, min, mip, aniso;
    int8_t lod_bias_q;
    uint32_t border_argb;
    bool operator==(const SamplerKey &o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
};
static std::unordered_map<SamplerKey, uint32_t, BytesHash> g_sampler_cache;
static uint32_t g_sampler_next = 0;

void shader_init_cache(void) {
    g_vs_cache.clear();
    g_ps_cache.clear();
    g_pso_cache.clear();
    g_sampler_cache.clear();
    g_sampler_next = 0;
    dx_temporal_reset_history();
}

void shader_shutdown(void) {
    dx_temporal_reset_history();
    g_pso_cache.clear();
    g_vs_cache.clear();
    g_ps_cache.clear();
    g_sampler_cache.clear();
}

static D3D12_TEXTURE_ADDRESS_MODE map_addr(uint32_t a) {
    switch (a) {
    case 1: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 3: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case 5: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    }
}

D3D12_GPU_DESCRIPTOR_HANDLE dx_get_sampler_for_stage(int s) {
    uint32_t *t = g_dev->tss[s];
    DxRes *tex = res_of(g_dev->tex[s]);
    bool is_game_tex = (tex != nullptr && !tex->is_rt && tex->kind != RES_SURFACE);
    SamplerKey sk{};
    sk.addr_u = static_cast<uint8_t>(t[13] < 6 ? t[13] : 1);
    sk.addr_v = static_cast<uint8_t>(t[14] < 6 ? t[14] : 1);
    sk.addr_w = static_cast<uint8_t>(t[25] < 6 ? t[25] : 1);
    sk.mag = static_cast<uint8_t>(t[16] >= 2 ? 1 : 0);
    sk.min = static_cast<uint8_t>(t[17] >= 2 ? 1 : 0);
    sk.mip = static_cast<uint8_t>(t[18] == 0 ? 0 : (t[18] == 1 ? 1 : 2));
    sk.aniso = (g_sh3_config.dx12_aniso_16x && is_game_tex && sk.min && sk.mag) ? 16u : 1u;
    int8_t lod_q = 0;
    if (is_game_tex && g_dx.mvec_rt_bound && g_dx.bound_rt && g_dx.sc_w > 0u && dx_upscaler_is_scaling_active()) {
        float bias = dx_upscaler_get_mip_lod_bias(g_dx.bound_rt->w, g_dx.sc_w);
        if (bias < -0.01f) {
            int q = static_cast<int>(lroundf(bias * 16.0f));
            lod_q = static_cast<int8_t>(std::clamp(q, -64, 0));
        }
    }
    sk.lod_bias_q = lod_q;
    sk.border_argb = t[15];

    auto it = g_sampler_cache.find(sk);
    uint32_t slot = 0;
    if (it != g_sampler_cache.end()) {
        slot = it->second;
    } else {
        if (g_sampler_next >= 2048u) rt_fatal("DX12 sampler heap full (>2048 unique samplers)");
        slot = g_sampler_next++;
        D3D12_SAMPLER_DESC sd{};
        bool lm = sk.min != 0, lg = sk.mag != 0, lmip = (sk.mip == 2);
        if (sk.aniso > 1u) {
            sd.Filter = D3D12_FILTER_ANISOTROPIC;
            sd.MaxAnisotropy = sk.aniso;
        } else {
            sd.Filter = D3D12_ENCODE_BASIC_FILTER(
                lm ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                lg ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                lmip ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                D3D12_FILTER_REDUCTION_TYPE_STANDARD);
            sd.MaxAnisotropy = 1;
        }
        sd.AddressU = map_addr(sk.addr_u);
        sd.AddressV = map_addr(sk.addr_v);
        sd.AddressW = map_addr(sk.addr_w);
        sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sd.BorderColor[0] = ((sk.border_argb >> 16) & 255u) / 255.0f;
        sd.BorderColor[1] = ((sk.border_argb >> 8) & 255u) / 255.0f;
        sd.BorderColor[2] = (sk.border_argb & 255u) / 255.0f;
        sd.BorderColor[3] = ((sk.border_argb >> 24) & 255u) / 255.0f;
        sd.MipLODBias = static_cast<float>(sk.lod_bias_q) / 16.0f;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = (sk.mip == 0) ? 0.0f : D3D12_FLOAT32_MAX;

        dx_flush_gpu();
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_dx.sampler_heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(slot) * g_dx.sampler_inc;
        g_dx.device->CreateSampler(&sd, cpu);
        g_sampler_cache[sk] = slot;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_dx.sampler_heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * g_dx.sampler_inc;
    return gpu;
}

static const char *kVsOutStruct = R"(
struct VSOut {
    float4 pos : SV_Position;
    float4 vD0 : COLOR0;
    float4 vD1 : COLOR1;
    float4 vT0 : TEXCOORD0;
    float4 vT1 : TEXCOORD1;
    float4 vT2 : TEXCOORD2;
    float4 vT3 : TEXCOORD3;
    float4 vT4 : TEXCOORD4;
    float4 vT5 : TEXCOORD5;
    float4 vT6 : TEXCOORD6;
    float4 vT7 : TEXCOORD7;
    float2 vFog : TEXCOORD8;
};
)";

static const char *kVsOutStructMvec = R"(
struct VSOut {
    float4 pos : SV_Position;
    float4 vD0 : COLOR0;
    float4 vD1 : COLOR1;
    float4 vT0 : TEXCOORD0;
    float4 vT1 : TEXCOORD1;
    float4 vT2 : TEXCOORD2;
    float4 vT3 : TEXCOORD3;
    float4 vT4 : TEXCOORD4;
    float4 vT5 : TEXCOORD5;
    float4 vT6 : TEXCOORD6;
    float4 vT7 : TEXCOORD7;
    float2 vFog : TEXCOORD8;
    float4 vCurClip : TEXCOORD9;
    float4 vPrevClip : TEXCOORD10;
};
)";

static const char *hlsl_input_type_for_vsdt(uint8_t t) {
    if (t == 5) return "uint4";
    if (t == 6 || t == 7) return "int4";
    return "float4";
}

static ComPtr<ID3DBlob> compile_vs(const VsKey &k) {
    auto it = g_vs_cache.find(k);
    if (it != g_vs_cache.end()) return it->second;

    std::string src;
    src.reserve(6144);
    src += kHlslCBAndHelpers;
    src += k.mvec_out ? kVsOutStructMvec : kVsOutStruct;

    src += "struct VSIn {\n";
    if (!k.ffp) {
        const D3d8VShader *v = vs_of(k.vs_handle);
        for (int i = 0; i < 16; i++) {
            if (v && v->in[i].stream >= 0) {
                sp(src, "  %s v%d : TEXCOORD%d;\n", hlsl_input_type_for_vsdt(static_cast<uint8_t>(v->in[i].type)), i, i);
            }
        }
    } else {
        for (int i = 0; i < 16; i++) {
            if (k.present_mask & (1u << i)) {
                sp(src, "  %s a%d : TEXCOORD%d;\n", hlsl_input_type_for_vsdt(k.input_types[i]), i, i);
            }
        }
    }
    if (k.present_mask == 0 && k.ffp) src += "  uint vid : SV_VertexID;\n";
    src += "};\n";

    if (!k.ffp) {
        src += vs_of(k.vs_handle)->hlsl_body;
        if (k.mvec_out) {
            src += vs_of(k.vs_handle)->hlsl_prev_pos_body;
        }
    } else {
        sp(src, "void vs_main(VSIn inp, out float4 oPos, out float4 oD0, out float4 oD1,\n"
                "  out float4 oT0, out float4 oT1, out float4 oT2, out float4 oT3,\n"
                "  out float4 oT4, out float4 oT5, out float4 oT6, out float4 oT7,\n"
                "  out float oFog, out float oPts) {\n"
                "  float4 oT[8]; oPts = 1.0;\n");
        sp(src, "  float4 aPos = %s;\n", (k.present_mask & 1u) ? "float4(inp.a0)" : "float4(0,0,0,1)");
        sp(src, "  float4 aBlend = %s;\n", (k.present_mask & 2u) ? "float4(inp.a1)" : "float4(0,0,0,0)");
        sp(src, "  float3 aNormal = %s;\n", (k.present_mask & 8u) ? "float4(inp.a3).xyz" : "float3(0,0,0)");
        sp(src, "  float4 dif = %s;\n", (k.present_mask & 32u) ? "float4(inp.a5)" : "float4(1,1,1,1)");
        sp(src, "  float4 spe = %s;\n", (k.present_mask & 64u) ? "float4(inp.a6)" : "float4(0,0,0,0)");

        if (k.rhw) {
            sp(src, "  float w = (aPos.w == 0.0) ? 1.0 : (1.0 / aPos.w);\n"
                    "  float2 pxy = aPos.xy%s;\n"
                    "  float3 ndc = float3((pxy.x - uVp.x) / uVp.z * 2.0 - 1.0, 1.0 - (pxy.y - uVp.y) / uVp.w * 2.0, aPos.z);\n"
                    "  oPos = float4(ndc * w, w);\n"
                    "  float3 P = float3(0,0,0); float3 N = float3(0,0,-1);\n"
                    "  oD0 = dif; oD1 = spe; oFog = spe.a;\n",
               k.is_point ? " + float2(0.5, 0.5)" : "");
        } else {
            sp(src, "  float4 pos = float4(aPos.xyz, 1.0);\n");
            if (k.vblend) {
                sp(src, "  float4 wsum = 0; float wl = 1.0;\n");
                for (int i = 0; i < k.vblend; i++) {
                    sp(src, "  wsum += aBlend[%d] * mul(pos, uWorld[%d]); wl -= aBlend[%d];\n", i, i, i);
                }
                sp(src, "  wsum += wl * mul(pos, uWorld[%d]);\n"
                        "  oPos = mul(wsum, uViewProj);\n"
                        "  float3 P = mul(pos, uWV).xyz;\n", k.vblend);
            } else {
                sp(src, "  oPos = mul(pos, uWVP);\n  float3 P = mul(pos, uWV).xyz;\n");
            }
            if (k.normal) {
                sp(src, "  float3 N = float3(dot(aNormal, uNormalM[0].xyz), dot(aNormal, uNormalM[1].xyz), dot(aNormal, uNormalM[2].xyz));\n");
                if (k.normalize) sp(src, "  float nlen = length(N); if (nlen > 1e-6) N /= nlen;\n");
            } else {
                sp(src, "  float3 N = float3(0,0,0);\n");
            }
            if (k.lighting) {
                const char *srcs[3] = {"uMat[%d]", "dif", "spe"};
                char md[32], ma[32], ms[32], me[32];
                snprintf(md, sizeof(md), srcs[(k.colorvertex && k.diffsrc < 3) ? k.diffsrc : 0], 0);
                snprintf(ma, sizeof(ma), srcs[(k.colorvertex && k.ambsrc < 3) ? k.ambsrc : 0], 1);
                snprintf(ms, sizeof(ms), srcs[(k.colorvertex && k.specsrc < 3) ? k.specsrc : 0], 2);
                snprintf(me, sizeof(me), srcs[(k.colorvertex && k.emissrc < 3) ? k.emissrc : 0], 3);
                sp(src, "  float3 V = %s; float3 accA = 0, accD = 0, accS = 0;\n",
                   k.localviewer ? "normalize(-P)" : "float3(0,0,-1)");
                for (int i = 0; i < 8; i++) {
                    if (!k.light[i]) continue;
                    sp(src, "  {\n");
                    if (k.light[i] == 3) {
                        sp(src, "    float3 L = -uLtDir[%d].xyz; float att = 1.0;\n", i);
                    } else {
                        sp(src, "    float3 Lv = uLtPos[%d].xyz - P; float d = length(Lv); float3 L = Lv / max(d, 1e-6);\n", i);
                        sp(src, "    float att = (d > uLtAtt[%d].w) ? 0.0 : 1.0 / max(uLtAtt[%d].x + uLtAtt[%d].y * d + uLtAtt[%d].z * d * d, 1e-6);\n", i, i, i, i);
                        if (k.light[i] == 2) {
                            sp(src, "    float rho = dot(-L, uLtDir[%d].xyz);\n"
                                    "    att *= (rho > uLtSpot[%d].x) ? 1.0 : ((rho <= uLtSpot[%d].y) ? 0.0 : pow(saturate((rho - uLtSpot[%d].y) / max(uLtSpot[%d].x - uLtSpot[%d].y, 1e-6)), uLtSpot[%d].z));\n",
                               i, i, i, i, i, i, i);
                        }
                    }
                    sp(src, "    float nl = max(dot(N, L), 0.0);\n"
                            "    accA += uLtAmbient[%d].rgb * att;\n"
                            "    accD += uLtDiffuse[%d].rgb * nl * att;\n", i, i);
                    if (k.specenable) {
                        sp(src, "    if (nl > 0.0) accS += uLtSpecular[%d].rgb * pow(max(dot(N, normalize(L + V)), 0.0), max(uAmbient.w, 1e-4)) * att;\n", i);
                    }
                    sp(src, "  }\n");
                }
                sp(src, "  oD0 = saturate(float4(%s.rgb + %s.rgb * (uAmbient.rgb + accA) + %s.rgb * accD, %s.a));\n", me, ma, md, md);
                sp(src, "  oD1 = saturate(float4(%s.rgb * accS, %s.a));\n", ms, ms);
            } else {
                sp(src, "  oD0 = dif; oD1 = spe;\n");
            }
            if (k.fogmode == 0) sp(src, "  oFog = spe.a;\n");
            else {
                sp(src, "  float fz = abs(P.z);\n");
                if (k.fogmode == 3) sp(src, "  oFog = saturate((uFogParams.y - fz) / max(uFogParams.y - uFogParams.x, 1e-6));\n");
                else if (k.fogmode == 1) sp(src, "  oFog = exp(-uFogParams.z * fz);\n");
                else sp(src, "  oFog = exp(-(uFogParams.z * fz) * (uFogParams.z * fz));\n");
            }
        }
        for (int s = 0; s < 8; s++) {
            if (!k.colorop[s] && s > 0) {
                sp(src, "  oT[%d] = float4(0,0,0,1);\n", s);
                continue;
            }
            int idx = k.tci[s] & 7;
            if (k.tcgen[s] == 1) sp(src, "  oT[%d] = float4(N, 1.0);\n", s);
            else if (k.tcgen[s] == 2) sp(src, "  oT[%d] = float4(P, 1.0);\n", s);
            else if (k.tcgen[s] == 3) sp(src, "  oT[%d] = float4(reflect(normalize(P), N), 1.0);\n", s);
            else if (k.present_mask & (1u << (7 + idx))) {
                int sz = k.tcsize[idx] ? k.tcsize[idx] : 2;
                if (sz == 1) sp(src, "  oT[%d] = float4(inp.a%d.x, 0.0, 1.0, 0.0);\n", s, 7 + idx);
                else if (sz == 2) sp(src, "  oT[%d] = float4(inp.a%d.xy, 1.0, 0.0);\n", s, 7 + idx);
                else if (sz == 3) sp(src, "  oT[%d] = float4(inp.a%d.xyz, 1.0);\n", s, 7 + idx);
                else sp(src, "  oT[%d] = float4(inp.a%d);\n", s, 7 + idx);
            } else {
                sp(src, "  oT[%d] = float4(0,0,1,0);\n", s);
            }
            if (k.ttff[s] & 7u) {
                sp(src, "  oT[%d] = mul(oT[%d], uTexM[%d]);\n", s, s, s);
                if (k.ttff[s] & 0x80u) {
                    int cc = k.ttff[s] & 7u;
                    sp(src, "  oT[%d] = float4(oT[%d].xy, 0.0, oT[%d].%c);\n", s, s, s, "xyzww"[cc < 5 ? cc : 3]);
                }
            }
        }
        sp(src, "  oT0=oT[0]; oT1=oT[1]; oT2=oT[2]; oT3=oT[3]; oT4=oT[4]; oT5=oT[5]; oT6=oT[6]; oT7=oT[7];\n}\n");
        if (k.mvec_out && !k.rhw) {
            sp(src, "float4 ffp_prev_pos(VSIn inp) {\n");
            sp(src, "  float4 aPos = %s;\n", (k.present_mask & 1u) ? "float4(inp.a0)" : "float4(0,0,0,1)");
            sp(src, "  float4 pos = float4(aPos.xyz, 1.0);\n");
            if (k.vblend) {
                sp(src, "  float4 aBlend = %s;\n", (k.present_mask & 2u) ? "float4(inp.a1)" : "float4(0,0,0,0)");
                sp(src, "  float4 wsum = 0; float wl = 1.0;\n");
                for (int i = 0; i < k.vblend; i++) {
                    sp(src, "  wsum += aBlend[%d] * mul(pos, uPrevWorld[%d]); wl -= aBlend[%d];\n", i, i, i);
                }
                sp(src, "  wsum += wl * mul(pos, uPrevWorld[%d]);\n"
                        "  return mul(wsum, uPrevViewProj);\n}\n", k.vblend);
            } else {
                sp(src, "  return mul(pos, uPrevWVP);\n}\n");
            }
        }
    }

    sp(src, "VSOut main(VSIn inp) {\n"
            "  VSOut o; float4 p; float fog, pts;\n"
            "  vs_main(inp, p, o.vD0, o.vD1, o.vT0, o.vT1, o.vT2, o.vT3, o.vT4, o.vT5, o.vT6, o.vT7, fog, pts);\n"
            "  o.vD0 = saturate(o.vD0); o.vD1 = saturate(o.vD1);\n"
            "  o.vFog = float2(saturate(fog), p.w);\n");
    if (k.mvec_out) {
        sp(src, "  o.vCurClip = p;\n");
        if (!k.ffp) {
            sp(src, "  o.vPrevClip = (uMvParams.x > 0.5) ? vs_prev_pos(inp) : mul(p, uClipToPrevClip);\n");
        } else if (!k.rhw) {
            sp(src, "  o.vPrevClip = (uMvParams.x > 0.5) ? ffp_prev_pos(inp) : mul(p, uClipToPrevClip);\n");
        } else {
            sp(src, "  o.vPrevClip = p;\n");
        }
    }
    sp(src, "  p.xy += (uHalfPix.xy + uJitterNdc.xy) * p.w;\n"
            "  o.pos = p;\n"
            "  return o;\n"
            "}\n");

    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3DCompile(src.data(), src.size(), "d3d8_vs.hlsl", nullptr, nullptr, "main", "vs_5_1",
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &blob, &err);
    if (FAILED(hr)) {
        rt_fatal("HLSL VS compile failed:\n%s\n--- SOURCE ---\n%s",
                 err ? static_cast<const char *>(err->GetBufferPointer()) : "(no log)", src.c_str());
    }
    g_vs_cache[k] = blob;
    g_sh3_config.stats.shader_count = static_cast<uint32_t>(g_vs_cache.size() + g_ps_cache.size());
    return blob;
}

static std::string ffp_arg(int arg, int stage) {
    static const char *kSrc[6] = {"vD0", "cur", "tx", "uTFactor", "vD1", "tmp"};
    int a = arg & 0xF;
    const char *v = (a < 6) ? kSrc[a] : "cur";
    if (a == 1 && stage == 0) v = "vD0";
    std::string t = (arg & 0x20) ? ("(" + std::string(v) + ".aaaa)") : std::string(v);
    if (arg & 0x10) return "(1.0 - " + t + ")";
    return t;
}

static std::string ffp_op(int op, const std::string &a1, const std::string &a2, const std::string &a0) {
    switch (op) {
    case 2: return a1;
    case 3: return a2;
    case 4: return "(" + a1 + " * " + a2 + ")";
    case 5: return "(" + a1 + " * " + a2 + " * 2.0)";
    case 6: return "(" + a1 + " * " + a2 + " * 4.0)";
    case 7: return "(" + a1 + " + " + a2 + ")";
    case 8: return "(" + a1 + " + " + a2 + " - 0.5)";
    case 9: return "((" + a1 + " + " + a2 + " - 0.5) * 2.0)";
    case 10: return "(" + a1 + " - " + a2 + ")";
    case 11: return "(" + a1 + " + " + a2 + " - " + a1 + " * " + a2 + ")";
    case 12: return "lerp(" + a2 + ", " + a1 + ", vD0.a)";
    case 13: return "lerp(" + a2 + ", " + a1 + ", tx.a)";
    case 14: return "lerp(" + a2 + ", " + a1 + ", uTFactor.a)";
    case 15: return "(" + a1 + " + " + a2 + " * (1.0 - tx.a))";
    case 16: return "lerp(" + a2 + ", " + a1 + ", cur.a)";
    case 17: return a1;
    case 18: return "float4((" + a1 + ").rgb + (" + a1 + ").a * (" + a2 + ").rgb, (" + a1 + ").a)";
    case 19: return "float4((" + a1 + ").rgb * (" + a2 + ").rgb, (" + a1 + ").a + (" + a2 + ").a)";
    case 20: return "float4((" + a1 + ").rgb + (1.0 - (" + a1 + ").a) * (" + a2 + ").rgb, (" + a1 + ").a)";
    case 21: return "float4((1.0 - (" + a1 + ").rgb) * (" + a2 + ").rgb, (" + a1 + ").a + (" + a2 + ").a)";
    case 24: return "to4_(saturate(4.0 * dot((" + a1 + ").rgb - 0.5, (" + a2 + ").rgb - 0.5)))";
    case 25: return "(" + a0 + " + " + a1 + " * " + a2 + ")";
    case 26: return "lerp(" + a2 + ", " + a1 + ", " + a0 + ")";
    default: return a1;
    }
}

static ComPtr<ID3DBlob> compile_ps(const PsKey &k) {
    auto it = g_ps_cache.find(k);
    if (it != g_ps_cache.end()) return it->second;

    std::string src;
    src.reserve(4608);
    src += kHlslCBAndHelpers;
    src += R"(
struct PSIn {
    float4 pos : SV_Position;
    float4 vD0 : COLOR0;
    float4 vD1 : COLOR1;
    float4 vT0 : TEXCOORD0;
    float4 vT1 : TEXCOORD1;
    float4 vT2 : TEXCOORD2;
    float4 vT3 : TEXCOORD3;
    float4 vT4 : TEXCOORD4;
    float4 vT5 : TEXCOORD5;
    float4 vT6 : TEXCOORD6;
    float4 vT7 : TEXCOORD7;
    float2 vFog : TEXCOORD8;
)";
    if (k.mvec_out) {
        src += "    float4 vCurClip : TEXCOORD9;\n"
               "    float4 vPrevClip : TEXCOORD10;\n";
    }
    src += R"(};
Texture2D gTex2D[8] : register(t0);
TextureCube gTexCube[8] : register(t8);
SamplerState gSamp0 : register(s0);
SamplerState gSamp1 : register(s1);
SamplerState gSamp2 : register(s2);
SamplerState gSamp3 : register(s3);
SamplerState gSamp4 : register(s4);
SamplerState gSamp5 : register(s5);
SamplerState gSamp6 : register(s6);
SamplerState gSamp7 : register(s7);
)";
    for (int s = 0; s < 8; s++) {
        bool cube = (k.textype[s] == 2);
        bool proj = (k.ttff[s] & 0x80u) != 0;
        if (cube) {
            sp(src, "float4 sample_stage%d(float4 tc) { return gTexCube[%d].Sample(gSamp%d, tc.xyz); }\n", s, s, s);
        } else if (proj) {
            sp(src, "float4 sample_stage%d(float4 tc) { float w = (abs(tc.w) > 1e-6) ? tc.w : 1.0; return gTex2D[%d].Sample(gSamp%d, tc.xy / w); }\n", s, s, s);
        } else {
            sp(src, "float4 sample_stage%d(float4 tc) { return gTex2D[%d].Sample(gSamp%d, tc.xy); }\n", s, s, s);
        }
    }

    if (k.ps_handle) {
        src += ps_of(k.ps_handle)->hlsl_body;
    } else {
        sp(src, "float4 ps_main(PSIn inp) {\n"
                "  float4 vD0 = inp.vD0, vD1 = inp.vD1;\n"
                "  float4 cur = vD0, tmp = 0, tx = float4(1,1,1,1);\n");
        for (int s = 0; s < 8 && k.colorop[s]; s++) {
            if (k.textype[s]) sp(src, "  tx = sample_stage%d(inp.vT%d);\n", s, s);
            else sp(src, "  tx = float4(1,1,1,1);\n");
            std::string a1 = ffp_arg(k.ca[s][0], s), a2 = ffp_arg(k.ca[s][1], s), a0 = ffp_arg(k.ca[s][2], s);
            std::string aa1 = ffp_arg(k.aa[s][0], s), aa2 = ffp_arg(k.aa[s][1], s), aa0 = ffp_arg(k.aa[s][2], s);
            std::string cc = ffp_op(k.colorop[s], a1, a2, a0);
            std::string aa = (k.alphaop[s] && k.alphaop[s] != 1) ? ffp_op(k.alphaop[s], aa1, aa2, aa0) : (s ? "cur" : "vD0");
            sp(src, "  %s = saturate(float4((%s).rgb, (%s).a));\n", (k.result[s] == 5) ? "tmp" : "cur", cc.c_str(), aa.c_str());
        }
        if (k.specenable) sp(src, "  cur.rgb = saturate(cur.rgb + vD1.rgb);\n");
        sp(src, "  return cur;\n}\n");
    }

    if (k.mvec_out) {
        sp(src, "struct PSOut { float4 color : SV_Target0; float2 mvec : SV_Target1; };\n"
                "PSOut main(PSIn inp) {\n  float4 col = saturate(ps_main(inp));\n");
    } else {
        sp(src, "float4 main(PSIn inp) : SV_Target {\n  float4 col = saturate(ps_main(inp));\n");
    }
    if (k.fogenable) {
        if (k.fogtable == 3) sp(src, "  float fz = inp.vFog.y; float ff = saturate((uFogParams.y - fz) / max(uFogParams.y - uFogParams.x, 1e-6));\n");
        else if (k.fogtable == 1) sp(src, "  float ff = exp(-uFogParams.z * inp.vFog.y);\n");
        else if (k.fogtable == 2) sp(src, "  float ff = exp(-(uFogParams.z * inp.vFog.y) * (uFogParams.z * inp.vFog.y));\n");
        else sp(src, "  float ff = inp.vFog.x;\n");
        sp(src, "  col.rgb = lerp(uFogColor.rgb, col.rgb, saturate(ff));\n");
    }
    if (k.alphatest && k.alphafunc != 8) {
        static const char *kCmp[9] = {"", "false", "<", "==", "<=", ">", "!=", ">=", "true"};
        if (k.alphafunc == 1) sp(src, "  discard;\n");
        else if (k.alphafunc >= 2 && k.alphafunc <= 7) {
            sp(src, "  if (!(round(col.a * 255.0) %s uHalfPix.z)) discard;\n", kCmp[k.alphafunc]);
        }
    }
    if (k.mvec_out) {
        if (k.mvec_alpha_clip) {
            sp(src, "  if (col.a < 0.05) discard;\n");
        }
        sp(src, "  PSOut o;\n"
                "  o.color = col;\n"
                "  float2 mv = float2(0.0, 0.0);\n"
                "  if (inp.vCurClip.w > 1e-4 && inp.vPrevClip.w > 1e-4) {\n"
                "    float2 curUV  = (inp.vCurClip.xy  / inp.vCurClip.w)  * float2(0.5, -0.5) + 0.5;\n"
                "    float2 prevUV = (inp.vPrevClip.xy / inp.vPrevClip.w) * float2(0.5, -0.5) + 0.5;\n"
                "    float2 lim = max(uJitterNdc.zw * 2.0, float2(64.0, 64.0));\n"
                "    mv = clamp((prevUV - curUV) * uJitterNdc.zw, -lim, lim);\n"
                "  }\n"
                "  o.mvec = mv;\n"
                "  return o;\n}\n");
    } else {
        sp(src, "  return col;\n}\n");
    }

    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3DCompile(src.data(), src.size(), "d3d8_ps.hlsl", nullptr, nullptr, "main", "ps_5_1",
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &blob, &err);
    if (FAILED(hr)) {
        rt_fatal("HLSL PS compile failed:\n%s\n--- SOURCE ---\n%s",
                 err ? static_cast<const char *>(err->GetBufferPointer()) : "(no log)", src.c_str());
    }
    g_ps_cache[k] = blob;
    g_sh3_config.stats.shader_count = static_cast<uint32_t>(g_vs_cache.size() + g_ps_cache.size());
    return blob;
}

static D3D12_BLEND map_blend(uint32_t b) {
    switch (b) {
    case 1: return D3D12_BLEND_ZERO;
    case 2: return D3D12_BLEND_ONE;
    case 3: return D3D12_BLEND_SRC_COLOR;
    case 4: return D3D12_BLEND_INV_SRC_COLOR;
    case 5: return D3D12_BLEND_SRC_ALPHA;
    case 6: return D3D12_BLEND_INV_SRC_ALPHA;
    case 7: return D3D12_BLEND_DEST_ALPHA;
    case 8: return D3D12_BLEND_INV_DEST_ALPHA;
    case 9: return D3D12_BLEND_DEST_COLOR;
    case 10: return D3D12_BLEND_INV_DEST_COLOR;
    case 11: return D3D12_BLEND_SRC_ALPHA_SAT;
    default: return D3D12_BLEND_ONE;
    }
}
static D3D12_BLEND map_blend_alpha(uint32_t b) {
    switch (b) {
    case 1: return D3D12_BLEND_ZERO;
    case 2: return D3D12_BLEND_ONE;
    case 3: return D3D12_BLEND_SRC_ALPHA;
    case 4: return D3D12_BLEND_INV_SRC_ALPHA;
    case 5: return D3D12_BLEND_SRC_ALPHA;
    case 6: return D3D12_BLEND_INV_SRC_ALPHA;
    case 7: return D3D12_BLEND_DEST_ALPHA;
    case 8: return D3D12_BLEND_INV_DEST_ALPHA;
    case 9: return D3D12_BLEND_DEST_ALPHA;
    case 10: return D3D12_BLEND_INV_DEST_ALPHA;
    case 11: return D3D12_BLEND_SRC_ALPHA_SAT;
    default: return D3D12_BLEND_ONE;
    }
}
static D3D12_BLEND_OP map_blend_op(uint32_t op) {
    switch (op) {
    case 2: return D3D12_BLEND_OP_SUBTRACT;
    case 3: return D3D12_BLEND_OP_REV_SUBTRACT;
    case 4: return D3D12_BLEND_OP_MIN;
    case 5: return D3D12_BLEND_OP_MAX;
    default: return D3D12_BLEND_OP_ADD;
    }
}
static D3D12_COMPARISON_FUNC map_cmp(uint32_t c) {
    return (c >= 1 && c <= 8) ? static_cast<D3D12_COMPARISON_FUNC>(c) : D3D12_COMPARISON_FUNC_ALWAYS;
}
static D3D12_STENCIL_OP map_stencil(uint32_t o) {
    return (o >= 1 && o <= 8) ? static_cast<D3D12_STENCIL_OP>(o) : D3D12_STENCIL_OP_KEEP;
}

static void mat_mul(float *r, const float *a, const float *b) {
    float t[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            t[i * 4 + j] = a[i * 4 + 0] * b[0 + j] + a[i * 4 + 1] * b[4 + j] +
                           a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    memcpy(r, t, 64);
}

static void normal_matrix_rows(float out[3][4], const float *m) {
    float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    float det = a * A + b * B + c * C;
    if (fabsf(det) < 1e-12f) det = 1.0f;
    float inv[9] = {
        A / det, -(b * i - c * h) / det, (b * f - c * e) / det,
        B / det, (a * i - c * g) / det, -(a * f - c * d) / det,
        C / det, -(a * h - b * g) / det, (a * e - b * d) / det
    };
    for (int r = 0; r < 3; r++) {
        out[r][0] = inv[r * 3 + 0];
        out[r][1] = inv[r * 3 + 1];
        out[r][2] = inv[r * 3 + 2];
        out[r][3] = 0.0f;
    }
}

static void color4_argb(float o[4], uint32_t c) {
    o[0] = ((c >> 16) & 255u) / 255.0f;
    o[1] = ((c >> 8) & 255u) / 255.0f;
    o[2] = (c & 255u) / 255.0f;
    o[3] = ((c >> 24) & 255u) / 255.0f;
}

static float rsf(uint32_t idx) { float f; memcpy(&f, &g_dev->rs[idx], 4); return f; }

static void mat_ident(float out[16]) {
    memset(out, 0, 64);
    out[0] = out[5] = out[10] = out[15] = 1.0f;
}

static void mat_mul_d(double out[16], const double a[16], const double b[16]) {
    double t[16];
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            t[i * 4 + j] = a[i * 4 + 0] * b[0 + j] + a[i * 4 + 1] * b[4 + j] +
                           a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
        }
    }
    memcpy(out, t, sizeof(t));
}

static bool mat_inv_d(double inv[16], const double m[16]) {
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
    double det = m[0] * r[0] + m[1] * r[4] + m[2] * r[8] + m[3] * r[12];
    if (!std::isfinite(det) || fabs(det) < 1e-18) return false;
    double id = 1.0 / det;
    for (int i = 0; i < 16; i++) inv[i] = r[i] * id;
    return true;
}

static float halton_seq(uint32_t index, uint32_t base) {
    float f = 1.0f, r = 0.0f;
    uint32_t i = index;
    while (i > 0u) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}

static bool valid_proj_mat(const float m[16]) {
    for (int i = 0; i < 16; i++) if (!std::isfinite(m[i])) return false;
    return fabsf(m[0]) > 1e-4f && fabsf(m[5]) > 1e-4f && fabsf(m[11]) > 0.5f && fabsf(m[15]) < 0.5f;
}

static bool valid_view_mat(const float m[16]) {
    for (int i = 0; i < 16; i++) if (!std::isfinite(m[i])) return false;
    float r0 = m[0] * m[0] + m[4] * m[4] + m[8] * m[8];
    float r1 = m[1] * m[1] + m[5] * m[5] + m[9] * m[9];
    float r2 = m[2] * m[2] + m[6] * m[6] + m[10] * m[10];
    return fabsf(m[15] - 1.0f) < 0.05f && r0 > 0.25f && r1 > 0.25f && r2 > 0.25f;
}

struct DrawMotionEntry {
    uint64_t base_key = 0;
    uint8_t is_ffp = 0;
    uint8_t vblend = 0;
    uint8_t matched = 0;
    float wvp[16] = {};
    float vp[16] = {};
    float world[4][16] = {};
    float vsc[96][4] = {};
};

static std::vector<DrawMotionEntry> g_mv_prev_pool;
static std::vector<DrawMotionEntry> g_mv_cur_pool;
static std::unordered_map<uint64_t, std::vector<uint32_t>> g_mv_prev_buckets;

static uint32_t current_ui_transition_mask(void) {
    uint32_t m = 0u;
    if (modern_title_active()) m |= 1u;
    if (modern_options_active()) m |= 2u;
    if (modern_saveload_active()) m |= 4u;
    if (modern_inventory_active()) m |= 8u;
    if (modern_pause_menu_active()) m |= 16u;
    if (modern_boot_splash_active()) m |= 32u;
    if (classic_options_overlay_active()) m |= 512u;
    if (g_xbox_mem_offset) {
        if (MEM8(0x00BCC634u) != 0u) m |= 64u;
        if (MEM32(0x00BCC658u) != 0u) m |= 128u;
        if ((MEM32(0x070E66A0u) & ((1u << 2) | (1u << 6))) != 0u) m |= 256u;
        if (MEM8(0x00BCC218u) != 0u) m |= 1024u;
    }
    return m;
}

static bool current_fade_is_opaque(void) {
    if (!g_xbox_mem_offset) return false;
    uint8_t ftype = MEM8(0x00897E38u);
    float fcurt = MEMF(0x00897E2Cu);
    return std::isfinite(fcurt) && fcurt >= 0.96f && ftype >= 2u && ftype <= 13u;
}

bool dx_is_scene_3d_eligible(void) {
    if (!g_xbox_mem_offset) return false;
    if (modern_title_active() || modern_options_active() ||
        modern_saveload_active() || modern_inventory_active() ||
        modern_boot_splash_active() || classic_options_overlay_active()) {
        return false;
    }
    if (MEM32(0x00BCC660u) != 5u) return false;
    if (MEM32(0x00BCC658u) != 0u) return false;
    if ((MEM32(0x070E66A0u) & ((1u << 2) | (1u << 6))) != 0u) return false;
    if (current_fade_is_opaque()) return false;
    return true;
}

bool dx_mvec_pass_enabled(void) {
    return (g_sh3_config.dx12_mvec_enable || g_sh3_config.dx12_force_jitter ||
            g_sh3_config.dx12_mvec_debug > 0 || dx_upscaler_wants_mvec() || dx_rt_is_active());
}

bool dx_jitter_enabled(void) {
    return dx_is_scene_3d_eligible() && (g_sh3_config.dx12_force_jitter || dx_upscaler_wants_jitter());
}

void dx_temporal_reset_history(void) {
    g_mv_prev_pool.clear();
    g_mv_cur_pool.clear();
    g_mv_prev_buckets.clear();
    auto &ts = g_dx.temporal;
    ts.prev_cam_valid = false;
    ts.cur_cam_valid = false;
    ts.camera_cut = true;
    ts.cur_cam_serial = 0;
    mat_ident(ts.cur_view);
    mat_ident(ts.cur_proj);
    mat_ident(ts.cur_vp);
    mat_ident(ts.prev_view);
    mat_ident(ts.prev_proj);
    mat_ident(ts.prev_vp);
    mat_ident(ts.clip_to_prev_clip);
    ts.jitter_px_x = 0.0f;
    ts.jitter_px_y = 0.0f;
    ts.jitter_ndc_x = 0.0f;
    ts.jitter_ndc_y = 0.0f;
    ts.frame_mv_draws = 0;
    ts.frame_mv_matched = 0;
    ts.frame_mv_fallback = 0;
    ts.prev_room_id = 0xFFFFFFFFu;
    ts.prev_stage_id = 0xFFu;
    ts.prev_game_state = 0xFFFFFFFFu;
    ts.prev_ui_mask = 0xFFFFFFFFu;
    ts.prev_cam_type = 0xFFFFFFFFu;
    ts.prev_cam_cfg = -1;
    ts.prev_fade_opaque = false;
    dx_rt_invalidate_history();
}

void dx_temporal_update_camera_if_needed(uint32_t rt_w, uint32_t rt_h) {
    auto &ts = g_dx.temporal;
    if (ts.cur_cam_serial == g_dx.frame_serial) return;
    ts.cur_cam_serial = g_dx.frame_serial;
    ts.frame_mv_draws = 0;
    ts.frame_mv_matched = 0;
    ts.frame_mv_fallback = 0;

    uint32_t cur_room = g_xbox_mem_offset ? MEM32(0x00897E48u) : 0u;
    uint8_t cur_stage = g_xbox_mem_offset ? MEM8(0x070E66D9u) : 0u;
    uint32_t cur_state = g_xbox_mem_offset ? MEM32(0x00BCC660u) : 0u;
    uint32_t cur_ui = current_ui_transition_mask();
    uint32_t cur_cam_type = g_xbox_mem_offset ? MEM32(0x0712C750u) : 0u;
    int cur_cam_cfg = g_sh3_config.camera_mode;
    bool cur_fade_op = current_fade_is_opaque();
    bool state_cut = (cur_room != ts.prev_room_id) ||
                     (cur_stage != ts.prev_stage_id) ||
                     (cur_state != ts.prev_game_state) ||
                     (cur_ui != ts.prev_ui_mask) ||
                     (cur_cam_type != ts.prev_cam_type) ||
                     (cur_cam_cfg != ts.prev_cam_cfg) ||
                     (ts.prev_fade_opaque && !cur_fade_op);
    ts.prev_room_id = cur_room;
    ts.prev_stage_id = cur_stage;
    ts.prev_game_state = cur_state;
    ts.prev_ui_mask = cur_ui;
    ts.prev_cam_type = cur_cam_type;
    ts.prev_cam_cfg = cur_cam_cfg;
    ts.prev_fade_opaque = cur_fade_op;

    float cur_v[16], cur_p[16];
    bool ok_v = false, ok_p = false;
    if (g_xbox_mem_offset) {
        memcpy(cur_p, GPTR(0x0072C360u), 64);
        ok_p = valid_proj_mat(cur_p);
        memcpy(cur_v, GPTR(0x0072C3E0u), 64);
        ok_v = valid_view_mat(cur_v);
        if (!ok_v) {
            memcpy(cur_v, GPTR(0x0072C3A0u), 64);
            ok_v = valid_view_mat(cur_v);
        }
    }
    if (!ok_p && g_dev) {
        memcpy(cur_p, g_dev->proj, 64);
        ok_p = valid_proj_mat(cur_p);
    }
    if (!ok_v && g_dev) {
        memcpy(cur_v, g_dev->view, 64);
        ok_v = valid_view_mat(cur_v);
    }

    ts.cur_cam_valid = (ok_v && ok_p);
    if (ts.cur_cam_valid) {
        memcpy(ts.cur_view, cur_v, 64);
        memcpy(ts.cur_proj, cur_p, 64);
        double vd[16], pd[16], vpd[16];
        for (int i = 0; i < 16; i++) { vd[i] = cur_v[i]; pd[i] = cur_p[i]; }
        mat_mul_d(vpd, vd, pd);
        for (int i = 0; i < 16; i++) ts.cur_vp[i] = static_cast<float>(vpd[i]);

        float fy = fabsf(cur_p[5]);
        ts.cam_fov_y = (fy > 1e-4f) ? (2.0f * atanf(1.0f / fy)) : 0.785398f;
        float p10 = cur_p[10], p14 = cur_p[14];
        if (fabsf(p10) > 1e-4f && fabsf(p10 - 1.0f) > 1e-6f) {
            float zn = -p14 / p10;
            float zf = p10 * zn / (p10 - 1.0f);
            if (zn > 0.01f && zf > zn) { ts.cam_near = zn; ts.cam_far = zf; }
        }

        bool cut = !ts.prev_cam_valid || state_cut;
        if (!cut) {
            auto cam_pos = [](const float v[16], float o[3]) {
                o[0] = -(v[12] * v[0] + v[13] * v[1] + v[14] * v[2]);
                o[1] = -(v[12] * v[4] + v[13] * v[5] + v[14] * v[6]);
                o[2] = -(v[12] * v[8] + v[13] * v[9] + v[14] * v[10]);
            };
            float cp[3], pp[3];
            cam_pos(ts.cur_view, cp);
            cam_pos(ts.prev_view, pp);
            float dx = cp[0] - pp[0], dy = cp[1] - pp[1], dz = cp[2] - pp[2];
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            float cf[3] = {ts.cur_view[2], ts.cur_view[6], ts.cur_view[10]};
            float pf[3] = {ts.prev_view[2], ts.prev_view[6], ts.prev_view[10]};
            float cl = sqrtf(cf[0]*cf[0] + cf[1]*cf[1] + cf[2]*cf[2]);
            float pl = sqrtf(pf[0]*pf[0] + pf[1]*pf[1] + pf[2]*pf[2]);
            float fdot = (cl > 1e-5f && pl > 1e-5f)
                       ? ((cf[0]*pf[0] + cf[1]*pf[1] + cf[2]*pf[2]) / (cl * pl))
                       : 1.0f;
            float fov_diff = fabsf(ts.cur_proj[5] - ts.prev_proj[5]) / std::max(fabsf(ts.prev_proj[5]), 1e-4f);
            if (dist > 140.0f || fdot < 0.90f || fov_diff > 0.08f) cut = true;
        }
        ts.camera_cut = cut;

        if (cut) {
            mat_ident(ts.clip_to_prev_clip);
            g_mv_prev_pool.clear();
            g_mv_prev_buckets.clear();
            dx_rt_invalidate_history();
        } else {
            double pvd[16], ppd[16], pvpd[16], inv_cur[16], c2p[16];
            for (int i = 0; i < 16; i++) { pvd[i] = ts.prev_view[i]; ppd[i] = ts.prev_proj[i]; }
            mat_mul_d(pvpd, pvd, ppd);
            if (mat_inv_d(inv_cur, vpd)) {
                mat_mul_d(c2p, inv_cur, pvpd);
                for (int i = 0; i < 16; i++) ts.clip_to_prev_clip[i] = static_cast<float>(c2p[i]);
            } else {
                mat_ident(ts.clip_to_prev_clip);
            }
        }
    } else {
        ts.camera_cut = true;
        mat_ident(ts.clip_to_prev_clip);
        g_mv_prev_pool.clear();
        g_mv_prev_buckets.clear();
        dx_rt_invalidate_history();
    }

    uint32_t phase = dx_upscaler_is_scaling_active()
        ? dx_upscaler_get_jitter_phase_count(rt_w, g_dx.sc_w)
        : static_cast<uint32_t>(std::clamp(g_sh3_config.dx12_jitter_phase, 8, 64));
    ts.jitter_phase = phase;
    if (dx_jitter_enabled() && rt_w > 0 && rt_h > 0) {
        uint32_t sample_idx = (ts.jitter_index % phase) + 1u;
        ts.jitter_px_x = halton_seq(sample_idx, 2u) - 0.5f;
        ts.jitter_px_y = halton_seq(sample_idx, 3u) - 0.5f;
        ts.jitter_ndc_x =  2.0f * ts.jitter_px_x / static_cast<float>(rt_w);
        ts.jitter_ndc_y = -2.0f * ts.jitter_px_y / static_cast<float>(rt_h);
    } else {
        ts.jitter_px_x = 0.0f;
        ts.jitter_px_y = 0.0f;
        ts.jitter_ndc_x = 0.0f;
        ts.jitter_ndc_y = 0.0f;
    }
}

void dx_temporal_end_frame(void) {
    auto &ts = g_dx.temporal;
    bool eligible = dx_is_scene_3d_eligible();
    bool wrote_mv = eligible && (g_dx.mvec_written_serial == g_dx.frame_serial) && (ts.frame_mv_draws >= 3u);
    g_dx.mvec_has_frame_data = wrote_mv;

    auto &st = g_sh3_config.stats;
    st.mvec_w = g_dx.mvec_rt_w;
    st.mvec_h = g_dx.mvec_rt_h;
    st.mvec_active = dx_mvec_pass_enabled() && wrote_mv;
    st.jitter_active = dx_jitter_enabled() && wrote_mv;
    st.mvec_draws_total = ts.frame_mv_draws;
    st.mvec_draws_matched = ts.frame_mv_matched;
    st.mvec_draws_fallback = ts.frame_mv_fallback;
    st.jitter_index = ts.jitter_index;
    st.jitter_phase = ts.jitter_phase;
    st.jitter_px_x = ts.jitter_px_x;
    st.jitter_px_y = ts.jitter_px_y;
    st.camera_cut = ts.camera_cut;

    if (wrote_mv && ts.cur_cam_valid) {
        memcpy(ts.prev_view, ts.cur_view, 64);
        memcpy(ts.prev_proj, ts.cur_proj, 64);
        memcpy(ts.prev_vp, ts.cur_vp, 64);
        ts.prev_cam_valid = true;

        g_mv_prev_pool.swap(g_mv_cur_pool);
        g_mv_cur_pool.clear();
        g_mv_prev_buckets.clear();
        for (uint32_t i = 0; i < static_cast<uint32_t>(g_mv_prev_pool.size()); i++) {
            g_mv_prev_pool[i].matched = 0;
            g_mv_prev_buckets[g_mv_prev_pool[i].base_key].push_back(i);
        }
        if (dx_jitter_enabled()) {
            ts.jitter_index++;
        }
    } else {
        ts.prev_cam_valid = false;
        ts.camera_cut = true;
        g_mv_prev_pool.clear();
        g_mv_cur_pool.clear();
        g_mv_prev_buckets.clear();
        dx_rt_invalidate_history();
    }
    ts.frame_mv_draws = 0;
    ts.frame_mv_matched = 0;
    ts.frame_mv_fallback = 0;
}

static uint64_t hash_draw_motion_key(const DrawMotionInfo &info, uint32_t vs_handle, uint32_t tex0, uint8_t is_ffp) {
    uint32_t words[8] = {
        info.vb0_key, info.ib_key, vs_handle, info.start_v_or_i,
        info.base_vertex, info.prim_count, tex0, static_cast<uint32_t>(is_ffp)
    };
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = reinterpret_cast<const uint8_t *>(words);
    for (size_t i = 0; i < sizeof(words); i++) h = (h ^ p[i]) * 1099511628211ULL;
    return h ? h : 1ULL;
}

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
    D3D12_GPU_VIRTUAL_ADDRESS *out_cbv_va) {

    uint32_t *rs = g_dev->rs;
    D3d8VShader *v = (vs_handle >= VS_BASE) ? vs_of(vs_handle) : nullptr;
    D3d8PShader *p = ps_of(g_dev->ps);

    uint8_t zwrite_flag = static_cast<uint8_t>((rs[14] && dsv_fmt != DXGI_FORMAT_UNKNOWN) ? 1 : 0);
    uint8_t blend_flag = static_cast<uint8_t>(rs[27] ? 1 : 0);
    uint8_t color_mask_val = static_cast<uint8_t>(rs[168] & 0xFu);
    uint32_t sb = rs[19], db = rs[20];
    if (sb == 12) { sb = 5; db = 6; }
    else if (sb == 13) { sb = 6; db = 5; }
    bool alphatest_on = (rs[15] != 0u && rs[25] != 8u);
    bool zenable_on = (rs[7] != 0u && dsv_fmt != DXGI_FORMAT_UNKNOWN);
    bool is_skinned_alpha_hair = (v != nullptr && v->has_func) && zenable_on &&
                                 (blend_flag != 0u) && (zwrite_flag == 0u) && (sb == 5u) && (db == 6u);
    bool write_mvec = mvec_bound && !rhw && (color_mask_val != 0u) &&
                      (zwrite_flag != 0u || blend_flag == 0u || alphatest_on || is_skinned_alpha_hair);

    VsKey vk{};
    PsKey pk{};
    vk.ffp = (!v || !v->has_func) ? 1 : 0;
    vk.mvec_out = write_mvec ? 1 : 0;
    vk.vs_handle = vk.ffp ? 0u : vs_handle;
    pk.ps_handle = p ? g_dev->ps : 0u;
    pk.mvec_out = write_mvec ? 1 : 0;
    pk.mvec_alpha_clip = (write_mvec && blend_flag != 0u && zwrite_flag == 0u && !alphatest_on) ? 1u : 0u;

    for (int i = 0; i < 16; i++) {
        if (present[i]) vk.present_mask |= static_cast<uint16_t>(1u << i);
    }
    for (uint32_t i = 0; i < num_elems; i++) {
        uint32_t sem = elems[i].SemanticIndex;
        if (sem < 16) {
            if (elems[i].Format == DXGI_FORMAT_R8G8B8A8_UINT) vk.input_types[sem] = 5;
            else if (elems[i].Format == DXGI_FORMAT_R16G16_SINT) vk.input_types[sem] = 6;
            else if (elems[i].Format == DXGI_FORMAT_R16G16B16A16_SINT) vk.input_types[sem] = 7;
        }
    }

    if (vk.ffp) {
        vk.rhw = static_cast<uint8_t>(rhw);
        vk.is_point = static_cast<uint8_t>((rhw && topo_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT) ? 1 : 0);
        vk.normal = static_cast<uint8_t>(present[3] ? 1 : 0);
        vk.diffuse = static_cast<uint8_t>(present[5] ? 1 : 0);
        vk.specular = static_cast<uint8_t>(present[6] ? 1 : 0);
        vk.lighting = static_cast<uint8_t>((!rhw && rs[137]) ? 1 : 0);
        vk.normalize = static_cast<uint8_t>(rs[143] ? 1 : 0);
        vk.localviewer = static_cast<uint8_t>(rs[142] ? 1 : 0);
        vk.colorvertex = static_cast<uint8_t>(rs[141] ? 1 : 0);
        vk.diffsrc = static_cast<uint8_t>(rs[145]);
        vk.specsrc = static_cast<uint8_t>(rs[146]);
        vk.ambsrc = static_cast<uint8_t>(rs[147]);
        vk.emissrc = static_cast<uint8_t>(rs[148]);
        vk.vblend = static_cast<uint8_t>((rs[151] <= 3 && present[1]) ? rs[151] : 0);
        if (vk.lighting) {
            for (int i = 0; i < 8; i++) vk.light[i] = static_cast<uint8_t>(g_dev->light_on[i] ? g_dev->light[i].type : 0);
        }
        vk.specenable = static_cast<uint8_t>(rs[29] ? 1 : 0);
        vk.fogmode = static_cast<uint8_t>((rs[28] && !rs[35]) ? rs[140] : 0);
        if (vs_handle < VS_BASE) {
            int ntex = static_cast<int>((vs_handle >> 8) & 0xFu);
            static const uint8_t kSz[4] = {2, 3, 4, 1};
            for (int t = 0; t < 8; t++) vk.tcsize[t] = (t < ntex) ? kSz[(vs_handle >> (16 + 2 * t)) & 3u] : 0;
        } else {
            for (int t = 0; t < 8; t++) vk.tcsize[t] = present[7 + t] ? 4 : 0;
        }
    }

    for (int s = 0; s < 8; s++) {
        uint32_t *t = g_dev->tss[s];
        DxRes *tex = res_of(g_dev->tex[s]);
        pk.textype[s] = tex ? static_cast<uint8_t>(tex->kind == RES_CUBE ? 2 : 1) : 0;
        uint8_t ttff = static_cast<uint8_t>((t[24] & 7u) | ((t[24] & 256u) ? 0x80u : 0u));
        pk.ttff[s] = ttff;
        vk.ttff[s] = ttff;
        if (vk.ffp) {
            vk.tci[s] = static_cast<uint8_t>(t[11] & 0xFFu);
            vk.tcgen[s] = static_cast<uint8_t>((t[11] >> 16) & 0xFFu);
        }
        if (pk.ps_handle) continue;
        if (t[1] == 1 || (s > 0 && !pk.colorop[s - 1])) break;
        pk.colorop[s] = static_cast<uint8_t>(t[1]);
        vk.colorop[s] = static_cast<uint8_t>(t[1]);
        pk.ca[s][0] = static_cast<uint8_t>(t[2]);
        pk.ca[s][1] = static_cast<uint8_t>(t[3]);
        pk.ca[s][2] = static_cast<uint8_t>(t[26]);
        pk.alphaop[s] = static_cast<uint8_t>(t[4]);
        pk.aa[s][0] = static_cast<uint8_t>(t[5]);
        pk.aa[s][1] = static_cast<uint8_t>(t[6]);
        pk.aa[s][2] = static_cast<uint8_t>(t[27]);
        pk.result[s] = static_cast<uint8_t>(t[28]);
    }
    if (pk.ps_handle) {
        for (int s = 0; s < 4; s++) vk.colorop[s] = 1;
    } else {
        pk.specenable = static_cast<uint8_t>(rs[29] ? 1 : 0);
    }
    pk.alphatest = static_cast<uint8_t>(rs[15] ? 1 : 0);
    pk.alphafunc = static_cast<uint8_t>(rs[25]);
    pk.fogenable = (!g_dx.in_portrait_render && rs[28]) ? 1 : 0;
    pk.fogtable = (!g_dx.in_portrait_render && rs[28]) ? static_cast<uint8_t>(rs[35]) : 0;
    if (g_dx.in_portrait_render) {
        uint8_t t0_type = pk.textype[0];
        uint8_t t0_ttff = pk.ttff[0];
        pk = PsKey{};
        pk.ps_handle = 0;
        pk.textype[0] = t0_type;
        pk.ttff[0] = t0_ttff;
        pk.colorop[0] = t0_type ? 4u : 2u;
        pk.ca[0][0] = t0_type ? 2u : 0u;
        pk.ca[0][1] = 0u;
        pk.alphaop[0] = 2u;
        pk.aa[0][0] = t0_type ? 2u : 0u;
        pk.alphatest = static_cast<uint8_t>(rs[15] ? 1 : 0);
        pk.alphafunc = static_cast<uint8_t>(rs[25]);
        pk.fogenable = 0;
        pk.fogtable = 0;
        pk.specenable = 0;
        vk.colorop[0] = pk.colorop[0];
        for (int s = 1; s < 4; s++) vk.colorop[s] = 1;
    }

    ComPtr<ID3DBlob> vs_blob = compile_vs(vk);
    ComPtr<ID3DBlob> ps_blob = compile_ps(pk);

    PsoKey psok{};
    psok.vs_hash = BytesHash{}(vk);
    psok.ps_hash = BytesHash{}(pk);
    uint32_t lh = 2166136261u;
    for (uint32_t i = 0; i < num_elems; i++) {
        lh = (lh ^ elems[i].SemanticIndex) * 16777619u;
        lh = (lh ^ static_cast<uint32_t>(elems[i].Format)) * 16777619u;
        lh = (lh ^ elems[i].InputSlot) * 16777619u;
        lh = (lh ^ elems[i].AlignedByteOffset) * 16777619u;
    }
    psok.layout_hash = lh;
    psok.topo = static_cast<uint8_t>(topo_type);
    psok.cull = static_cast<uint8_t>(rs[22]);
    psok.fill = static_cast<uint8_t>(g_sh3_config.wireframe ? 2 : rs[8]);
    psok.depth_clip = rhw ? 0 : 1;
    psok.zbias = static_cast<int8_t>(rs[47] & 0x1Fu);
    psok.zenable = static_cast<uint8_t>((rs[7] && dsv_fmt != DXGI_FORMAT_UNKNOWN) ? 1 : 0);
    psok.zwrite = static_cast<uint8_t>((rs[14] && dsv_fmt != DXGI_FORMAT_UNKNOWN) ? 1 : 0);
    psok.zfunc = static_cast<uint8_t>(rs[23]);
    psok.stencil_en = static_cast<uint8_t>((rs[52] && dsv_fmt != DXGI_FORMAT_UNKNOWN) ? 1 : 0);
    psok.stencil_func = static_cast<uint8_t>(rs[56]);
    psok.stencil_fail = static_cast<uint8_t>(rs[53]);
    psok.stencil_zfail = static_cast<uint8_t>(rs[54]);
    psok.stencil_pass = static_cast<uint8_t>(rs[55]);
    psok.stencil_rmask = static_cast<uint8_t>(rs[58] & 0xFFu);
    psok.stencil_wmask = static_cast<uint8_t>(rs[59] & 0xFFu);
    psok.blend_en = static_cast<uint8_t>(rs[27] ? 1 : 0);
    psok.src_blend = static_cast<uint8_t>(sb);
    psok.dst_blend = static_cast<uint8_t>(db);
    psok.blend_op = static_cast<uint8_t>(rs[171]);
    psok.color_mask = color_mask_val;
    psok.rtv_fmt = static_cast<uint8_t>(rtv_fmt);
    psok.dsv_fmt = static_cast<uint8_t>(dsv_fmt);
    psok.mvec_bound = mvec_bound ? 1 : 0;
    psok.mvec_write = write_mvec ? 1 : 0;
    psok.sample_count = static_cast<uint8_t>(dx_aa_bound_sample_count());
    psok.alpha_to_cov = (psok.sample_count > 1u && alphatest_on && blend_flag == 0u) ? 1u : 0u;

    ID3D12PipelineState *pso_ptr = nullptr;
    auto pit = g_pso_cache.find(psok);
    if (pit != g_pso_cache.end()) {
        pso_ptr = pit->second.Get();
    } else {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = g_dx.game_rs.Get();
        d.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
        d.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
        d.InputLayout = {elems, num_elems};
        d.PrimitiveTopologyType = topo_type;
        d.NumRenderTargets = psok.mvec_bound ? 2u : 1u;
        d.RTVFormats[0] = rtv_fmt;
        if (psok.mvec_bound) d.RTVFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
        d.DSVFormat = dsv_fmt;
        d.SampleDesc.Count = psok.sample_count;
        d.SampleMask = UINT_MAX;

        d.RasterizerState.FillMode = (psok.fill == 2) ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = (psok.cull == 1) ? D3D12_CULL_MODE_NONE
                                   : (psok.cull == 2) ? D3D12_CULL_MODE_FRONT
                                                      : D3D12_CULL_MODE_BACK;
        d.RasterizerState.FrontCounterClockwise = FALSE;
        d.RasterizerState.DepthClipEnable = psok.depth_clip ? TRUE : FALSE;
        d.RasterizerState.DepthBias = -static_cast<INT>(psok.zbias) * 4;
        d.RasterizerState.MultisampleEnable = (psok.sample_count > 1u) ? TRUE : FALSE;

        d.DepthStencilState.DepthEnable = psok.zenable ? TRUE : FALSE;
        d.DepthStencilState.DepthWriteMask = psok.zwrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = map_cmp(psok.zfunc);
        d.DepthStencilState.StencilEnable = psok.stencil_en ? TRUE : FALSE;
        d.DepthStencilState.StencilReadMask = psok.stencil_rmask;
        d.DepthStencilState.StencilWriteMask = psok.stencil_wmask;
        D3D12_DEPTH_STENCILOP_DESC sop{};
        sop.StencilFailOp = map_stencil(psok.stencil_fail);
        sop.StencilDepthFailOp = map_stencil(psok.stencil_zfail);
        sop.StencilPassOp = map_stencil(psok.stencil_pass);
        sop.StencilFunc = map_cmp(psok.stencil_func);
        d.DepthStencilState.FrontFace = sop;
        d.DepthStencilState.BackFace = sop;

        d.BlendState.AlphaToCoverageEnable = psok.alpha_to_cov ? TRUE : FALSE;
        d.BlendState.IndependentBlendEnable = psok.mvec_bound ? TRUE : FALSE;
        auto &rtb = d.BlendState.RenderTarget[0];
        rtb.BlendEnable = psok.blend_en ? TRUE : FALSE;
        rtb.SrcBlend = map_blend(psok.src_blend);
        rtb.DestBlend = map_blend(psok.dst_blend);
        rtb.BlendOp = map_blend_op(psok.blend_op);
        rtb.SrcBlendAlpha = map_blend_alpha(psok.src_blend);
        rtb.DestBlendAlpha = map_blend_alpha(psok.dst_blend);
        rtb.BlendOpAlpha = rtb.BlendOp;
        rtb.RenderTargetWriteMask = psok.color_mask;
        if (psok.mvec_bound) {
            auto &rtm = d.BlendState.RenderTarget[1];
            rtm.BlendEnable = FALSE;
            rtm.RenderTargetWriteMask = psok.mvec_write
                ? (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN) : 0;
        }

        ComPtr<ID3D12PipelineState> new_pso;
        HRESULT hr = g_dx.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&new_pso));
        if (FAILED(hr)) {
            rt_log("PSO fail details: removed=0x%08X topo=%u cull=%u fill=%u zen=%u zw=%u zf=%u sten=%u blend=%u sb=%u db=%u bop=%u mask=%u vs=0x%X ps=0x%X rhw=%d",
                   static_cast<unsigned>(g_dx.device->GetDeviceRemovedReason()),
                   psok.topo, psok.cull, psok.fill, psok.zenable, psok.zwrite, psok.zfunc, psok.stencil_en,
                   psok.blend_en, psok.src_blend, psok.dst_blend, psok.blend_op, psok.color_mask, vs_handle, g_dev->ps, rhw);
            for (uint32_t i = 0; i < num_elems; i++) {
                rt_log("  elem[%u]: %s%u fmt=%d slot=%u off=%u", i, elems[i].SemanticName, elems[i].SemanticIndex,
                       static_cast<int>(elems[i].Format), elems[i].InputSlot, elems[i].AlignedByteOffset);
            }
            rt_fatal("CreateGraphicsPipelineState failed (hr=0x%08X, rtv=%d dsv=%d elems=%u)",
                     static_cast<unsigned>(hr), static_cast<int>(rtv_fmt), static_cast<int>(dsv_fmt), num_elems);
        }
        pso_ptr = new_pso.Get();
        g_pso_cache[psok] = std::move(new_pso);
        g_sh3_config.stats.pso_count = static_cast<uint32_t>(g_pso_cache.size());
    }

    DxFrameCtx &fc = g_dx.frames[g_dx.frame_idx];
    uint8_t *cb_cpu = nullptr;
    if (!fc.cbv_ring.alloc_slice(kDrawCBSize, 256u, &cb_cpu, out_cbv_va)) {
        dx_flush_and_reopen_cmd();
        if (!fc.cbv_ring.alloc_slice(kDrawCBSize, 256u, &cb_cpu, out_cbv_va)) {
            rt_fatal("DX12 CBV ring exhausted");
        }
    }
    DrawCB *cb = reinterpret_cast<DrawCB *>(cb_cpu);
    if (v) {
        for (int i = 0; i < 96; i++) {
            if (v->const_set[i]) memcpy(g_dev->vsc[i], v->consts[i], 16);
        }
    }
    memcpy(cb->c, g_dev->vsc, sizeof(cb->c));
    memcpy(cb->pc, g_dev->psc, sizeof(cb->pc));

    if (g_dx.in_portrait_render) {
        cb->c[6][0] = 0.36f; cb->c[6][1] = 0.34f; cb->c[6][2] = 0.33f; cb->c[6][3] = 1.0f;
        if (cb->c[7][0] < 0.96f) cb->c[7][0] = 0.96f;
        if (cb->c[7][1] < 0.96f) cb->c[7][1] = 0.96f;
        if (cb->c[7][2] < 0.96f) cb->c[7][2] = 0.96f;
        cb->c[8][0]  = g_dx.portrait_key_dir[0];  cb->c[8][1]  = g_dx.portrait_key_dir[1];  cb->c[8][2]  = g_dx.portrait_key_dir[2];  cb->c[8][3]  = 0.0f;
        cb->c[9][0]  = g_dx.portrait_fill_dir[0]; cb->c[9][1]  = g_dx.portrait_fill_dir[1]; cb->c[9][2]  = g_dx.portrait_fill_dir[2]; cb->c[9][3]  = 0.0f;
        cb->c[10][0] = g_dx.portrait_rim_dir[0];  cb->c[10][1] = g_dx.portrait_rim_dir[1];  cb->c[10][2] = g_dx.portrait_rim_dir[2];  cb->c[10][3] = 0.0f;
        cb->c[11][0] = 0.0f; cb->c[11][1] = 0.0f; cb->c[11][2] = 0.0f; cb->c[11][3] = 0.0f;
        cb->c[12][0] = 0.54f; cb->c[12][1] = 0.22f; cb->c[12][2] = 0.22f; cb->c[12][3] = 0.0f;
        cb->c[13][0] = 0.51f; cb->c[13][1] = 0.23f; cb->c[13][2] = 0.23f; cb->c[13][3] = 0.0f;
        cb->c[14][0] = 0.48f; cb->c[14][1] = 0.25f; cb->c[14][2] = 0.26f; cb->c[14][3] = 0.0f;
        memset(cb->c[20], 0, 4u * 16u);
        memset(cb->c[40], 0, 6u * 16u);
    }

    mat_mul(cb->uWV, g_dev->world[0], g_dev->view);
    mat_mul(cb->uWVP, cb->uWV, g_dev->proj);
    mat_mul(cb->uViewProj, g_dev->view, g_dev->proj);
    memcpy(cb->uWorld, g_dev->world, sizeof(cb->uWorld));
    memcpy(cb->uTexM, g_dev->texm, sizeof(cb->uTexM));
    normal_matrix_rows(cb->uNormalM, cb->uWV);

    memcpy(cb->uMat, g_dev->material, 64);
    color4_argb(cb->uAmbient, rs[139]);
    cb->uAmbient[3] = g_dev->material[16];

    const float *V = g_dev->view;
    for (int i = 0; i < 8; i++) {
        const D3d8Light &l = g_dev->light[i];
        memcpy(cb->uLtDiffuse[i], l.diffuse, 16);
        memcpy(cb->uLtSpecular[i], l.specular, 16);
        memcpy(cb->uLtAmbient[i], l.ambient, 16);
        for (int cc = 0; cc < 3; cc++) {
            cb->uLtPos[i][cc] = l.pos[0] * V[cc] + l.pos[1] * V[4 + cc] + l.pos[2] * V[8 + cc] + V[12 + cc];
            cb->uLtDir[i][cc] = l.dir[0] * V[cc] + l.dir[1] * V[4 + cc] + l.dir[2] * V[8 + cc];
        }
        float dl = sqrtf(cb->uLtDir[i][0] * cb->uLtDir[i][0] + cb->uLtDir[i][1] * cb->uLtDir[i][1] + cb->uLtDir[i][2] * cb->uLtDir[i][2]);
        if (dl > 0.0f) { cb->uLtDir[i][0] /= dl; cb->uLtDir[i][1] /= dl; cb->uLtDir[i][2] /= dl; }
        cb->uLtPos[i][3] = cb->uLtDir[i][3] = 0.0f;
        cb->uLtAtt[i][0] = l.att0; cb->uLtAtt[i][1] = l.att1; cb->uLtAtt[i][2] = l.att2;
        cb->uLtAtt[i][3] = (l.range > 0.0f) ? l.range : 1e30f;
        cb->uLtSpot[i][0] = cosf(l.theta * 0.5f);
        cb->uLtSpot[i][1] = cosf(l.phi * 0.5f);
        cb->uLtSpot[i][2] = l.falloff;
        cb->uLtSpot[i][3] = 0.0f;
    }

    float vpw = g_dev->vp_w > 0.0f ? g_dev->vp_w : 1.0f;
    float vph = g_dev->vp_h > 0.0f ? g_dev->vp_h : 1.0f;
    cb->uVp[0] = g_dev->vp_x; cb->uVp[1] = g_dev->vp_y; cb->uVp[2] = vpw; cb->uVp[3] = vph;
    cb->uHalfPix[0] = 1.0f / vpw;
    cb->uHalfPix[1] = -1.0f / vph;
    cb->uHalfPix[2] = static_cast<float>(rs[24] & 255u);
    cb->uHalfPix[3] = 0.0f;
    color4_argb(cb->uTFactor, rs[60]);
    color4_argb(cb->uFogColor, rs[34]);
    cb->uFogParams[0] = rsf(36);
    cb->uFogParams[1] = rsf(37);
    cb->uFogParams[2] = rsf(38);
    cb->uFogParams[3] = 0.0f;

    bool apply_jitter = mvec_bound && !rhw && dx_jitter_enabled();
    cb->uJitterNdc[0] = apply_jitter ? g_dx.temporal.jitter_ndc_x : 0.0f;
    cb->uJitterNdc[1] = apply_jitter ? g_dx.temporal.jitter_ndc_y : 0.0f;
    cb->uJitterNdc[2] = vpw;
    cb->uJitterNdc[3] = vph;
    cb->uMvParams[0] = 0.0f;
    cb->uMvParams[1] = apply_jitter ? 1.0f : 0.0f;
    cb->uMvParams[2] = 0.0f;
    cb->uMvParams[3] = 0.0f;

    if (write_mvec) {
        g_dx.mvec_written_serial = g_dx.frame_serial;
        memcpy(cb->uClipToPrevClip, g_dx.temporal.clip_to_prev_clip, 64);

        bool matched_prev = false;
        if (mv_info) {
            uint64_t bkey = hash_draw_motion_key(*mv_info, vs_handle, g_dev->tex[0], vk.ffp);

            if (g_dx.temporal.prev_cam_valid && !g_dx.temporal.camera_cut) {
                auto bit = g_mv_prev_buckets.find(bkey);
                if (bit != g_mv_prev_buckets.end()) {
                    const auto &idxs = bit->second;
                    int best_idx = -1;
                    float best_score = 1e30f;
                    for (uint32_t pi : idxs) {
                        const DrawMotionEntry &e = g_mv_prev_pool[pi];
                        if (e.matched || e.is_ffp != vk.ffp || e.vblend != vk.vblend) continue;
                        if (vk.ffp) {
                            float dx = g_dev->world[0][12] - e.world[0][12];
                            float dy = g_dev->world[0][13] - e.world[0][13];
                            float dz = g_dev->world[0][14] - e.world[0][14];
                            float d2 = dx * dx + dy * dy + dz * dz;
                            if (d2 < best_score && d2 < 3500.0f * 3500.0f) {
                                best_score = d2;
                                best_idx = static_cast<int>(pi);
                            }
                        } else {
                            float score = 0.0f;
                            for (int r = 0; r <= 7; r++) {
                                for (int cc = 0; cc < 4; cc++) score += fabsf(cb->c[r][cc] - e.vsc[r][cc]);
                            }
                            for (int r = 48; r < 64; r++) {
                                for (int cc = 0; cc < 4; cc++) score += fabsf(cb->c[r][cc] - e.vsc[r][cc]);
                            }
                            if (score < best_score && score < 2400.0f) {
                                best_score = score;
                                best_idx = static_cast<int>(pi);
                            }
                        }
                    }
                    if (best_idx >= 0) {
                        DrawMotionEntry &pe = g_mv_prev_pool[static_cast<size_t>(best_idx)];
                        pe.matched = 1;
                        if (vk.ffp) {
                            memcpy(cb->uPrevWVP, pe.wvp, 64);
                            memcpy(cb->uPrevViewProj, pe.vp, 64);
                            memcpy(cb->uPrevWorld, pe.world, sizeof(cb->uPrevWorld));
                        } else {
                            memcpy(cb->prev_c, pe.vsc, sizeof(cb->prev_c));
                        }
                        cb->uMvParams[0] = 1.0f;
                        matched_prev = true;
                    }
                }
            }

            if (g_mv_cur_pool.size() < 4096u) {
                g_mv_cur_pool.emplace_back();
                DrawMotionEntry &ce = g_mv_cur_pool.back();
                ce.base_key = bkey;
                ce.is_ffp = vk.ffp;
                ce.vblend = vk.vblend;
                ce.matched = 0;
                if (vk.ffp) {
                    memcpy(ce.wvp, cb->uWVP, 64);
                    memcpy(ce.vp, cb->uViewProj, 64);
                    memcpy(ce.world, cb->uWorld, sizeof(ce.world));
                } else {
                    memcpy(ce.vsc, cb->c, sizeof(ce.vsc));
                }
            }
        }

        g_dx.temporal.frame_mv_draws++;
        if (matched_prev) g_dx.temporal.frame_mv_matched++;
        else g_dx.temporal.frame_mv_fallback++;
    }

    return pso_ptr;
}
