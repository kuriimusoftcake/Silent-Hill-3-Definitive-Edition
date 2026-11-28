#include "definitive_ui.h"
#include "definitive_edition.h"
#include "game_config.h"
#include "../runtime/rt.h"
#include "../d3d12/d3d12_upscaler.h"
#include "../d3d12/d3d12_raytracing.h"
#include "../d3d12/d3d12_aa.h"

#include <SDL3/SDL.h>
#include "imgui.h"
#include <algorithm>
#include <cmath>
#include <cfloat>
#include <cstring>

namespace {

enum PauseItem : int {
    PAUSE_RESUME = 0,
    PAUSE_SAVE = 1,
    PAUSE_LOAD = 2,
    PAUSE_INVENTORY = 3,
    PAUSE_OPTIONS = 4,
    PAUSE_QUIT = 5,
    PAUSE_COUNT = 6,
};

static const char *kPauseLabels[PAUSE_COUNT] = {
    "Resume",
    "Save",
    "Load",
    "Inventory",
    "Options",
    "Quit",
};

struct NormRect {
    float x0, y0, x1, y1;
};

struct PauseUiState {
    bool initialized = false;
    int selected = PAUSE_RESUME;
    int active_idx = PAUSE_RESUME;
    int quit_selected = 1;
    int quit_active_idx = 1;
    bool in_quit_confirm = false;
    uint8_t enabled_mask = 0x31u;

    Uint64 open_ms = 0;
    Uint64 last_render_ms = 0;
    bool closing = false;
    Uint64 close_start_ms = 0;
    float close_start_blur = 1.0f;
    float close_start_ui = 1.0f;
    bool audio_resumed_on_close = false;
    int pending_action = -1;
    Uint64 action_fade_ms = 0;

    float item_glow[PAUSE_COUNT] = {};
    float quit_glow[2] = {};
    Uint64 sub_change_ms = 0;

    bool pointer_mode = false;
    float kb_anchor_mx = -1.0f;
    float kb_anchor_my = -1.0f;

    bool prev_up = false;
    bool prev_down = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_confirm = false;
    bool prev_cancel = false;
    bool prev_lmb = false;
    bool prev_rmb = false;
    Uint64 repeat_next_ms = 0;

    NormRect item_rects[PAUSE_COUNT] = {
        {0.39f, 0.335f, 0.61f, 0.398f},
        {0.39f, 0.402f, 0.61f, 0.465f},
        {0.39f, 0.469f, 0.61f, 0.532f},
        {0.39f, 0.536f, 0.61f, 0.599f},
        {0.39f, 0.603f, 0.61f, 0.666f},
        {0.39f, 0.670f, 0.61f, 0.733f},
    };
    NormRect quit_rects[2] = {
        {0.39f, 0.505f, 0.49f, 0.580f},
        {0.51f, 0.505f, 0.61f, 0.580f},
    };
};

static PauseUiState g_pui;

static constexpr float kRevealBlurDur   = 0.46f;
static constexpr float kRevealUiStart   = 0.62f;
static constexpr float kRevealUiDur     = 0.52f;

static constexpr float kCloseUiDur      = 0.30f;
static constexpr float kCloseBlurStart  = 0.36f;
static constexpr float kCloseBlurDur    = 0.42f;
static constexpr float kCloseTotalDur   = 0.78f;

static float clamp_f(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float ease_out_cubic(float t) {
    t = clamp_f(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

static float ease_in_out_cubic(float t) {
    t = clamp_f(t, 0.0f, 1.0f);
    return (t < 0.5f) ? (4.0f * t * t * t) : (1.0f - powf(-2.0f * t + 2.0f, 3.0f) * 0.5f);
}

static float compute_blur_factor(Uint64 now_ms) {
    if (!modern_pause_menu_active() || !g_pui.initialized) return 0.0f;
    if (g_pui.closing) {
        float ct = static_cast<float>(now_ms - g_pui.close_start_ms) * 0.001f;
        float u = clamp_f((ct - kCloseBlurStart) / kCloseBlurDur, 0.0f, 1.0f);
        return g_pui.close_start_blur * (1.0f - ease_in_out_cubic(u));
    }
    float elapsed = static_cast<float>(now_ms - g_pui.open_ms) * 0.001f;
    return ease_out_cubic(clamp_f(elapsed / kRevealBlurDur, 0.0f, 1.0f));
}

static float compute_ui_fade(Uint64 now_ms) {
    if (!modern_pause_menu_active() || !g_pui.initialized) return 0.0f;
    if (g_pui.closing) {
        float ct = static_cast<float>(now_ms - g_pui.close_start_ms) * 0.001f;
        float u = clamp_f(ct / kCloseUiDur, 0.0f, 1.0f);
        return g_pui.close_start_ui * (1.0f - ease_out_cubic(u));
    }
    float elapsed = static_cast<float>(now_ms - g_pui.open_ms) * 0.001f;
    return ease_out_cubic(clamp_f((elapsed - kRevealUiStart) / kRevealUiDur, 0.0f, 1.0f));
}

static void play_menu_sfx(uint32_t sfx_id) {
    guest_call(0x005E99F0u, 1, &sfx_id, 0);
}

static bool item_enabled(int idx) {
    if (idx < 0 || idx >= PAUSE_COUNT) return false;
    return (g_pui.enabled_mask & (1u << idx)) != 0u;
}

static int find_next_enabled(int cur, int delta) {
    for (int step = 1; step <= PAUSE_COUNT; step++) {
        int cand = (cur + delta * step + PAUSE_COUNT * 4) % PAUSE_COUNT;
        if (item_enabled(cand)) return cand;
    }
    return cur;
}

static bool point_in_rect(float x, float y, const NormRect &r) {
    return x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1;
}

static void snapshot_current_inputs(void) {
    uint32_t pad = dinput_pad_menu_mask();
    g_pui.prev_up = dinput_key_down(SDL_SCANCODE_W) || dinput_key_down(SDL_SCANCODE_UP) || ((pad & 1u) != 0u);
    g_pui.prev_down = dinput_key_down(SDL_SCANCODE_S) || dinput_key_down(SDL_SCANCODE_DOWN) || ((pad & 2u) != 0u);
    g_pui.prev_left = dinput_key_down(SDL_SCANCODE_A) || dinput_key_down(SDL_SCANCODE_LEFT) || ((pad & 4u) != 0u);
    g_pui.prev_right = dinput_key_down(SDL_SCANCODE_D) || dinput_key_down(SDL_SCANCODE_RIGHT) || ((pad & 8u) != 0u);
    g_pui.prev_confirm = dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_KP_ENTER)
                      || dinput_key_down(SDL_SCANCODE_E) || ((pad & 16u) != 0u);
    g_pui.prev_cancel = dinput_key_down(SDL_SCANCODE_ESCAPE) || dinput_key_down(SDL_SCANCODE_BACKSPACE)
                     || ((pad & 32u) != 0u);
    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    if (rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb)) {
        g_pui.prev_lmb = lmb;
        g_pui.prev_rmb = rmb;
        g_pui.kb_anchor_mx = mx;
        g_pui.kb_anchor_my = my;
    } else {
        g_pui.prev_lmb = false;
        g_pui.prev_rmb = false;
        g_pui.kb_anchor_mx = -1.0f;
        g_pui.kb_anchor_my = -1.0f;
    }
    g_pui.repeat_next_ms = SDL_GetTicks() + 360u;
}

static void begin_smooth_resume(void) {
    if (g_pui.closing) return;
    Uint64 now_ms = SDL_GetTicks();
    g_pui.close_start_blur = compute_blur_factor(now_ms);
    g_pui.close_start_ui = compute_ui_fade(now_ms);
    g_pui.closing = true;
    g_pui.close_start_ms = now_ms;
    g_pui.audio_resumed_on_close = false;
}

static uint32_t finish_resume_now(void) {
    dsound_set_world_audio_paused(false);
    MEM8(0x00BCC218u) = 0u;
    guest_call(0x005FAAD0u, 0, nullptr, 0);
    guest_call(0x005FE830u, 0, nullptr, 0);
    g_pui.initialized = false;
    g_pui.closing = false;
    return 1u;
}

static uint32_t execute_pause_action_now(int item) {
    switch (item) {
    case PAUSE_SAVE: {
        modern_stage_mes_guard_tick(false);
        dsound_set_world_audio_paused(false);
        MEM8(0x00BCC218u) = 0u;
        guest_call(0x005FAAD0u, 0, nullptr, 0);
        uint32_t z = 0u;
        guest_call(0x00594DA0u, 1, &z, 0);
        guest_call(0x005F1B50u, 0, nullptr, 0);
        uint32_t st = 0x13u;
        guest_call(0x005F1B70u, 1, &st, 0);
        guest_call(0x005F1B60u, 0, nullptr, 0);
        uint32_t one = 1u;
        guest_call(0x0058FEC0u, 1, &one, 0);
        uint32_t fa[2] = {0x0Bu, 0x4019999Au};
        guest_call(0x004644D0u, 2, fa, 0);
        guest_call(0x005FE830u, 0, nullptr, 0);
        g_pui.initialized = false;
        g_pui.closing = false;
        g_pui.pending_action = -1;
        return 2u;
    }

    case PAUSE_LOAD: {
        modern_stage_mes_guard_tick(false);
        dsound_set_world_audio_paused(false);
        MEM8(0x00BCC218u) = 0u;
        guest_call(0x005FAAD0u, 0, nullptr, 0);
        guest_call(0x005F1B50u, 0, nullptr, 0);
        uint32_t st = 0x1Du;
        guest_call(0x005F1B70u, 1, &st, 0);
        guest_call(0x005F1B60u, 0, nullptr, 0);
        uint32_t fa[2] = {0x0Bu, 0x4019999Au};
        guest_call(0x004644D0u, 2, fa, 0);
        guest_call(0x005FE830u, 0, nullptr, 0);
        g_pui.initialized = false;
        g_pui.closing = false;
        g_pui.pending_action = -1;
        return 2u;
    }

    case PAUSE_INVENTORY: {
        dsound_set_world_audio_paused(false);
        MEM8(0x00BCC218u) = 0u;
        guest_call(0x005FAAD0u, 0, nullptr, 0);
        guest_call(0x005F1B50u, 0, nullptr, 0);
        uint32_t st = 6u;
        guest_call(0x005F1B70u, 1, &st, 0);
        guest_call(0x005F1B60u, 0, nullptr, 0);
        uint32_t p[2] = {0u, 1u};
        uint32_t r = guest_call(0x005FF1C0u, 2, p, 0);
        uint32_t fa[2] = {3u, r ? 0x3F4CCCCDu : 0x3F99999Au};
        guest_call(0x004644D0u, 2, fa, 0);
        guest_call(0x005FE830u, 0, nullptr, 0);
        g_pui.initialized = false;
        g_pui.closing = false;
        g_pui.pending_action = -1;
        return 2u;
    }

    case PAUSE_OPTIONS: {
        modern_stage_mes_guard_tick(false);
        dsound_set_world_audio_paused(false);
        MEM8(0x00BCC218u) = 0u;
        guest_call(0x005FAAD0u, 0, nullptr, 0);
        guest_call(0x005F1B50u, 0, nullptr, 0);
        uint32_t ret_mode = 2u;
        guest_call(0x005E3110u, 1, &ret_mode, 0);
        uint32_t st = 0x0Eu;
        guest_call(0x005F1B70u, 1, &st, 0);
        guest_call(0x005F1B60u, 0, nullptr, 0);
        guest_call(0x005FE830u, 0, nullptr, 0);
        g_pui.initialized = false;
        g_pui.closing = false;
        g_pui.pending_action = -1;
        return 2u;
    }

    case PAUSE_QUIT: {
        dsound_set_world_audio_paused(false);
        MEM8(0x00BCC218u) = 0u;
        guest_call(0x005FAAD0u, 0, nullptr, 0);
        uint32_t qflag = 0x0Au;
        guest_call(0x0060B360u, 1, &qflag, 0);
        guest_call(0x005F2EC0u, 0, nullptr, 0);
        g_pui.initialized = false;
        g_pui.closing = false;
        g_pui.pending_action = -1;
        return 0u;
    }

    default:
        g_pui.pending_action = -1;
        return 0u;
    }
}

static uint32_t execute_pause_action(int item) {
    switch (item) {
    case PAUSE_RESUME:
        begin_smooth_resume();
        return 0u;

    case PAUSE_SAVE:
    case PAUSE_LOAD:
    case PAUSE_INVENTORY:
    case PAUSE_OPTIONS:
        g_pui.pending_action = item;
        g_pui.action_fade_ms = SDL_GetTicks();
        return 0u;

    case PAUSE_QUIT:
        g_pui.in_quit_confirm = true;
        g_pui.quit_selected = 1;
        g_pui.quit_active_idx = g_pui.pointer_mode ? -1 : 1;
        g_pui.quit_glow[0] = 0.0f;
        g_pui.quit_glow[1] = g_pui.pointer_mode ? 0.0f : 1.0f;
        g_pui.sub_change_ms = SDL_GetTicks();
        MEM32(0x00BCC20Cu) = 2u;
        MEM32(0x00BCC214u) = 1u;
        return 0u;

    default:
        return 0u;
    }
}

static float measure_tracked_text(ImFont *font, float font_size, float tracking, const char *text) {
    if (!font || !text || !*text) return 0.0f;
    float w = 0.0f;
    int n = 0;
    for (const char *p = text; *p; p++) {
        ImVec2 csz = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, p, p + 1);
        w += csz.x;
        n++;
    }
    if (n > 1) w += tracking * static_cast<float>(n - 1);
    return w;
}

static void draw_tracked_text_centered(ImDrawList *dl, ImFont *font, float font_size,
                                       float cx, float top_y, float tracking,
                                       ImU32 col, ImU32 shadow_col, float shadow_off,
                                       const char *text) {
    if (!font || !text || !*text) return;
    float total_w = measure_tracked_text(font, font_size, tracking, text);
    float x = floorf(cx - total_w * 0.5f + 0.5f);
    float y = floorf(top_y + 0.5f);

    for (const char *p = text; *p; p++) {
        ImVec2 csz = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, p, p + 1);
        if ((shadow_col >> 24) != 0u) {
            dl->AddText(font, font_size, ImVec2(x + shadow_off, y + shadow_off * 1.15f), shadow_col, p, p + 1);
            dl->AddText(font, font_size, ImVec2(x - shadow_off * 0.45f, y + shadow_off * 0.55f),
                        (shadow_col & 0x00FFFFFFu) | (((shadow_col >> 24) / 2u) << 24), p, p + 1);
        }
        dl->AddText(font, font_size, ImVec2(x, y), col, p, p + 1);
        x += csz.x + tracking;
    }
}

static void draw_smooth_radial_glow(ImDrawList *dl, float cx, float cy, float half_w, float half_h,
                                    int r, int g, int b, int peak_alpha) {
    if (peak_alpha <= 0 || half_w <= 1.0f || half_h <= 1.0f) return;
    uint64_t glow_tex = d3d12_get_pause_glow_tex();
    if (glow_tex != 0ull) {
        dl->AddImage(static_cast<ImTextureID>(glow_tex),
                     ImVec2(cx - half_w, cy - half_h),
                     ImVec2(cx + half_w, cy + half_h),
                     ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                     IM_COL32(r, g, b, peak_alpha));
        return;
    }
    ImU32 c_mid = IM_COL32(r, g, b, peak_alpha);
    ImU32 c_0   = IM_COL32(r, g, b, 0);
    dl->AddRectFilledMultiColor(ImVec2(cx - half_w, cy - half_h), ImVec2(cx, cy), c_0, c_0, c_mid, c_0);
    dl->AddRectFilledMultiColor(ImVec2(cx, cy - half_h), ImVec2(cx + half_w, cy), c_0, c_0, c_0, c_mid);
    dl->AddRectFilledMultiColor(ImVec2(cx - half_w, cy), ImVec2(cx, cy + half_h), c_0, c_mid, c_0, c_0);
    dl->AddRectFilledMultiColor(ImVec2(cx, cy), ImVec2(cx + half_w, cy + half_h), c_mid, c_0, c_0, c_0);
}

static void draw_keycap_prompt(ImDrawList *dl, ImFont *sans, ImFont *serif, float x, float cy,
                               float scale, float alpha, const char *key_lbl, const char *action_lbl,
                               float *out_next_x) {
    if (alpha <= 0.01f) {
        if (out_next_x) *out_next_x = x;
        return;
    }
    float k_sz = 13.5f * scale;
    float a_sz = 22.0f * scale;
    ImVec2 ksz = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, key_lbl);
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);

    float pad_x = 9.0f * scale;
    float pad_y = 4.0f * scale;
    float box_w = ksz.x + pad_x * 2.0f;
    float box_h = ksz.y + pad_y * 2.0f;
    float bx0 = x;
    float by0 = cy - box_h * 0.5f;
    float bx1 = bx0 + box_w;
    float by1 = by0 + box_h;

    ImU32 cap_bg  = IM_COL32(18, 15, 14, static_cast<int>(205.0f * alpha));
    ImU32 cap_brd = IM_COL32(150, 136, 122, static_cast<int>(142.0f * alpha));
    ImU32 cap_txt = IM_COL32(226, 218, 206, static_cast<int>(236.0f * alpha));
    ImU32 act_txt = IM_COL32(230, 222, 210, static_cast<int>(240.0f * alpha));
    ImU32 act_shd = IM_COL32(0, 0, 0, static_cast<int>(210.0f * alpha));

    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), cap_bg, 3.0f * scale);
    dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), cap_brd, 3.0f * scale, 0, std::max(1.0f, 1.0f * scale));
    dl->AddText(sans, k_sz, ImVec2(bx0 + pad_x, by0 + pad_y - 0.5f * scale), cap_txt, key_lbl);

    float ax = bx1 + 10.0f * scale;
    float ay = cy - asz.y * 0.5f - 1.0f * scale;
    dl->AddText(serif, a_sz, ImVec2(ax + 1.2f * scale, ay + 1.4f * scale), act_shd, action_lbl);
    dl->AddText(serif, a_sz, ImVec2(ax, ay), act_txt, action_lbl);

    if (out_next_x) *out_next_x = ax + asz.x;
}

static float measure_keycap_prompt(ImFont *sans, ImFont *serif, float scale,
                                   const char *key_lbl, const char *action_lbl) {
    float k_sz = 13.5f * scale;
    float a_sz = 22.0f * scale;
    ImVec2 ksz = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, key_lbl);
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);
    return (ksz.x + 18.0f * scale) + 10.0f * scale + asz.x;
}

static void draw_arrow_keycap_prompt(ImDrawList *dl, ImFont *sans, ImFont *serif, float x, float cy,
                                     float scale, float alpha, bool horizontal, const char *action_lbl,
                                     float *out_next_x) {
    if (alpha <= 0.01f) {
        if (out_next_x) *out_next_x = x;
        return;
    }
    float k_sz = 13.5f * scale;
    float a_sz = 22.0f * scale;
    ImVec2 ref_k = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, "ESC");
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);

    float box_h = ref_k.y + 8.0f * scale;
    float cap_w = box_h * 1.08f;
    float cap_gap = 4.0f * scale;
    float by0 = cy - box_h * 0.5f;
    float by1 = by0 + box_h;

    ImU32 cap_bg  = IM_COL32(18, 15, 14, static_cast<int>(205.0f * alpha));
    ImU32 cap_brd = IM_COL32(150, 136, 122, static_cast<int>(142.0f * alpha));
    ImU32 tri_col = IM_COL32(226, 218, 206, static_cast<int>(236.0f * alpha));
    ImU32 act_txt = IM_COL32(230, 222, 210, static_cast<int>(240.0f * alpha));
    ImU32 act_shd = IM_COL32(0, 0, 0, static_cast<int>(210.0f * alpha));

    float tw = 4.4f * scale;
    float th = 3.6f * scale;

    for (int k = 0; k < 2; k++) {
        float bx0 = x + static_cast<float>(k) * (cap_w + cap_gap);
        float bx1 = bx0 + cap_w;
        float mcx = (bx0 + bx1) * 0.5f;
        float mcy = cy;
        dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), cap_bg, 3.0f * scale);
        dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), cap_brd, 3.0f * scale, 0, std::max(1.0f, 1.0f * scale));
        if (!horizontal) {
            if (k == 0) {
                dl->AddTriangleFilled(ImVec2(mcx, mcy - th), ImVec2(mcx + tw, mcy + th), ImVec2(mcx - tw, mcy + th), tri_col);
            } else {
                dl->AddTriangleFilled(ImVec2(mcx - tw, mcy - th), ImVec2(mcx + tw, mcy - th), ImVec2(mcx, mcy + th), tri_col);
            }
        } else {
            if (k == 0) {
                dl->AddTriangleFilled(ImVec2(mcx - th, mcy), ImVec2(mcx + th, mcy - tw), ImVec2(mcx + th, mcy + tw), tri_col);
            } else {
                dl->AddTriangleFilled(ImVec2(mcx - th, mcy - tw), ImVec2(mcx + th, mcy), ImVec2(mcx - th, mcy + tw), tri_col);
            }
        }
    }

    float ax = x + cap_w * 2.0f + cap_gap + 10.0f * scale;
    float ay = cy - asz.y * 0.5f - 1.0f * scale;
    dl->AddText(serif, a_sz, ImVec2(ax + 1.2f * scale, ay + 1.4f * scale), act_shd, action_lbl);
    dl->AddText(serif, a_sz, ImVec2(ax, ay), act_txt, action_lbl);

    if (out_next_x) *out_next_x = ax + asz.x;
}

static float measure_arrow_keycap_prompt(ImFont *sans, ImFont *serif, float scale, const char *action_lbl) {
    float k_sz = 13.5f * scale;
    float a_sz = 22.0f * scale;
    ImVec2 ref_k = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, "ESC");
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);
    float box_h = ref_k.y + 8.0f * scale;
    float cap_w = box_h * 1.08f;
    return (cap_w * 2.0f + 4.0f * scale) + 10.0f * scale + asz.x;
}

enum PromptActionRole : int {
    PROMPT_ROLE_CONFIRM = 0,
    PROMPT_ROLE_CANCEL  = 1,
    PROMPT_ROLE_TABS    = 2,
    PROMPT_ROLE_RESET   = 3,
};

static void draw_face_btn_badge(ImDrawList *dl, ImFont *sans, float cx, float cy, float r,
                                float alpha, int style, int face_kind) {
    ImU32 bg = IM_COL32(18, 15, 14, static_cast<int>(215.0f * alpha));
    ImU32 rim = IM_COL32(168, 154, 140, static_cast<int>(165.0f * alpha));
    ImU32 sym = IM_COL32(236, 228, 218, static_cast<int>(242.0f * alpha));
    if (style == PROMPT_XBOX) {
        if (face_kind == 0)      rim = IM_COL32(118, 196, 126, static_cast<int>(195.0f * alpha));
        else if (face_kind == 1) rim = IM_COL32(214, 102, 92,  static_cast<int>(195.0f * alpha));
        else if (face_kind == 2) rim = IM_COL32(112, 166, 224, static_cast<int>(195.0f * alpha));
        else                     rim = IM_COL32(226, 188, 96,  static_cast<int>(195.0f * alpha));
    } else if (style == PROMPT_PS) {
        if (face_kind == 0)      rim = IM_COL32(132, 174, 228, static_cast<int>(195.0f * alpha));
        else if (face_kind == 1) rim = IM_COL32(224, 114, 108, static_cast<int>(195.0f * alpha));
        else if (face_kind == 2) rim = IM_COL32(214, 146, 198, static_cast<int>(195.0f * alpha));
        else                     rim = IM_COL32(116, 202, 168, static_cast<int>(195.0f * alpha));
    }
    dl->AddCircleFilled(ImVec2(cx, cy), r, bg, 24);
    dl->AddCircle(ImVec2(cx, cy), r, rim, 24, std::max(1.2f, r * 0.13f));

    if (style == PROMPT_XBOX) {
        static const char *kXboxLetters[4] = {"A", "B", "X", "Y"};
        const char *lbl = kXboxLetters[face_kind & 3];
        float fsz = r * 1.38f;
        ImVec2 tsz = sans->CalcTextSizeA(fsz, FLT_MAX, 0.0f, lbl);
        dl->AddText(sans, fsz, ImVec2(cx - tsz.x * 0.5f, cy - tsz.y * 0.52f), sym, lbl);
    } else {
        float sr = r * 0.48f;
        float th = std::max(1.35f, r * 0.145f);
        if (face_kind == 0) {
            dl->AddLine(ImVec2(cx - sr, cy - sr), ImVec2(cx + sr, cy + sr), sym, th);
            dl->AddLine(ImVec2(cx + sr, cy - sr), ImVec2(cx - sr, cy + sr), sym, th);
        } else if (face_kind == 1) {
            dl->AddCircle(ImVec2(cx, cy), sr * 1.05f, sym, 20, th);
        } else if (face_kind == 2) {
            dl->AddRect(ImVec2(cx - sr * 0.92f, cy - sr * 0.92f), ImVec2(cx + sr * 0.92f, cy + sr * 0.92f), sym, 0.0f, 0, th);
        } else {
            dl->AddTriangle(ImVec2(cx, cy - sr * 1.08f), ImVec2(cx + sr * 1.05f, cy + sr * 0.85f),
                            ImVec2(cx - sr * 1.05f, cy + sr * 0.85f), sym, th);
        }
    }
}

static void draw_dual_pill_prompt(ImDrawList *dl, ImFont *sans, ImFont *serif, float x, float cy,
                                  float scale, float alpha, const char *k1, const char *k2,
                                  const char *action_lbl, bool rounded_bumper, float *out_next_x) {
    if (alpha <= 0.01f) {
        if (out_next_x) *out_next_x = x;
        return;
    }
    float k_sz = 13.5f * scale;
    float a_sz = 22.0f * scale;
    ImVec2 s1 = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, k1);
    ImVec2 s2 = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, k2);
    ImVec2 sl = serif->CalcTextSizeA(a_sz * 0.92f, FLT_MAX, 0.0f, "/");
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);

    float pad_x = (rounded_bumper ? 9.5f : 8.0f) * scale;
    float pad_y = 4.0f * scale;
    float box_h = std::max(s1.y, s2.y) + pad_y * 2.0f;
    float w1 = std::max(box_h * 1.05f, s1.x + pad_x * 2.0f);
    float w2 = std::max(box_h * 1.05f, s2.x + pad_x * 2.0f);
    float by0 = cy - box_h * 0.5f;
    float by1 = by0 + box_h;
    float rnd = rounded_bumper ? (box_h * 0.44f) : (3.0f * scale);

    ImU32 cap_bg  = IM_COL32(18, 15, 14, static_cast<int>(208.0f * alpha));
    ImU32 cap_brd = IM_COL32(154, 140, 126, static_cast<int>(150.0f * alpha));
    ImU32 cap_txt = IM_COL32(228, 220, 208, static_cast<int>(238.0f * alpha));
    ImU32 act_txt = IM_COL32(230, 222, 210, static_cast<int>(240.0f * alpha));
    ImU32 act_shd = IM_COL32(0, 0, 0, static_cast<int>(210.0f * alpha));

    dl->AddRectFilled(ImVec2(x, by0), ImVec2(x + w1, by1), cap_bg, rnd);
    dl->AddRect(ImVec2(x, by0), ImVec2(x + w1, by1), cap_brd, rnd, 0, std::max(1.0f, 1.05f * scale));
    dl->AddText(sans, k_sz, ImVec2(x + (w1 - s1.x) * 0.5f, by0 + pad_y - 0.5f * scale), cap_txt, k1);

    float sx = x + w1 + 5.0f * scale;
    dl->AddText(serif, a_sz * 0.92f, ImVec2(sx, cy - sl.y * 0.5f - 0.5f * scale),
                IM_COL32(190, 180, 168, static_cast<int>(210.0f * alpha)), "/");

    float x2 = sx + sl.x + 5.0f * scale;
    dl->AddRectFilled(ImVec2(x2, by0), ImVec2(x2 + w2, by1), cap_bg, rnd);
    dl->AddRect(ImVec2(x2, by0), ImVec2(x2 + w2, by1), cap_brd, rnd, 0, std::max(1.0f, 1.05f * scale));
    dl->AddText(sans, k_sz, ImVec2(x2 + (w2 - s2.x) * 0.5f, by0 + pad_y - 0.5f * scale), cap_txt, k2);

    float ax = x2 + w2 + 10.0f * scale;
    float ay = cy - asz.y * 0.5f - 1.0f * scale;
    dl->AddText(serif, a_sz, ImVec2(ax + 1.2f * scale, ay + 1.4f * scale), act_shd, action_lbl);
    dl->AddText(serif, a_sz, ImVec2(ax, ay), act_txt, action_lbl);
    if (out_next_x) *out_next_x = ax + asz.x;
}

static float measure_dual_pill_prompt(ImFont *sans, ImFont *serif, float scale,
                                      const char *k1, const char *k2, const char *action_lbl,
                                      bool rounded_bumper) {
    float k_sz = 13.5f * scale;
    float a_sz = 22.0f * scale;
    ImVec2 s1 = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, k1);
    ImVec2 s2 = sans->CalcTextSizeA(k_sz, FLT_MAX, 0.0f, k2);
    ImVec2 sl = serif->CalcTextSizeA(a_sz * 0.92f, FLT_MAX, 0.0f, "/");
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);
    float pad_x = (rounded_bumper ? 9.5f : 8.0f) * scale;
    float box_h = std::max(s1.y, s2.y) + 8.0f * scale;
    float w1 = std::max(box_h * 1.05f, s1.x + pad_x * 2.0f);
    float w2 = std::max(box_h * 1.05f, s2.x + pad_x * 2.0f);
    return w1 + 10.0f * scale + sl.x + w2 + 10.0f * scale + asz.x;
}

static float measure_role_prompt(ImFont *sans, ImFont *serif, float scale,
                                 PromptActionRole role, const char *action_lbl) {
    int style = rt_get_active_prompt_style();
    if (role == PROMPT_ROLE_TABS) {
        if (style == PROMPT_XBOX) return measure_dual_pill_prompt(sans, serif, scale, "LB", "RB", action_lbl, true);
        if (style == PROMPT_PS)   return measure_dual_pill_prompt(sans, serif, scale, "L1", "R1", action_lbl, true);
        return measure_dual_pill_prompt(sans, serif, scale, "Q", "E", action_lbl, false);
    }
    if (style == PROMPT_KEYBOARD) {
        const char *k = (role == PROMPT_ROLE_CONFIRM) ? "ENTER" : ((role == PROMPT_ROLE_CANCEL) ? "ESC" : "DEL");
        return measure_keycap_prompt(sans, serif, scale, k, action_lbl);
    }
    float r = 12.0f * scale;
    float a_sz = 22.0f * scale;
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);
    return r * 2.0f + 10.0f * scale + asz.x;
}

static void draw_role_prompt(ImDrawList *dl, ImFont *sans, ImFont *serif, float x, float cy,
                             float scale, float alpha, PromptActionRole role, const char *action_lbl,
                             float *out_next_x) {
    if (alpha <= 0.01f) {
        if (out_next_x) *out_next_x = x;
        return;
    }
    int style = rt_get_active_prompt_style();
    if (role == PROMPT_ROLE_TABS) {
        if (style == PROMPT_XBOX) {
            draw_dual_pill_prompt(dl, sans, serif, x, cy, scale, alpha, "LB", "RB", action_lbl, true, out_next_x);
        } else if (style == PROMPT_PS) {
            draw_dual_pill_prompt(dl, sans, serif, x, cy, scale, alpha, "L1", "R1", action_lbl, true, out_next_x);
        } else {
            draw_dual_pill_prompt(dl, sans, serif, x, cy, scale, alpha, "Q", "E", action_lbl, false, out_next_x);
        }
        return;
    }
    if (style == PROMPT_KEYBOARD) {
        const char *k = (role == PROMPT_ROLE_CONFIRM) ? "ENTER" : ((role == PROMPT_ROLE_CANCEL) ? "ESC" : "DEL");
        draw_keycap_prompt(dl, sans, serif, x, cy, scale, alpha, k, action_lbl, out_next_x);
        return;
    }
    int fk = (role == PROMPT_ROLE_CONFIRM) ? 0 : ((role == PROMPT_ROLE_CANCEL) ? 1 : 2);
    float r = 12.0f * scale;
    draw_face_btn_badge(dl, sans, x + r, cy, r, alpha, style, fk);

    float a_sz = 22.0f * scale;
    ImVec2 asz = serif->CalcTextSizeA(a_sz, FLT_MAX, 0.0f, action_lbl);
    float ax = x + r * 2.0f + 10.0f * scale;
    float ay = cy - asz.y * 0.5f - 1.0f * scale;
    dl->AddText(serif, a_sz, ImVec2(ax + 1.2f * scale, ay + 1.4f * scale),
                IM_COL32(0, 0, 0, static_cast<int>(210.0f * alpha)), action_lbl);
    dl->AddText(serif, a_sz, ImVec2(ax, ay),
                IM_COL32(230, 222, 210, static_cast<int>(240.0f * alpha)), action_lbl);
    if (out_next_x) *out_next_x = ax + asz.x;
}

}

bool modern_pause_menu_active(void) {
    return g_sh3_config.modern_mode && MEM8(0x00BCC634u) != 0u && MEM8(0x00BCC218u) == 2u;
}

float modern_pause_blur_strength(void) {
    return compute_blur_factor(SDL_GetTicks());
}

uint32_t modern_pause_menu_tick(void) {
    uint8_t pstate = MEM8(0x00BCC218u);
    if (pstate == 0u) {
        if (g_pui.initialized) {
            dsound_set_world_audio_paused(false);
            g_pui.initialized = false;
            g_pui.closing = false;
            g_pui.pending_action = -1;
        }
        return 1u;
    }

    uint8_t van_mask = 0x11u;
    bool allow_options = false;
    guest_call(0x005F1B50u, 0, nullptr, 0);
    uint32_t cur_state = guest_call(0x005F1BC0u, 0, nullptr, 0);
    if (cur_state == 5u) {
        uint8_t fade_type = MEM8(0x00897E38u);
        uint8_t fade_done = MEM8(0x00897E3Cu);
        bool fade_in = (fade_type == 5u || fade_type == 9u || fade_type == 13u);
        if (fade_in) MEM8(0x00897E3Cu) = 1u;

        uint32_t a_save = 0x0Du;
        if (guest_call(0x00495B60u, 1, &a_save, 0) != 0u) van_mask |= 0x02u;
        uint32_t a_load = 0x0Eu;
        if (guest_call(0x00495B60u, 1, &a_load, 0) != 0u) van_mask |= 0x04u;
        MEM8(0x00897E3Cu) = fade_done;

        uint32_t a_inv = 0x0Cu;
        if (guest_call(0x00495B60u, 1, &a_inv, 0) != 0u) {
            van_mask |= 0x08u;
            allow_options = true;
        }
    }
    MEM8(0x00BCC219u) = van_mask;
    guest_call(0x005F1B60u, 0, nullptr, 0);

    uint8_t ui_mask = 0x21u;
    if (van_mask & 0x02u) ui_mask |= (1u << PAUSE_SAVE);
    if (van_mask & 0x04u) ui_mask |= (1u << PAUSE_LOAD);
    if (van_mask & 0x08u) ui_mask |= (1u << PAUSE_INVENTORY);
    if (allow_options)    ui_mask |= (1u << PAUSE_OPTIONS);
    g_pui.enabled_mask = ui_mask;

    guest_call(0x005F1590u, 0, nullptr, 0);
    uint32_t z0 = 0u;
    guest_call(0x00601B30u, 1, &z0, 0);
    guest_call(0x005FE830u, 0, nullptr, 0);
    guest_call(0x005FAAD0u, 0, nullptr, 0);

    if (pstate == 1u || !g_pui.initialized) {
        g_pui.initialized = true;
        g_pui.closing = false;
        g_pui.pending_action = -1;
        g_pui.audio_resumed_on_close = false;
        g_pui.selected = PAUSE_RESUME;
        g_pui.active_idx = PAUSE_RESUME;
        g_pui.quit_selected = 1;
        g_pui.quit_active_idx = 1;
        g_pui.in_quit_confirm = false;
        g_pui.pointer_mode = false;
        for (int i = 0; i < PAUSE_COUNT; i++) g_pui.item_glow[i] = (i == PAUSE_RESUME) ? 1.0f : 0.0f;
        g_pui.quit_glow[0] = 0.0f;
        g_pui.quit_glow[1] = 1.0f;
        g_pui.open_ms = SDL_GetTicks();
        g_pui.last_render_ms = g_pui.open_ms;
        g_pui.sub_change_ms = g_pui.open_ms;
        MEM32(0x00BCC20Cu) = 1u;
        MEM32(0x00BCC210u) = 0u;
        MEM32(0x00BCC214u) = 1u;
        dsound_set_world_audio_paused(true);
        snapshot_current_inputs();
        if (pstate == 1u) {
            MEM8(0x00BCC218u) = 2u;
            return 0u;
        }
    }

    Uint64 now_ms = SDL_GetTicks();
    if (g_pui.pending_action >= 0) {
        Uint64 dur_ms = (g_pui.pending_action == PAUSE_INVENTORY) ? 150u : 210u;
        if (now_ms >= g_pui.action_fade_ms + dur_ms) {
            int act = g_pui.pending_action;
            g_pui.pending_action = -1;
            return execute_pause_action_now(act);
        }
        return 0u;
    }
    if (g_pui.closing) {
        float ct = static_cast<float>(now_ms - g_pui.close_start_ms) * 0.001f;
        if (!g_pui.audio_resumed_on_close && ct >= kCloseBlurStart) {
            dsound_set_world_audio_paused(false);
            g_pui.audio_resumed_on_close = true;
        }
        uint32_t pad = dinput_pad_menu_mask();
        bool cancel = dinput_key_down(SDL_SCANCODE_ESCAPE) || ((pad & 32u) != 0u);
        bool cancel_trig = cancel && !g_pui.prev_cancel;
        g_pui.prev_cancel = cancel;
        if (cancel_trig && ct > 0.08f && ct < kCloseTotalDur - 0.06f && !g_sh3_config.show_overlay) {
            float cur_b = compute_blur_factor(now_ms);
            g_pui.closing = false;
            g_pui.open_ms = now_ms - static_cast<Uint64>(cur_b * kRevealBlurDur * 1000.0f);
            dsound_set_world_audio_paused(true);
            play_menu_sfx(0x0Au);
            snapshot_current_inputs();
            return 0u;
        }
        if (ct >= kCloseTotalDur) {
            return finish_resume_now();
        }
        return 0u;
    }

    if (g_sh3_config.show_overlay) {
        snapshot_current_inputs();
        return 0u;
    }

    uint32_t pad = dinput_pad_menu_mask();
    bool up = dinput_key_down(SDL_SCANCODE_W) || dinput_key_down(SDL_SCANCODE_UP) || ((pad & 1u) != 0u);
    bool down = dinput_key_down(SDL_SCANCODE_S) || dinput_key_down(SDL_SCANCODE_DOWN) || ((pad & 2u) != 0u);
    bool left = dinput_key_down(SDL_SCANCODE_A) || dinput_key_down(SDL_SCANCODE_LEFT) || ((pad & 4u) != 0u);
    bool right = dinput_key_down(SDL_SCANCODE_D) || dinput_key_down(SDL_SCANCODE_RIGHT) || ((pad & 8u) != 0u);
    bool confirm = dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_KP_ENTER)
                || dinput_key_down(SDL_SCANCODE_E) || ((pad & 16u) != 0u);
    bool cancel = dinput_key_down(SDL_SCANCODE_ESCAPE) || dinput_key_down(SDL_SCANCODE_BACKSPACE)
               || ((pad & 32u) != 0u);

    bool up_trig = up && !g_pui.prev_up;
    bool down_trig = down && !g_pui.prev_down;
    bool left_trig = left && !g_pui.prev_left;
    bool right_trig = right && !g_pui.prev_right;
    bool confirm_trig = confirm && !g_pui.prev_confirm;
    bool cancel_trig = cancel && !g_pui.prev_cancel;

    if (up_trig || down_trig) {
        g_pui.repeat_next_ms = now_ms + 360u;
    } else if ((up || down) && now_ms >= g_pui.repeat_next_ms) {
        if (up) up_trig = true;
        else if (down) down_trig = true;
        g_pui.repeat_next_ms = now_ms + 170u;
    }

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool has_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);
    bool lmb_trig = has_mouse && lmb && !g_pui.prev_lmb;
    bool rmb_trig = has_mouse && rmb && !g_pui.prev_rmb;

    if (has_mouse && !g_pui.pointer_mode) {
        if (g_pui.kb_anchor_mx < 0.0f) {
            g_pui.kb_anchor_mx = mx;
            g_pui.kb_anchor_my = my;
        } else {
            float dx = mx - g_pui.kb_anchor_mx;
            float dy = my - g_pui.kb_anchor_my;
            if (dx * dx + dy * dy > 0.000004f) {
                g_pui.pointer_mode = true;
            }
        }
    }

    g_pui.prev_up = up;
    g_pui.prev_down = down;
    g_pui.prev_left = left;
    g_pui.prev_right = right;
    g_pui.prev_confirm = confirm;
    g_pui.prev_cancel = cancel;
    g_pui.prev_lmb = has_mouse && lmb;
    g_pui.prev_rmb = has_mouse && rmb;

    if (g_pui.in_quit_confirm) {
        if (left_trig || up_trig) {
            g_pui.pointer_mode = false;
            if (has_mouse) { g_pui.kb_anchor_mx = mx; g_pui.kb_anchor_my = my; }
            if (g_pui.quit_active_idx != 0) {
                g_pui.quit_selected = 0;
                g_pui.quit_active_idx = 0;
                play_menu_sfx(5u);
            }
        } else if (right_trig || down_trig) {
            g_pui.pointer_mode = false;
            if (has_mouse) { g_pui.kb_anchor_mx = mx; g_pui.kb_anchor_my = my; }
            if (g_pui.quit_active_idx != 1) {
                g_pui.quit_selected = 1;
                g_pui.quit_active_idx = 1;
                play_menu_sfx(4u);
            }
        }

        int hovered_q = -1;
        if (has_mouse) {
            for (int i = 0; i < 2; i++) {
                if (point_in_rect(mx, my, g_pui.quit_rects[i])) {
                    hovered_q = i;
                    break;
                }
            }
            if (g_pui.pointer_mode) {
                if (hovered_q != g_pui.quit_active_idx) {
                    if (hovered_q >= 0) {
                        play_menu_sfx(hovered_q == 0 ? 5u : 4u);
                        g_pui.quit_selected = hovered_q;
                    }
                    g_pui.quit_active_idx = hovered_q;
                }
            }
        }
        MEM32(0x00BCC214u) = static_cast<uint32_t>(g_pui.quit_selected);

        if (cancel_trig || rmb_trig) {
            play_menu_sfx(0x0Bu);
            g_pui.in_quit_confirm = false;
            g_pui.sub_change_ms = now_ms;
            MEM32(0x00BCC20Cu) = 1u;
            return 0u;
        }

        if (lmb_trig && hovered_q >= 0) {
            g_pui.quit_selected = hovered_q;
            g_pui.quit_active_idx = hovered_q;
            confirm_trig = true;
        }
        if (confirm_trig) {
            int choice = (g_pui.quit_active_idx >= 0) ? g_pui.quit_active_idx : g_pui.quit_selected;
            if (choice == 0) {
                play_menu_sfx(0x0Au);
                g_pui.pending_action = PAUSE_QUIT;
                g_pui.action_fade_ms = now_ms;
                return 0u;
            } else {
                play_menu_sfx(0x0Bu);
                g_pui.in_quit_confirm = false;
                g_pui.sub_change_ms = now_ms;
                MEM32(0x00BCC20Cu) = 1u;
                return 0u;
            }
        }
        return 0u;
    }

    if (!item_enabled(g_pui.selected)) {
        g_pui.selected = PAUSE_RESUME;
    }
    if (g_pui.active_idx >= 0 && !item_enabled(g_pui.active_idx)) {
        g_pui.active_idx = g_pui.pointer_mode ? -1 : PAUSE_RESUME;
    }

    if (up_trig) {
        g_pui.pointer_mode = false;
        if (has_mouse) { g_pui.kb_anchor_mx = mx; g_pui.kb_anchor_my = my; }
        int next = (g_pui.active_idx < 0) ? g_pui.selected : find_next_enabled(g_pui.selected, -1);
        g_pui.selected = next;
        g_pui.active_idx = next;
        play_menu_sfx(6u);
    } else if (down_trig) {
        g_pui.pointer_mode = false;
        if (has_mouse) { g_pui.kb_anchor_mx = mx; g_pui.kb_anchor_my = my; }
        int next = (g_pui.active_idx < 0) ? g_pui.selected : find_next_enabled(g_pui.selected, +1);
        g_pui.selected = next;
        g_pui.active_idx = next;
        play_menu_sfx(7u);
    }

    int hovered = -1;
    if (has_mouse) {
        for (int i = 0; i < PAUSE_COUNT; i++) {
            if (point_in_rect(mx, my, g_pui.item_rects[i])) {
                hovered = i;
                break;
            }
        }
        if (g_pui.pointer_mode) {
            int target_active = (hovered >= 0 && item_enabled(hovered)) ? hovered : -1;
            if (target_active != g_pui.active_idx) {
                if (target_active >= 0) {
                    int prev = (g_pui.active_idx >= 0) ? g_pui.active_idx : g_pui.selected;
                    play_menu_sfx(target_active < prev ? 6u : 7u);
                    g_pui.selected = target_active;
                }
                g_pui.active_idx = target_active;
            }
        }
    }

    if (cancel_trig) {
        play_menu_sfx(0x0Bu);
        return execute_pause_action(PAUSE_RESUME);
    }

    if (lmb_trig && hovered >= 0 && item_enabled(hovered)) {
        g_pui.selected = hovered;
        g_pui.active_idx = hovered;
        play_menu_sfx(0x0Au);
        return execute_pause_action(hovered);
    }

    if (confirm_trig) {
        int act = (g_pui.active_idx >= 0) ? g_pui.active_idx : g_pui.selected;
        if (item_enabled(act)) {
            play_menu_sfx(0x0Au);
            return execute_pause_action(act);
        }
    }

    return 0u;
}

void modern_render_pause_menu(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_pause_menu_active() || !g_pui.initialized) return;

    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    const ImGuiIO &io = ImGui::GetIO();
    const float disp_w = (io.DisplaySize.x > 1.0f) ? io.DisplaySize.x : vp_w;
    const float disp_h = (io.DisplaySize.y > 1.0f) ? io.DisplaySize.y : vp_h;

    ImFont *serif = d3d12_get_serif_font();
    ImFont *sans = d3d12_get_sans_font();
    if (!serif) serif = ImGui::GetFont();
    if (!sans) sans = ImGui::GetFont();

    Uint64 now_ms = SDL_GetTicks();
    float dt = (g_pui.last_render_ms > 0u) ? static_cast<float>(now_ms - g_pui.last_render_ms) * 0.001f : 0.016f;
    dt = clamp_f(dt, 0.001f, 0.1f);
    g_pui.last_render_ms = now_ms;

    float elapsed = static_cast<float>(now_ms - g_pui.open_ms) * 0.001f;
    float blur_t = compute_blur_factor(now_ms);
    float ui_fade = compute_ui_fade(now_ms);
    float pause_out_black = 0.0f;
    if (g_pui.pending_action >= 0) {
        float a_el = static_cast<float>(now_ms - g_pui.action_fade_ms) * 0.001f;
        if (g_pui.pending_action == PAUSE_INVENTORY) {
            ui_fade *= (1.0f - ease_out_cubic(clamp_f(a_el / 0.15f, 0.0f, 1.0f)));
        } else {
            pause_out_black = ease_in_out_cubic(clamp_f(a_el / 0.21f, 0.0f, 1.0f));
        }
    }
    float pulse = 0.94f + 0.06f * sinf(elapsed * 1.65f);

    float hover_rate = 1.0f - expf(-8.0f * dt);
    for (int i = 0; i < PAUSE_COUNT; i++) {
        float target = (i == g_pui.active_idx && item_enabled(i)) ? 1.0f : 0.0f;
        g_pui.item_glow[i] += (target - g_pui.item_glow[i]) * hover_rate;
        if (g_pui.item_glow[i] < 0.002f && target == 0.0f) g_pui.item_glow[i] = 0.0f;
    }
    for (int i = 0; i < 2; i++) {
        float target = (i == g_pui.quit_active_idx) ? 1.0f : 0.0f;
        g_pui.quit_glow[i] += (target - g_pui.quit_glow[i]) * hover_rate;
        if (g_pui.quit_glow[i] < 0.002f && target == 0.0f) g_pui.quit_glow[i] = 0.0f;
    }

    const float scale = clamp_f(vp_h / 1080.0f, 0.55f, 2.2f);
    const float cx = vp_x + vp_w * 0.50f;

    if (blur_t > 0.005f) {
        draw_smooth_radial_glow(dl, cx, vp_y + vp_h * 0.48f, vp_w * 0.38f, vp_h * 0.46f,
                                8, 3, 2, static_cast<int>(108.0f * blur_t));
        ImU32 bot_0 = IM_COL32(5, 2, 2, 0);
        ImU32 bot_1 = IM_COL32(4, 2, 2, static_cast<int>(125.0f * blur_t));
        dl->AddRectFilledMultiColor(ImVec2(vp_x, vp_y + vp_h * 0.86f),
                                    ImVec2(vp_x + vp_w, vp_y + vp_h),
                                    bot_0, bot_0, bot_1, bot_1);
    }

    if (ui_fade > 0.005f) {
        uint32_t lw_px = 0, lh_px = 0;
        uint64_t logo_tex = d3d12_get_pause_logo_tex(&lw_px, &lh_px);
        float logo_alpha = ui_fade * (g_pui.in_quit_confirm ? 0.80f : 1.0f);
        float logo_cy = vp_y + vp_h * 0.212f;

        if (logo_tex != 0ull && lw_px > 0u && lh_px > 0u) {
            float aspect = static_cast<float>(lw_px) / static_cast<float>(lh_px);
            float draw_h = vp_h * 0.146f;
            float draw_w = draw_h * aspect;
            if (draw_w > vp_w * 0.44f) {
                draw_w = vp_w * 0.44f;
                draw_h = draw_w / aspect;
            }
            float lx0 = cx - draw_w * 0.5f;
            float ly0 = logo_cy - draw_h * 0.5f;
            float lx1 = cx + draw_w * 0.5f;
            float ly1 = logo_cy + draw_h * 0.5f;

            ImTextureID tid = static_cast<ImTextureID>(logo_tex);
            ImU32 shd_far  = IM_COL32(0, 0, 0, static_cast<int>(115.0f * logo_alpha));
            ImU32 shd_near = IM_COL32(0, 0, 0, static_cast<int>(175.0f * logo_alpha));
            ImU32 col_logo = IM_COL32(252, 249, 244, static_cast<int>(255.0f * logo_alpha));

            dl->AddImage(tid, ImVec2(lx0 + 2.5f * scale, ly0 + 6.5f * scale),
                         ImVec2(lx1 + 2.5f * scale, ly1 + 6.5f * scale),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), shd_far);
            dl->AddImage(tid, ImVec2(lx0, ly0 + 3.0f * scale),
                         ImVec2(lx1, ly1 + 3.0f * scale),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), shd_near);
            dl->AddImage(tid, ImVec2(lx0, ly0), ImVec2(lx1, ly1),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col_logo);
        } else {
            draw_tracked_text_centered(dl, serif, 44.0f * scale, cx, logo_cy - 24.0f * scale, 5.0f * scale,
                                       IM_COL32(248, 242, 232, static_cast<int>(255.0f * logo_alpha)),
                                       IM_COL32(0, 0, 0, static_cast<int>(220.0f * logo_alpha)),
                                       2.5f * scale, "SILENT HILL 3: DEFINITIVE EDITION");
        }
    }

    float sub_t = ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_pui.sub_change_ms) * 0.001f / 0.28f, 0.0f, 1.0f));
    float body_alpha = ui_fade * sub_t;

    if (g_pui.in_quit_confirm) {
        static const char *kQuitLabels[2] = {"Yes", "No"};
        float choice_sz = 46.0f * scale;
        float choice_track = 2.4f * scale;
        float choice_cy = vp_y + vp_h * 0.545f;
        float xs[2] = {cx - 98.0f * scale, cx + 98.0f * scale};

        for (int i = 0; i < 2; i++) {
            float hw = 74.0f * scale;
            float hh = 34.0f * scale;
            g_pui.quit_rects[i] = {
                (xs[i] - hw) / disp_w, (choice_cy - hh) / disp_h,
                (xs[i] + hw) / disp_w, (choice_cy + hh) / disp_h,
            };
        }

        if (body_alpha > 0.005f) {
            float msg_sz = 34.0f * scale;
            float msg_y = vp_y + vp_h * 0.415f;
            draw_tracked_text_centered(dl, serif, msg_sz, cx, msg_y, 1.8f * scale,
                                       IM_COL32(230, 222, 210, static_cast<int>(242.0f * body_alpha)),
                                       IM_COL32(0, 0, 0, static_cast<int>(215.0f * body_alpha)),
                                       1.8f * scale, "Exit the game?");

            for (int i = 0; i < 2; i++) {
                float g = g_pui.quit_glow[i];
                if (g > 0.005f) {
                    float tw = measure_tracked_text(serif, choice_sz, choice_track, kQuitLabels[i]);
                    float gw = std::max(tw * 0.5f + 92.0f * scale, 138.0f * scale);
                    draw_smooth_radial_glow(dl, xs[i], choice_cy, gw, 42.0f * scale,
                                            162, 34, 24, static_cast<int>(188.0f * body_alpha * g * pulse));
                }
                int tr = static_cast<int>(218.0f + (254.0f - 218.0f) * g);
                int tg = static_cast<int>(211.0f + (248.0f - 211.0f) * g);
                int tb = static_cast<int>(200.0f + (239.0f - 200.0f) * g);
                int ta = static_cast<int>((226.0f + (255.0f - 226.0f) * g) * body_alpha);
                ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((205.0f + 35.0f * g) * body_alpha));
                draw_tracked_text_centered(dl, serif, choice_sz, xs[i], choice_cy - choice_sz * 0.52f,
                                           choice_track, IM_COL32(tr, tg, tb, ta), shd, 2.0f * scale, kQuitLabels[i]);
            }
        }
    } else {
        const float item_sz = 47.0f * scale;
        const float item_track = 2.2f * scale;
        const float first_cy = vp_y + vp_h * 0.368f;
        const float row_step = vp_h * 0.0665f;

        for (int i = 0; i < PAUSE_COUNT; i++) {
            float row_cy = first_cy + static_cast<float>(i) * row_step;
            float tw = measure_tracked_text(serif, item_sz, item_track, kPauseLabels[i]);
            float hit_hw = std::max(tw * 0.5f + 42.0f * scale, 112.0f * scale);
            float hit_hh = row_step * 0.46f;
            g_pui.item_rects[i] = {
                (cx - hit_hw) / disp_w, (row_cy - hit_hh) / disp_h,
                (cx + hit_hw) / disp_w, (row_cy + hit_hh) / disp_h,
            };

            if (body_alpha <= 0.005f) continue;

            bool en = item_enabled(i);
            float g = en ? g_pui.item_glow[i] : 0.0f;

            if (g > 0.005f) {
                float gw = std::max(tw * 0.5f + 128.0f * scale, 198.0f * scale);
                float gh = 45.0f * scale;
                draw_smooth_radial_glow(dl, cx, row_cy, gw, gh,
                                        162, 34, 24, static_cast<int>(186.0f * body_alpha * g * pulse));
            }

            ImU32 col;
            ImU32 shd;
            if (!en) {
                col = IM_COL32(126, 119, 112, static_cast<int>(115.0f * body_alpha));
                shd = IM_COL32(0, 0, 0, static_cast<int>(110.0f * body_alpha));
            } else {
                int tr = static_cast<int>(218.0f + (254.0f - 218.0f) * g);
                int tg = static_cast<int>(211.0f + (248.0f - 211.0f) * g);
                int tb = static_cast<int>(200.0f + (239.0f - 200.0f) * g);
                int ta = static_cast<int>((228.0f + (255.0f - 228.0f) * g) * body_alpha);
                col = IM_COL32(tr, tg, tb, ta);
                shd = IM_COL32(0, 0, 0, static_cast<int>((208.0f + 34.0f * g) * body_alpha));
            }

            if (g > 0.02f && en) {
                draw_tracked_text_centered(dl, serif, item_sz, cx, row_cy - item_sz * 0.52f, item_track,
                                           IM_COL32(190, 56, 42, static_cast<int>(52.0f * body_alpha * g * pulse)),
                                           0, 0.0f, kPauseLabels[i]);
            }
            draw_tracked_text_centered(dl, serif, item_sz, cx, row_cy - item_sz * 0.52f,
                                       item_track, col, shd, 2.0f * scale, kPauseLabels[i]);
        }
    }

    if (ui_fade > 0.005f) {
        const char *esc_act = g_pui.in_quit_confirm ? "Back" : "Resume";
        const char *ent_act = g_pui.in_quit_confirm ? "Confirm" : "Select";
        float w1 = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, esc_act);
        float w2 = measure_arrow_keycap_prompt(sans, serif, scale, "Navigate");
        float w3 = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, ent_act);
        float gap = 30.0f * scale;
        float total_w = w1 + gap + w2 + gap + w3;
        float bar_x = cx - total_w * 0.5f;
        float bar_cy = vp_y + vp_h * 0.935f;

        float next_x = bar_x;
        draw_role_prompt(dl, sans, serif, next_x, bar_cy, scale, ui_fade, PROMPT_ROLE_CANCEL, esc_act, &next_x);
        draw_arrow_keycap_prompt(dl, sans, serif, next_x + gap, bar_cy, scale, ui_fade,
                                 g_pui.in_quit_confirm, "Navigate", &next_x);
        draw_role_prompt(dl, sans, serif, next_x + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_CONFIRM, ent_act, nullptr);
    }

    if (pause_out_black > 0.004f) {
        dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                          IM_COL32(0, 0, 0, static_cast<int>(pause_out_black * 255.0f + 0.5f)));
    }
}

namespace {

struct InvCachedSnap {
    bool valid = false;
    uint32_t focus_row = 1;
    uint32_t active_cat = 1;
    uint32_t top_tab = 0;
    uint32_t cmd_sel = 0;
    uint32_t cmd_cnt = 0;
    bool in_combine = false;
    uint32_t cat_counts[3] = {};
    uint32_t item_id = 0;

    char tab_labels[4][64] = {"STATUS", "MAPS", "MEMOS", "OPTIONS"};
    char cat_labels[3][64] = {"ITEMS", "WEAPONS", "SUPPLIES"};
    char combine_label[64] = "COMBINE";
    char status_label[64] = {};

    char cmd_labels[8][64] = {};
    bool cmd_enabled[8] = {};

    char item_name[128] = {};
    char item_desc[512] = {};
    bool has_override_msg = false;

    bool radio_meter_visible = false;
    uint32_t radio_vol_cur = 0;
    uint32_t radio_vol_max = 10;
    bool radio_is_on = false;
};

struct InvUiState {
    bool active = false;
    int last_tick_frame = -1000;
    Uint64 open_ms = 0;
    Uint64 last_render_ms = 0;
    bool opened_from_pause = false;

    bool cmd_visible = false;
    bool cmd_focused = false;
    bool is_examine = false;
    bool is_radio_vol = false;
    bool prev_cmd_visible = false;
    bool prev_is_examine = false;
    bool prev_is_radio_vol = false;
    uint32_t focused_item_id = 0;
    bool radio_meter_seen = false;
    uint32_t radio_meter_cur = 0;
    uint32_t radio_meter_max = 10;

    InvCachedSnap snap;

    float tab_glow[4] = {};
    float cat_glow[3] = {};
    float cmd_glow[8] = {};
    float examine_fade = 0.0f;

    bool pointer_mode = false;
    float kb_anchor_mx = -1.0f;
    float kb_anchor_my = -1.0f;
    int hover_tab = -1;
    int hover_cat = -1;
    int hover_cmd = -1;
    bool prev_lmb = false;
    bool prev_rmb = false;
    bool prev_pad_lb = false;
    bool prev_pad_rb = false;

    bool nav_prev_dec[2] = {};
    bool nav_prev_inc[2] = {};
    Uint64 nav_repeat_ms[2] = {};
    int nav_last_frame[2] = {-1000, -1000};

    int pending_cmd_exec = -1;
    int pending_cmd_ttl = 0;
    int pending_tab_confirm = -1;
    int pending_cat_click = -1;
    int pending_scroll_dir = 0;
    bool pending_open_cmd = false;
    bool pending_cancel_cmd = false;
    bool pending_examine_advance = false;
    bool pending_radio_confirm = false;

    NormRect tab_rects[4] = {};
    NormRect cat_rects[3] = {};
    NormRect cmd_rects[8] = {};
    int cmd_rect_count = 0;
    NormRect radio_meter_rect = {};
    bool radio_meter_rect_valid = false;
    NormRect item_center_rect = {0.43f, 0.24f, 0.59f, 0.58f};
    NormRect item_left_rect   = {0.25f, 0.24f, 0.43f, 0.58f};
    NormRect item_right_rect  = {0.59f, 0.22f, 0.86f, 0.53f};
};

static InvUiState g_inv;

struct InvGuestGuard {
    uint32_t eax, ebx, ecx, edx, esi, edi, ebp, seh_ebp;
    double fp[8];
    uint32_t fp_top, fp_cc;
    int fp_cmp, df;
    InvGuestGuard() {
        eax = g_eax; ebx = g_ebx; ecx = g_ecx; edx = g_edx;
        esi = g_esi; edi = g_edi; ebp = g_ebp; seh_ebp = g_seh_ebp;
        memcpy(fp, g_fp_stack, sizeof(fp));
        fp_top = g_fp_top; fp_cmp = g_fp_cmp; fp_cc = g_fp_cc; df = g_df;
    }
    ~InvGuestGuard() {
        g_eax = eax; g_ebx = ebx; g_ecx = ecx; g_edx = edx;
        g_esi = esi; g_edi = edi; g_ebp = ebp; g_seh_ebp = seh_ebp;
        memcpy(g_fp_stack, fp, sizeof(fp));
        g_fp_top = fp_top; g_fp_cmp = fp_cmp; g_fp_cc = fp_cc; g_df = df;
    }
};

static bool valid_guest_ptr(uint32_t va) {
    return va >= 0x00400000u && va < 0xF0000000u;
}

static uint32_t inv_ctx_va(void) {
    uint32_t va = MEM32(0x00BCC074u);
    return valid_guest_ptr(va) ? va : 0u;
}

static bool decode_sh3_inv_string(uint32_t ctx, uint32_t str_id, char *out_buf, size_t out_cap, bool to_upper = false) {
    if (!out_buf || out_cap == 0) return false;
    out_buf[0] = '\0';
    if (!ctx || str_id == 0xFFFFu || str_id == 0xFFFFFFFFu) return false;

    uint32_t tbl_va = (str_id < 0x400u) ? MEM32(ctx + 0x124u) : MEM32(ctx + 0x128u);
    uint32_t idx    = (str_id < 0x400u) ? str_id : (str_id - 0x400u);
    if (!valid_guest_ptr(tbl_va)) return false;

    uint16_t count = MEM16(tbl_va);
    if (idx >= count) return false;
    uint16_t off = MEM16(tbl_va + 2u + idx * 2u);
    uint32_t p = tbl_va + static_cast<uint32_t>(off) * 2u;
    if (!valid_guest_ptr(p)) return false;

    bool byte_mode = false;
    uint32_t saved_p = 0u;
    bool saved_byte_mode = false;
    bool in_macro = false;

    size_t pos = 0;
    for (int guard = 0; guard < 1024 && pos + 4 < out_cap; guard++) {
        if (!valid_guest_ptr(p)) break;
        uint16_t g = 0u;
        if (byte_mode) {
            uint8_t b = MEM8(p++);
            if (b == 0xE0u) {
                uint8_t lo = MEM8(p++);
                uint8_t hi = MEM8(p++);
                g = static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
            } else if (b > 0xE0u) {
                uint8_t lo = MEM8(p++);
                g = static_cast<uint16_t>((static_cast<uint16_t>(b) << 8) | lo);
            } else {
                g = b;
            }
        } else {
            g = MEM16(p);
            p += 2u;
        }

        if (g == 0xFFFFu) {
            if (in_macro) {
                p = saved_p;
                byte_mode = saved_byte_mode;
                in_macro = false;
                continue;
            }
            break;
        }
        if (g == 0x8000u) {
            byte_mode = true;
            continue;
        }
        if (g >= 0xFFE0u && g <= 0xFFE9u && !in_macro) {
            saved_p = p;
            saved_byte_mode = byte_mode;
            in_macro = true;
            p = 0x070C9CBEu + static_cast<uint32_t>(g - 0xFFE0u) * 128u;
            byte_mode = false;
            continue;
        }
        if (g == 0xFFFDu) {
            out_buf[pos++] = '\n';
            continue;
        }
        if (g == 0xFFFEu || g == 0x0000u) {
            out_buf[pos++] = ' ';
            continue;
        }
        if (g >= 0x8000u) {
            continue;
        }
        if (g < 0x00E0u) {
            uint8_t ch = static_cast<uint8_t>(g + 0x20u);
            if (ch < 0x80u) {
                if (to_upper && ch >= 'a' && ch <= 'z') ch = static_cast<uint8_t>(ch - 'a' + 'A');
                out_buf[pos++] = static_cast<char>(ch);
            } else {
                out_buf[pos++] = static_cast<char>(0xC0u | (ch >> 6));
                out_buf[pos++] = static_cast<char>(0x80u | (ch & 0x3Fu));
            }
        }
    }
    while (pos > 0 && (out_buf[pos - 1] == ' ' || out_buf[pos - 1] == '\n' || out_buf[pos - 1] == '\r')) {
        pos--;
    }
    out_buf[pos] = '\0';
    return pos > 0;
}

static uint32_t map_cmd_to_str_id(uint32_t raw_cmd, uint32_t item_id, bool *out_enabled, const char **out_fallback) {
    bool enabled = (raw_cmd <= 15u);
    uint32_t c = enabled ? raw_cmd : (raw_cmd - 15u);
    if (out_enabled) *out_enabled = enabled;

    static const uint32_t kCmdStr[15] = {
        0xFFFFu,
        0x00FFu,
        0x00FFu,
        0x010Du,
        0x010Du,
        0x0102u,
        0x0101u,
        0x0105u,
        0x0105u,
        0x0105u,
        0x0100u,
        0x0106u,
        0x0107u,
        0x0106u,
        0x0107u,
    };
    static const char *kCmdFallback[15] = {
        "", "Use", "Use", "Combine", "Combine", "Power Switch", "Volume",
        "Reload", "Reload", "Reload", "Examine", "Equip", "Unequip", "Equip", "Unequip",
    };
    if (c >= 15u) {
        if (out_fallback) *out_fallback = "Examine";
        return 0xFFFFu;
    }
    if (c == 5u && item_id != 0x1Fu && item_id != 0x22u) {
        InvGuestGuard g;
        uint32_t eq = guest_call(0x00497420u, 1, &item_id, 0);
        if (out_fallback) *out_fallback = (eq != 0u) ? "Unequip" : "Equip";
        return (eq != 0u) ? 0x0107u : 0x0106u;
    }
    if (out_fallback) *out_fallback = kCmdFallback[c];
    return kCmdStr[c];
}

static void draw_tracked_text_left(ImDrawList *dl, ImFont *font, float font_size,
                                   float x, float top_y, float tracking,
                                   ImU32 col, ImU32 shadow_col, float shadow_off,
                                   const char *text) {
    if (!font || !text || !*text) return;
    float px = floorf(x + 0.5f);
    float py = floorf(top_y + 0.5f);
    for (const char *p = text; *p; ) {
        const char *next = p + 1;
        unsigned char c0 = static_cast<unsigned char>(*p);
        if ((c0 & 0xE0u) == 0xC0u && p[1]) next = p + 2;
        else if ((c0 & 0xF0u) == 0xE0u && p[1] && p[2]) next = p + 3;

        ImVec2 csz = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, p, next);
        if ((shadow_col >> 24) != 0u) {
            dl->AddText(font, font_size, ImVec2(px + shadow_off, py + shadow_off * 1.15f), shadow_col, p, next);
            dl->AddText(font, font_size, ImVec2(px - shadow_off * 0.40f, py + shadow_off * 0.55f),
                        (shadow_col & 0x00FFFFFFu) | (((shadow_col >> 24) / 2u) << 24), p, next);
        }
        dl->AddText(font, font_size, ImVec2(px, py), col, p, next);
        px += csz.x + tracking;
        p = next;
    }
}

static float measure_tracked_text_utf8(ImFont *font, float font_size, float tracking, const char *text) {
    if (!font || !text || !*text) return 0.0f;
    float w = 0.0f;
    int n = 0;
    for (const char *p = text; *p; ) {
        const char *next = p + 1;
        unsigned char c0 = static_cast<unsigned char>(*p);
        if ((c0 & 0xE0u) == 0xC0u && p[1]) next = p + 2;
        else if ((c0 & 0xF0u) == 0xE0u && p[1] && p[2]) next = p + 3;
        ImVec2 csz = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, p, next);
        w += csz.x;
        n++;
        p = next;
    }
    if (n > 1) w += tracking * static_cast<float>(n - 1);
    return w;
}

static void draw_multiline_centered(ImDrawList *dl, ImFont *font, float font_size,
                                    float cx, float top_y, float line_step,
                                    ImU32 col, ImU32 shadow_col, float shadow_off,
                                    const char *text) {
    if (!font || !text || !*text) return;
    const char *line = text;
    float y = top_y;
    while (*line) {
        const char *nl = strchr(line, '\n');
        const char *end = nl ? nl : (line + strlen(line));
        while (line < end && *line == ' ') line++;
        while (end > line && end[-1] == ' ') end--;
        if (end > line) {
            ImVec2 sz = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, line, end);
            float x = floorf(cx - sz.x * 0.5f + 0.5f);
            float py = floorf(y + 0.5f);
            if ((shadow_col >> 24) != 0u) {
                dl->AddText(font, font_size, ImVec2(x + shadow_off, py + shadow_off * 1.15f), shadow_col, line, end);
                dl->AddText(font, font_size, ImVec2(x - shadow_off * 0.4f, py + shadow_off * 0.55f),
                            (shadow_col & 0x00FFFFFFu) | (((shadow_col >> 24) / 2u) << 24), line, end);
            }
            dl->AddText(font, font_size, ImVec2(x, py), col, line, end);
        }
        y += line_step;
        if (!nl) break;
        line = nl + 1;
    }
}

static float read_heather_hp_norm(void) {
    uint32_t h = MEM32(0x0712C100u);
    if (!valid_guest_ptr(h)) return 1.0f;
    float hp = MEMF(h + 0x188u);
    if (!std::isfinite(hp)) return 1.0f;
    return clamp_f(hp / 100.0f, 0.0f, 1.0f);
}

static uint32_t read_focused_item_from_ctx(uint32_t ctx) {
    if (!ctx) return 0u;
    uint32_t cat = MEM32(ctx + 0x8Cu);
    if (cat < 1u || cat > 3u) cat = 1u;
    uint32_t cnt = MEM32(ctx + 0xD0u + cat * 8u);
    uint32_t arr = MEM32(ctx + 0xD4u + cat * 8u);
    uint32_t idx = MEM32(ctx + 0x94u + cat * 4u);
    if (cnt == 0u || !valid_guest_ptr(arr)) return 0u;
    if (idx >= cnt) idx = 0u;
    return MEM32(arr + idx * 4u);
}

static bool any_inv_key_nav_down(void) {
    uint32_t pad = dinput_pad_menu_mask();
    return dinput_key_down(SDL_SCANCODE_W) || dinput_key_down(SDL_SCANCODE_S)
        || dinput_key_down(SDL_SCANCODE_A) || dinput_key_down(SDL_SCANCODE_D)
        || dinput_key_down(SDL_SCANCODE_UP) || dinput_key_down(SDL_SCANCODE_DOWN)
        || dinput_key_down(SDL_SCANCODE_LEFT) || dinput_key_down(SDL_SCANCODE_RIGHT)
        || dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_KP_ENTER)
        || ((pad & 0xFFu) != 0u);
}

static void refresh_inv_snapshot(uint32_t ctx) {
    InvCachedSnap &s = g_inv.snap;
    if (!ctx) {
        s.valid = false;
        return;
    }

    s.valid = true;
    s.focus_row = MEM32(ctx + 0x84u);
    s.active_cat = MEM32(ctx + 0x8Cu);
    if (s.active_cat < 1u || s.active_cat > 3u) s.active_cat = 1u;
    s.top_tab = MEM32(ctx + 0x94u);
    if (s.top_tab > 2u) s.top_tab = 0u;
    s.cmd_sel = MEM32(ctx + 0xA4u);
    s.cmd_cnt = std::min<uint32_t>(static_cast<uint32_t>(MEM32(ctx + 0xF0u)), 8u);
    uint32_t cmd_arr = MEM32(ctx + 0xF4u);
    s.in_combine = (MEM32(ctx + 0xC8Cu) > 0u);
    for (int i = 0; i < 3; i++) {
        s.cat_counts[i] = MEM32(ctx + 0xA8u + static_cast<uint32_t>(i + 1) * 4u);
    }

    uint32_t item_id = g_inv.focused_item_id ? g_inv.focused_item_id : read_focused_item_from_ctx(ctx);
    s.item_id = item_id;

    static const uint32_t kTabStrIds[4] = {0x010Au, 265u, 264u, 276u};
    static const char *kTabFallbacks[4] = {"STATUS", "MAPS", "MEMOS", "OPTIONS"};
    for (int i = 0; i < 4; i++) {
        if (!decode_sh3_inv_string(ctx, kTabStrIds[i], s.tab_labels[i], sizeof(s.tab_labels[i]), true)) {
            snprintf(s.tab_labels[i], sizeof(s.tab_labels[i]), "%s", kTabFallbacks[i]);
        }
    }

    static const uint32_t kCatStrIds[3] = {271u, 270u, 272u};
    static const char *kCatFallbacks[3] = {"ITEMS", "WEAPONS", "SUPPLIES"};
    for (int i = 0; i < 3; i++) {
        if (!decode_sh3_inv_string(ctx, kCatStrIds[i], s.cat_labels[i], sizeof(s.cat_labels[i]), true)) {
            snprintf(s.cat_labels[i], sizeof(s.cat_labels[i]), "%s", kCatFallbacks[i]);
        }
    }
    if (!decode_sh3_inv_string(ctx, 0x010Du, s.combine_label, sizeof(s.combine_label), true)) {
        snprintf(s.combine_label, sizeof(s.combine_label), "COMBINE");
    }

    s.status_label[0] = '\0';
    s.radio_meter_visible = false;
    s.radio_is_on = false;
    if (item_id != 0u) {
        if (item_id == 0x1Fu || item_id == 0x22u) {
            InvGuestGuard g;
            uint32_t on = guest_call(0x00497420u, 1, &item_id, 0);
            if (!decode_sh3_inv_string(ctx, on ? 0x0103u : 0x0104u, s.status_label, sizeof(s.status_label), false)) {
                snprintf(s.status_label, sizeof(s.status_label), "%s", on ? "On" : "Off");
            }
            if (item_id == 0x1Fu) {
                s.radio_is_on = (on != 0u);
                uint32_t vmax = MEM32(ctx + 0xC4u);
                if (vmax == 0u || vmax > 24u) vmax = g_inv.radio_meter_max ? g_inv.radio_meter_max : 10u;
                uint32_t vcur = g_inv.is_radio_vol ? MEM32(ctx + 0xCCu) : MEM32(ctx + 0xC8u);
                if (g_inv.radio_meter_seen && g_inv.radio_meter_max > 0u && g_inv.radio_meter_max <= 24u) {
                    vmax = g_inv.radio_meter_max;
                    vcur = g_inv.radio_meter_cur;
                }
                if (vcur > vmax) vcur = vmax;
                s.radio_meter_visible = (g_inv.radio_meter_seen || g_inv.is_radio_vol);
                s.radio_vol_cur = vcur;
                s.radio_vol_max = vmax;
            }
        } else {
            InvGuestGuard g;
            uint32_t eq = (guest_call(0x004973A0u, 0, nullptr, 0) == item_id)
                       || (guest_call(0x004973B0u, 0, nullptr, 0) == item_id)
                       || (guest_call(0x00497420u, 1, &item_id, 0) != 0u);
            uint32_t qty = guest_call(0x00496A80u, 1, &item_id, 0);
            uint32_t flags = guest_call(0x005EB210u, 1, &item_id, 0);
            bool is_unique = ((flags & 0x0400u) != 0u);
            if (eq != 0u && !is_unique && qty > 0u) {
                snprintf(s.status_label, sizeof(s.status_label), "Equipped  (%u)", qty);
            } else if (eq != 0u) {
                snprintf(s.status_label, sizeof(s.status_label), "Equipped");
            } else if (!is_unique && qty > 0u) {
                snprintf(s.status_label, sizeof(s.status_label), "x%u", qty);
            }
        }
    }

    for (uint32_t i = 0; i < 8u; i++) {
        s.cmd_labels[i][0] = '\0';
        s.cmd_enabled[i] = false;
    }
    if (item_id != 0u && s.cmd_cnt > 0u && valid_guest_ptr(cmd_arr)) {
        for (uint32_t i = 0; i < s.cmd_cnt && i < 8u; i++) {
            uint32_t raw_cmd = MEM32(cmd_arr + i * 4u);
            bool c_en = false;
            const char *fb = "Examine";
            uint32_t str_id = map_cmd_to_str_id(raw_cmd, item_id, &c_en, &fb);
            s.cmd_enabled[i] = c_en;
            if (!decode_sh3_inv_string(ctx, str_id, s.cmd_labels[i], sizeof(s.cmd_labels[i]), false)) {
                snprintf(s.cmd_labels[i], sizeof(s.cmd_labels[i]), "%s", fb ? fb : "Examine");
            }
        }
    }

    s.item_name[0] = '\0';
    s.item_desc[0] = '\0';
    s.has_override_msg = false;
    if (item_id != 0u) {
        uint32_t name_id = 0xFFFFu, desc_id = 0xFFFFu, extra_id = 0xFFFFu;
        {
            InvGuestGuard g;
            uint32_t p_name = 0x0EC00500u, p_desc = 0x0EC00504u, p_extra = 0x0EC00508u;
            MEM32(p_name) = 0xFFFFu; MEM32(p_desc) = 0xFFFFu; MEM32(p_extra) = 0xFFFFu;
            uint32_t a[4] = {item_id, p_name, p_desc, p_extra};
            guest_call(0x005EB0D0u, 4, a, 0);
            name_id = MEM32(p_name);
            desc_id = MEM32(p_desc);
            extra_id = MEM32(p_extra);
        }
        (void)extra_id;
        decode_sh3_inv_string(ctx, name_id, s.item_name, sizeof(s.item_name), false);
        s.has_override_msg = (MEM32(ctx + 0x118u) != 0u);
        if (s.has_override_msg) {
            uint32_t ov_id = MEM32(ctx + 0x11Cu);
            decode_sh3_inv_string(ctx, ov_id, s.item_desc, sizeof(s.item_desc), false);
        } else {
            decode_sh3_inv_string(ctx, desc_id, s.item_desc, sizeof(s.item_desc), false);
        }
    }

    static bool logged_inv_strings = false;
    if (!logged_inv_strings && getenv("SH3_TEST_DIAG") != nullptr && s.item_name[0] != '\0') {
        logged_inv_strings = true;
        rt_log("INV_STRINGS tabs=[%s|%s|%s|%s] cats=[%s|%s|%s] item=[%s] status=[%s] cmds=[%s|%s|%s] desc=[%.64s]",
               s.tab_labels[0], s.tab_labels[1], s.tab_labels[2], s.tab_labels[3],
               s.cat_labels[0], s.cat_labels[1], s.cat_labels[2],
               s.item_name, s.status_label,
               s.cmd_cnt > 0 ? s.cmd_labels[0] : "",
               s.cmd_cnt > 1 ? s.cmd_labels[1] : "",
               s.cmd_cnt > 2 ? s.cmd_labels[2] : "",
               s.item_desc);
    }
}

static void update_inv_mouse_state(uint32_t ctx) {
    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool have_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);
    bool lmb_edge = (lmb && !g_inv.prev_lmb);
    bool rmb_edge = (rmb && !g_inv.prev_rmb);
    g_inv.prev_lmb = lmb;
    g_inv.prev_rmb = rmb;

    if (g_inv.pending_cmd_ttl > 0) {
        g_inv.pending_cmd_ttl--;
        if (g_inv.pending_cmd_ttl == 0) {
            g_inv.pending_cmd_exec = -1;
        }
    }

    {
        uint32_t pad = dinput_pad_menu_mask();
        bool lb_now = (pad & 64u) != 0u;
        bool rb_now = (pad & 128u) != 0u;
        bool lb_edge = lb_now && !g_inv.prev_pad_lb;
        bool rb_edge = rb_now && !g_inv.prev_pad_rb;
        g_inv.prev_pad_lb = lb_now;
        g_inv.prev_pad_rb = rb_now;
        if ((lb_edge || rb_edge) && ctx && !g_sh3_config.show_overlay &&
            !g_inv.prev_is_examine && !g_inv.prev_is_radio_vol) {
            uint32_t cur_cat = MEM32(ctx + 0x8Cu);
            if (cur_cat < 1u || cur_cat > 3u) cur_cat = 1u;
            uint32_t next_cat = rb_edge ? ((cur_cat % 3u) + 1u) : (((cur_cat + 1u) % 3u) + 1u);
            if (g_inv.prev_cmd_visible) {
                g_inv.pending_cancel_cmd = true;
            }
            g_inv.pending_cmd_exec = -1;
            g_inv.pending_cmd_ttl = 0;
            g_inv.pending_cat_click = static_cast<int>(next_cat);
        }
    }

    if (any_inv_key_nav_down()) {
        g_inv.pointer_mode = false;
        g_inv.hover_tab = -1;
        g_inv.hover_cat = -1;
        g_inv.hover_cmd = -1;
        if (have_mouse) {
            g_inv.kb_anchor_mx = mx;
            g_inv.kb_anchor_my = my;
        }
        return;
    }

    if (!have_mouse || g_sh3_config.show_overlay) {
        g_inv.hover_tab = -1;
        g_inv.hover_cat = -1;
        g_inv.hover_cmd = -1;
        return;
    }

    if (g_inv.prev_is_examine) {
        g_inv.hover_tab = -1;
        g_inv.hover_cat = -1;
        g_inv.hover_cmd = -1;
        if (rmb_edge) {
            g_inv.pending_cancel_cmd = true;
            g_inv.pending_examine_advance = false;
        } else if (lmb_edge) {
            g_inv.pending_examine_advance = true;
        }
        return;
    }

    if (g_inv.prev_is_radio_vol) {
        g_inv.hover_tab = -1;
        g_inv.hover_cat = -1;
        g_inv.hover_cmd = -1;
        if (rmb_edge) {
            g_inv.pending_cancel_cmd = true;
            g_inv.pending_radio_confirm = false;
            return;
        }
        if (ctx && g_inv.radio_meter_rect_valid && point_in_rect(mx, my, g_inv.radio_meter_rect)) {
            if (lmb) {
                float w = std::max(g_inv.radio_meter_rect.x1 - g_inv.radio_meter_rect.x0, 0.001f);
                float frac = clamp_f((mx - g_inv.radio_meter_rect.x0) / w, 0.0f, 1.0f);
                uint32_t vmin = MEM32(ctx + 0xBCu);
                uint32_t vmax = MEM32(ctx + 0xC4u);
                if (vmax == 0u || vmax > 24u) vmax = 15u;
                if (vmin > vmax) vmin = 0u;
                uint32_t old_vol = MEM32(ctx + 0xCCu);
                uint32_t new_vol = vmin + static_cast<uint32_t>(std::lround(frac * static_cast<float>(vmax - vmin)));
                if (new_vol != old_vol) {
                    MEM32(ctx + 0xCCu) = new_vol;
                    InvGuestGuard g;
                    uint32_t sfx = (new_vol > old_vol) ? 4u : 5u;
                    guest_call(0x005E99F0u, 1, &sfx, 0);
                    if (getenv("SH3_TEST_DIAG") != nullptr) {
                        rt_log("INV_RADIO_VOL old=%u new=%u (max=%u)", old_vol, new_vol, vmax);
                    }
                }
            }
            return;
        }
        if (lmb_edge) {
            g_inv.pending_radio_confirm = true;
        }
        return;
    }

    if (!g_inv.pointer_mode) {
        if (g_inv.kb_anchor_mx < 0.0f) {
            g_inv.kb_anchor_mx = mx;
            g_inv.kb_anchor_my = my;
        } else {
            float dx = mx - g_inv.kb_anchor_mx;
            float dy = my - g_inv.kb_anchor_my;
            if ((dx * dx + dy * dy) > (0.0022f * 0.0022f) || lmb_edge) {
                g_inv.pointer_mode = true;
            }
        }
    }

    if (!g_inv.pointer_mode) {
        g_inv.hover_tab = -1;
        g_inv.hover_cat = -1;
        g_inv.hover_cmd = -1;
        return;
    }

    int h_tab = -1, h_cat = -1, h_cmd = -1;
    for (int i = 0; i < 4; i++) {
        if (point_in_rect(mx, my, g_inv.tab_rects[i])) { h_tab = i; break; }
    }
    if (h_tab < 0) {
        for (int i = 0; i < 3; i++) {
            if (point_in_rect(mx, my, g_inv.cat_rects[i])) { h_cat = i; break; }
        }
    }
    if (h_tab < 0 && h_cat < 0) {
        for (int i = 0; i < g_inv.cmd_rect_count && i < 8; i++) {
            if (point_in_rect(mx, my, g_inv.cmd_rects[i])) { h_cmd = i; break; }
        }
    }
    g_inv.hover_tab = h_tab;
    g_inv.hover_cat = h_cat;
    g_inv.hover_cmd = h_cmd;

    if (!ctx) return;

    if (g_inv.prev_cmd_visible && h_cmd >= 0 && static_cast<uint32_t>(h_cmd) < g_inv.snap.cmd_cnt && g_inv.snap.cmd_enabled[h_cmd]) {
        MEM32(ctx + 0xA4u) = static_cast<uint32_t>(h_cmd);
    }

    if (rmb_edge && g_inv.prev_cmd_visible) {
        g_inv.pending_cancel_cmd = true;
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        if (getenv("SH3_TEST_DIAG") != nullptr) {
            rt_log("INV_CLICK rmb cancel_cmd=1");
        }
        return;
    }

    if (!lmb_edge) return;

    const bool diag = (getenv("SH3_TEST_DIAG") != nullptr);

    if (h_tab >= 0) {
        if (g_inv.prev_cmd_visible) {
            g_inv.pending_cancel_cmd = true;
        }
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        if (h_tab == 0) {
            uint32_t cur_cat = MEM32(ctx + 0x8Cu);
            if (cur_cat >= 1u && cur_cat <= 3u && MEM32(ctx + 0x84u) == 0u) {
                g_inv.pending_cat_click = static_cast<int>(cur_cat);
            }
            if (diag) rt_log("INV_CLICK tab=STATUS cmd_vis=%d", g_inv.prev_cmd_visible ? 1 : 0);
            return;
        }
        g_inv.pending_tab_confirm = h_tab;
        if (diag) rt_log("INV_CLICK tab=%d cmd_vis=%d", h_tab, g_inv.prev_cmd_visible ? 1 : 0);
        return;
    }

    if (h_cat >= 0) {
        if (g_inv.prev_cmd_visible) {
            g_inv.pending_cancel_cmd = true;
        }
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        g_inv.pending_cat_click = h_cat + 1;
        if (diag) rt_log("INV_CLICK cat=%d cmd_vis=%d", h_cat + 1, g_inv.prev_cmd_visible ? 1 : 0);
        return;
    }

    if (h_cmd >= 0) {
        uint32_t c_cnt = MEM32(ctx + 0xF0u);
        uint32_t c_arr = MEM32(ctx + 0xF4u);
        if (static_cast<uint32_t>(h_cmd) < c_cnt && valid_guest_ptr(c_arr)) {
            uint32_t raw_cmd = MEM32(c_arr + static_cast<uint32_t>(h_cmd) * 4u);
            if (diag) {
                rt_log("INV_CLICK cmd=%d raw=%u lbl=[%s] cmd_vis=%d item=0x%X",
                       h_cmd, raw_cmd, (h_cmd < 8) ? g_inv.snap.cmd_labels[h_cmd] : "",
                       g_inv.prev_cmd_visible ? 1 : 0, g_inv.snap.item_id);
            }
            if (raw_cmd >= 1u && raw_cmd <= 14u) {
                if (g_inv.prev_cmd_visible) {
                    g_inv.pending_cmd_exec = h_cmd;
                    g_inv.pending_cmd_ttl = 30;
                } else {
                    g_inv.pending_open_cmd = true;
                    g_inv.pending_cmd_exec = h_cmd;
                    g_inv.pending_cmd_ttl = 45;
                }
            }
        }
        return;
    }

    if (point_in_rect(mx, my, g_inv.item_center_rect)) {
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        if (!g_inv.prev_cmd_visible) {
            g_inv.pending_open_cmd = true;
            if (diag) rt_log("INV_CLICK center open_cmd item=0x%X cat=%u", g_inv.snap.item_id, g_inv.snap.active_cat);
        } else {
            g_inv.pending_cancel_cmd = true;
            if (diag) rt_log("INV_CLICK center cancel_cmd item=0x%X", g_inv.snap.item_id);
        }
    } else if (point_in_rect(mx, my, g_inv.item_right_rect)) {
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        if (g_inv.prev_cmd_visible) g_inv.pending_cancel_cmd = true;
        g_inv.pending_scroll_dir = +1;
        if (diag) rt_log("INV_CLICK right scroll=+1 cancel=%d", g_inv.prev_cmd_visible ? 1 : 0);
    } else if (point_in_rect(mx, my, g_inv.item_left_rect)) {
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        if (g_inv.prev_cmd_visible) g_inv.pending_cancel_cmd = true;
        g_inv.pending_scroll_dir = -1;
        if (diag) rt_log("INV_CLICK left scroll=-1 cancel=%d", g_inv.prev_cmd_visible ? 1 : 0);
    } else if (g_inv.prev_cmd_visible) {
        g_inv.pending_cancel_cmd = true;
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        if (diag) rt_log("INV_CLICK empty cancel_cmd=1");
    }
}

}

bool modern_inventory_active(void) {
    if (!g_sh3_config.modern_mode) return false;
    if (!g_inv.active) return false;
    return (rt_frame - g_inv.last_tick_frame) <= 2;
}

bool modern_can_snapshot_world_bg(void) {
    if (!g_sh3_config.modern_mode) return false;
    if (modern_pause_menu_active() || modern_inventory_active() || modern_options_active()) return false;
    return modern_gameplay_ticking();
}

float modern_inventory_blur_strength(void) {
    if (!modern_inventory_active()) return 0.0f;
    if (g_inv.opened_from_pause) return 1.0f;
    float elapsed = static_cast<float>(SDL_GetTicks() - g_inv.open_ms) * 0.001f;
    return ease_out_cubic(clamp_f(elapsed / 0.30f, 0.0f, 1.0f));
}

void modern_inventory_on_frame_begin(void) {
    if (!g_sh3_config.modern_mode) {
        g_inv.active = false;
        g_inv.snap.valid = false;
        return;
    }
    Uint64 now_ms = SDL_GetTicks();
    if (!g_inv.active || (rt_frame - g_inv.last_tick_frame) > 4) {
        g_inv.active = true;
        g_inv.open_ms = now_ms;
        g_inv.last_render_ms = now_ms;
        g_inv.opened_from_pause = (now_ms - g_pui.last_render_ms) < 500u;
        g_inv.pointer_mode = false;
        g_inv.hover_tab = -1;
        g_inv.hover_cat = -1;
        g_inv.hover_cmd = -1;
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        g_inv.pending_tab_confirm = -1;
        g_inv.pending_cat_click = -1;
        g_inv.pending_scroll_dir = 0;
        g_inv.pending_open_cmd = false;
        g_inv.pending_cancel_cmd = false;
        g_inv.pending_examine_advance = false;
        g_inv.pending_radio_confirm = false;
        g_inv.radio_meter_rect_valid = false;
        g_inv.prev_cmd_visible = false;
        g_inv.prev_is_examine = false;
        g_inv.prev_is_radio_vol = false;
        g_inv.examine_fade = 0.0f;
        g_inv.snap.valid = false;
        memset(g_inv.tab_glow, 0, sizeof(g_inv.tab_glow));
        memset(g_inv.cat_glow, 0, sizeof(g_inv.cat_glow));
        memset(g_inv.cmd_glow, 0, sizeof(g_inv.cmd_glow));
        float mx = 0.0f, my = 0.0f;
        bool lmb = false, rmb = false;
        g_inv.prev_pad_lb = true;
        g_inv.prev_pad_rb = true;
        {
            uint32_t pad0 = dinput_pad_menu_mask();
            auto kb_sc_down = [](uint8_t dik) -> bool {
                if (dik >= kBindMouseLMB) return false;
                int sc = modern_dik_to_sdl_scancode(dik);
                return (sc > 0) && dinput_key_down(sc);
            };
            g_inv.nav_prev_dec[0] = dinput_key_down(SDL_SCANCODE_UP) || dinput_key_down(SDL_SCANCODE_W)
                                 || kb_sc_down(g_sh3_config.key_forward) || ((pad0 & 1u) != 0u);
            g_inv.nav_prev_inc[0] = dinput_key_down(SDL_SCANCODE_DOWN) || dinput_key_down(SDL_SCANCODE_S)
                                 || kb_sc_down(g_sh3_config.key_backward) || ((pad0 & 2u) != 0u);
            g_inv.nav_prev_dec[1] = dinput_key_down(SDL_SCANCODE_LEFT) || dinput_key_down(SDL_SCANCODE_A)
                                 || kb_sc_down(g_sh3_config.key_left) || ((pad0 & 4u) != 0u);
            g_inv.nav_prev_inc[1] = dinput_key_down(SDL_SCANCODE_RIGHT) || dinput_key_down(SDL_SCANCODE_D)
                                 || kb_sc_down(g_sh3_config.key_right) || ((pad0 & 8u) != 0u);
            g_inv.nav_repeat_ms[0] = now_ms + 320u;
            g_inv.nav_repeat_ms[1] = now_ms + 320u;
            g_inv.nav_last_frame[0] = -1000;
            g_inv.nav_last_frame[1] = -1000;
        }
        if (rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb)) {
            g_inv.kb_anchor_mx = mx;
            g_inv.kb_anchor_my = my;
            g_inv.prev_lmb = lmb;
            g_inv.prev_rmb = rmb;
        } else {
            g_inv.kb_anchor_mx = -1.0f;
            g_inv.kb_anchor_my = -1.0f;
            g_inv.prev_lmb = false;
            g_inv.prev_rmb = false;
        }
    } else {
        g_inv.prev_cmd_visible = g_inv.cmd_visible;
        g_inv.prev_is_examine = g_inv.is_examine;
        g_inv.prev_is_radio_vol = g_inv.is_radio_vol;
    }

    g_inv.last_tick_frame = rt_frame;
    g_inv.cmd_visible = false;
    g_inv.cmd_focused = false;
    g_inv.is_examine = false;
    g_inv.is_radio_vol = false;
    g_inv.focused_item_id = 0u;
    g_inv.radio_meter_seen = false;
    MEM8(0x00BCC04Du) = 0u;
    MEM32(0x00BCC048u) = 0u;
    for (uint32_t a = 0x070E641Bu; a <= 0x070E6420u; a++) {
        MEM8(a) = 0u;
    }

    uint32_t ctx = inv_ctx_va();
    update_inv_mouse_state(ctx);

    float hp_norm = read_heather_hp_norm();
    float time_sec = static_cast<float>(now_ms) * 0.001f;
    d3d12_render_heather_portrait(hp_norm, time_sec);
}

void modern_inventory_on_frame_end(uint32_t ret_code) {
    uint32_t ctx = inv_ctx_va();
    if (ret_code != 0u || !ctx) {
        g_inv.active = false;
        g_inv.snap.valid = false;
        return;
    }
    refresh_inv_snapshot(ctx);
}

void modern_inventory_record_cmd_draw(uint32_t cmd_visible, uint32_t cmd_focused) {
    g_inv.cmd_visible = (cmd_visible != 0u);
    g_inv.cmd_focused = (cmd_focused != 0u);
}

void modern_inventory_record_item_info(uint32_t item_id) {
    g_inv.focused_item_id = item_id;
}

void modern_inventory_record_examine_draw(void) {
    g_inv.is_examine = true;
}

void modern_inventory_record_radio_vol_draw(void) {
    g_inv.is_radio_vol = true;
}

void modern_inventory_record_radio_meter(uint32_t cur_vol, uint32_t max_vol) {
    g_inv.radio_meter_seen = true;
    g_inv.radio_meter_cur = cur_vol;
    g_inv.radio_meter_max = max_vol;
}

void modern_inventory_adjust_item_sprite(uint32_t item_id, float *io_x, float *io_y, float *io_scale) {
    if (!io_x || !io_y || !io_scale) return;
    (void)item_id;
    if (g_inv.is_examine) return;

    float x = *io_x;
    float y = *io_y;
    float s = *io_scale;

    float new_x = (x - 82.0f) * 1.12f + 12.0f;
    float new_y = (y + 104.0f) * 1.05f - 30.0f;
    float new_s = s * 1.16f;

    *io_x = new_x;
    *io_y = new_y;
    *io_scale = new_s;
}

uint32_t modern_inventory_mouse_input(uint32_t allow_row_switch, uint32_t allow_item_scroll) {
    uint32_t ctx = inv_ctx_va();
    if (!ctx) return 0u;
    MEM8(0x00BCC04Cu) = 0u;
    MEM8(0x00BCC04Du) = 0u;
    MEM8(0x00BCC04Fu) = 0u;
    MEM32(0x00BCC048u) = 0u;

    if (g_inv.pending_cancel_cmd) {
        return 0u;
    }

    if (g_inv.pending_tab_confirm >= 1 && g_inv.pending_tab_confirm <= 3 && allow_row_switch) {
        int tab = g_inv.pending_tab_confirm;
        g_inv.pending_tab_confirm = -1;
        uint32_t sh3_idx = static_cast<uint32_t>(tab - 1);
        uint32_t old_cat = MEM32(ctx + 0x8Cu);
        MEM32(ctx + 0x84u) = 0u;
        MEM32(ctx + 0x88u) = old_cat;
        MEM32(ctx + 0x94u) = sh3_idx;

        if (tab == 1) {
            uint32_t row0_arr = MEM32(ctx + 0xD4u);
            uint32_t kind = valid_guest_ptr(row0_arr) ? MEM32(row0_arr) : 0u;
            return (kind == 0u) ? 5u : 9u;
        }
        return (tab == 2) ? 6u : 7u;
    }

    if (g_inv.pending_cat_click >= 1 && g_inv.pending_cat_click <= 3 && allow_row_switch) {
        uint32_t target = static_cast<uint32_t>(g_inv.pending_cat_click);
        g_inv.pending_cat_click = -1;
        uint32_t old_row = MEM32(ctx + 0x84u);
        uint32_t old_cat = MEM32(ctx + 0x8Cu);
        MEM32(ctx + 0x84u) = target;
        MEM32(ctx + 0x88u) = old_cat;
        MEM32(ctx + 0x8Cu) = target;
        if (old_row == target) return 0u;
        uint32_t ret = (old_row == 0u)
            ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(MEM8(0x0071E410u + target * 4u + old_cat))))
            : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(MEM8(0x0071E404u + target * 4u + old_row))));
        return (ret == 1u || ret == 2u) ? ret : 1u;
    }

    if (g_inv.pending_scroll_dir != 0 && allow_item_scroll) {
        int dir = g_inv.pending_scroll_dir;
        g_inv.pending_scroll_dir = 0;
        uint32_t row = MEM32(ctx + 0x84u);
        uint32_t cat = (row == 0u) ? MEM32(ctx + 0x8Cu) : row;
        if (cat >= 1u && cat <= 3u) {
            uint32_t cnt = MEM32(ctx + 0xA8u + cat * 4u);
            if (cnt > 1u) {
                MEM32(ctx + 0x84u) = cat;
                MEM32(ctx + 0x8Cu) = cat;
                MEM8(0x00BCC04Cu) = 1u;
                int32_t cur = static_cast<int32_t>(MEM32(ctx + 0x94u + cat * 4u));
                cur = (cur + dir + static_cast<int32_t>(cnt)) % static_cast<int32_t>(cnt);
                MEM32(ctx + 0x94u + cat * 4u) = static_cast<uint32_t>(cur);
                return (dir > 0) ? 3u : 4u;
            }
        }
    }

    if (g_inv.pending_open_cmd && allow_row_switch) {
        g_inv.pending_open_cmd = false;
        uint32_t cat = MEM32(ctx + 0x8Cu);
        if (cat >= 1u && cat <= 3u && MEM32(ctx + 0xA8u + cat * 4u) > 0u) {
            MEM32(ctx + 0x84u) = cat;
            MEM8(0x00BCC04Eu) = (g_inv.pending_cmd_exec >= 0)
                ? static_cast<uint8_t>(g_inv.pending_cmd_exec) : 0u;
            return 0xAu;
        }
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
    }

    return 0u;
}

uint32_t modern_inventory_cmd_mouse_input(uint32_t is_examine, uint32_t is_radio_vol) {
    uint32_t ctx = inv_ctx_va();
    MEM8(0x00BCC04Du) = 0u;
    MEM32(0x00BCC048u) = 0u;
    for (uint32_t a = 0x070E641Bu; a <= 0x070E6420u; a++) {
        MEM8(a) = 0u;
    }
    g_inv.pending_open_cmd = false;
    if (!ctx) return 1u;

    if (g_inv.pending_cancel_cmd) {
        g_inv.pending_cancel_cmd = false;
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        g_inv.pending_examine_advance = false;
        g_inv.pending_radio_confirm = false;
        if (getenv("SH3_TEST_DIAG") != nullptr) {
            rt_log("INV_CMD_CANCEL examine=%u radio_vol=%u", is_examine, is_radio_vol);
        }
        return 0u;
    }

    if (is_examine != 0u) {
        if (g_inv.pending_examine_advance) {
            g_inv.pending_examine_advance = false;
            MEM8(0x00BCC04Du) = 1u;
            if (getenv("SH3_TEST_DIAG") != nullptr) rt_log("INV_EXAMINE_ADVANCE");
        }
        return 1u;
    }

    if (is_radio_vol != 0u) {
        if (g_inv.pending_radio_confirm) {
            g_inv.pending_radio_confirm = false;
            MEM8(0x00BCC04Du) = 1u;
            if (getenv("SH3_TEST_DIAG") != nullptr) rt_log("INV_RADIO_CONFIRM vol=%u", MEM32(ctx + 0xCCu));
        }
        return 1u;
    }

    if (g_inv.pending_cmd_exec >= 0) {
        int idx = g_inv.pending_cmd_exec;
        g_inv.pending_cmd_exec = -1;
        g_inv.pending_cmd_ttl = 0;
        uint32_t cnt = MEM32(ctx + 0xB8u);
        uint32_t arr = MEM32(ctx + 0xF4u);
        if (static_cast<uint32_t>(idx) < cnt && valid_guest_ptr(arr)) {
            uint32_t raw_cmd = MEM32(arr + static_cast<uint32_t>(idx) * 4u);
            if (raw_cmd >= 1u && raw_cmd <= 14u) {
                MEM32(ctx + 0xA4u) = static_cast<uint32_t>(idx);
                MEM8(0x00BCC04Du) = 1u;
                MEM32(0x00BCC048u) = 0u;
                if (getenv("SH3_TEST_DIAG") != nullptr) {
                    rt_log("INV_CMD_EXEC idx=%d cnt=%u raw_cmd=%u item=0x%X", idx, cnt, raw_cmd, read_focused_item_from_ctx(ctx));
                }
                return 1u;
            }
        }
    }

    return 1u;
}

uint32_t modern_inventory_step_list(uint32_t dec_dir, uint32_t inc_dir, uint32_t idx_ptr_va, uint32_t count) {
    int axis = (dec_dir == 0x16u || inc_dir == 0x15u) ? 1 : 0;
    if (g_inv.nav_last_frame[axis] == rt_frame) {
        return 0u;
    }

    bool stale = (rt_frame - g_inv.nav_last_frame[axis]) > 2;
    g_inv.nav_last_frame[axis] = rt_frame;

    if (g_sh3_config.show_overlay) {
        g_inv.nav_prev_dec[axis] = false;
        g_inv.nav_prev_inc[axis] = false;
        return 0u;
    }

    uint32_t pad = dinput_pad_menu_mask();
    auto kb_sc_down = [](uint8_t dik) -> bool {
        if (dik >= kBindMouseLMB) return false;
        int sc = modern_dik_to_sdl_scancode(dik);
        return (sc > 0) && dinput_key_down(sc);
    };

    bool dec_now = false;
    bool inc_now = false;
    if (axis == 0) {
        dec_now = dinput_key_down(SDL_SCANCODE_UP) || dinput_key_down(SDL_SCANCODE_W)
               || kb_sc_down(g_sh3_config.key_forward) || ((pad & 1u) != 0u);
        inc_now = dinput_key_down(SDL_SCANCODE_DOWN) || dinput_key_down(SDL_SCANCODE_S)
               || kb_sc_down(g_sh3_config.key_backward) || ((pad & 2u) != 0u);
    } else {
        dec_now = dinput_key_down(SDL_SCANCODE_LEFT) || dinput_key_down(SDL_SCANCODE_A)
               || kb_sc_down(g_sh3_config.key_left) || ((pad & 4u) != 0u);
        inc_now = dinput_key_down(SDL_SCANCODE_RIGHT) || dinput_key_down(SDL_SCANCODE_D)
               || kb_sc_down(g_sh3_config.key_right) || ((pad & 8u) != 0u);
    }

    Uint64 now_ms = SDL_GetTicks();
    if (stale) {
        if (dec_now && !g_inv.nav_prev_dec[axis]) {
        } else {
            g_inv.nav_prev_dec[axis] = dec_now;
            g_inv.nav_prev_inc[axis] = inc_now;
            g_inv.nav_repeat_ms[axis] = now_ms + 320u;
            if (dec_now || inc_now) return 0u;
        }
    }

    bool dec_fresh = dec_now && !g_inv.nav_prev_dec[axis];
    bool inc_fresh = inc_now && !g_inv.nav_prev_inc[axis];
    bool dec_trig = dec_fresh;
    bool inc_trig = inc_fresh;
    if ((dec_now || inc_now) && !(dec_fresh || inc_fresh) && now_ms >= g_inv.nav_repeat_ms[axis]) {
        dec_trig = dec_now;
        inc_trig = inc_now;
        g_inv.nav_repeat_ms[axis] = now_ms + 145u;
    } else if (dec_fresh || inc_fresh) {
        g_inv.nav_repeat_ms[axis] = now_ms + 320u;
    }

    g_inv.nav_prev_dec[axis] = dec_now;
    g_inv.nav_prev_inc[axis] = inc_now;

    if (count < 2u || !valid_guest_ptr(idx_ptr_va)) return 0u;
    if (dec_trig && inc_trig) return 0u;

    int32_t cnt = static_cast<int32_t>(count);
    int32_t cur = static_cast<int32_t>(MEM32(idx_ptr_va));
    if (cur < 0) cur = 0;
    if (cur >= cnt) cur = cnt - 1;

    if (dec_trig) {
        if (cur > 0) {
            MEM32(idx_ptr_va) = static_cast<uint32_t>(cur - 1);
            return 0xFFFFFFFFu;
        }
        if (dec_fresh) {
            MEM32(idx_ptr_va) = static_cast<uint32_t>(cnt - 1);
            return 0xFFFFFFFFu;
        }
        return 0u;
    }
    if (inc_trig) {
        if (cur + 1 < cnt) {
            MEM32(idx_ptr_va) = static_cast<uint32_t>(cur + 1);
            return 1u;
        }
        if (inc_fresh) {
            MEM32(idx_ptr_va) = 0u;
            return 1u;
        }
        return 0u;
    }
    return 0u;
}

void modern_render_inventory_menu(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_inventory_active() || !g_inv.snap.valid) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    const InvCachedSnap &snap = g_inv.snap;

    Uint64 now_ms = SDL_GetTicks();
    float dt = 1.0f / 60.0f;
    if (g_inv.last_render_ms != 0u && now_ms >= g_inv.last_render_ms) {
        dt = clamp_f(static_cast<float>(now_ms - g_inv.last_render_ms) * 0.001f, 0.0005f, 0.05f);
    }
    g_inv.last_render_ms = now_ms;

    float open_el = static_cast<float>(now_ms - g_inv.open_ms) * 0.001f;
    float ui_delay = g_inv.opened_from_pause ? 0.04f : 0.14f;
    float ui_fade = ease_out_cubic(clamp_f((open_el - ui_delay) / 0.30f, 0.0f, 1.0f));
    if (ui_fade <= 0.002f) return;

    float ex_tgt = g_inv.is_examine ? 1.0f : 0.0f;
    g_inv.examine_fade += (ex_tgt - g_inv.examine_fade) * (1.0f - expf(-12.0f * dt));
    float main_alpha = ui_fade * (1.0f - g_inv.examine_fade);

    ImFont *serif = d3d12_get_serif_font();
    ImFont *sans  = d3d12_get_sans_font();
    const float scale = clamp_f(vp_h / 1080.0f, 0.55f, 2.5f);
    const ImGuiIO &io = ImGui::GetIO();
    const float disp_w = std::max(io.DisplaySize.x, 1.0f);
    const float disp_h = std::max(io.DisplaySize.y, 1.0f);
    const float pulse = 0.94f + 0.06f * sinf(static_cast<float>(now_ms) * 0.0024f);

    g_inv.item_center_rect = {
        (vp_x + vp_w * 0.43f) / disp_w, (vp_y + vp_h * 0.24f) / disp_h,
        (vp_x + vp_w * 0.59f) / disp_w, (vp_y + vp_h * 0.58f) / disp_h,
    };
    g_inv.item_left_rect = {
        (vp_x + vp_w * 0.25f) / disp_w, (vp_y + vp_h * 0.24f) / disp_h,
        (vp_x + vp_w * 0.43f) / disp_w, (vp_y + vp_h * 0.58f) / disp_h,
    };
    g_inv.item_right_rect = {
        (vp_x + vp_w * 0.59f) / disp_w, (vp_y + vp_h * 0.22f) / disp_h,
        (vp_x + vp_w * 0.86f) / disp_w, (vp_y + vp_h * 0.53f) / disp_h,
    };

    float glow_in  = 1.0f - expf(-12.5f * dt);
    float glow_out = 1.0f - expf(-8.5f * dt);
    for (int i = 0; i < 4; i++) {
        float tgt = 0.0f;
        if (g_inv.pointer_mode) {
            if (g_inv.hover_tab == i) tgt = 1.0f;
            else if (i == 0 && g_inv.hover_tab < 0) tgt = 0.62f;
        } else {
            if (snap.focus_row == 0u && (snap.top_tab + 1u) == static_cast<uint32_t>(i)) tgt = 1.0f;
            else if (i == 0 && snap.focus_row != 0u) tgt = 0.62f;
        }
        float rate = (tgt > g_inv.tab_glow[i]) ? glow_in : glow_out;
        g_inv.tab_glow[i] += (tgt - g_inv.tab_glow[i]) * rate;
        if (g_inv.tab_glow[i] < 0.003f && tgt == 0.0f) g_inv.tab_glow[i] = 0.0f;
    }
    for (int i = 0; i < 3; i++) {
        uint32_t cat_num = static_cast<uint32_t>(i + 1);
        float tgt = 0.0f;
        if (g_inv.pointer_mode) {
            if (g_inv.hover_cat == i) tgt = 1.0f;
            else if (snap.active_cat == cat_num && g_inv.hover_cat < 0 && g_inv.hover_tab < 0 && g_inv.hover_cmd < 0) {
                tgt = 0.72f;
            }
        } else {
            if (snap.focus_row == cat_num && !g_inv.cmd_visible) tgt = 1.0f;
            else if (snap.active_cat == cat_num) tgt = 0.45f;
        }
        float rate = (tgt > g_inv.cat_glow[i]) ? glow_in : glow_out;
        g_inv.cat_glow[i] += (tgt - g_inv.cat_glow[i]) * rate;
        if (g_inv.cat_glow[i] < 0.003f && tgt == 0.0f) g_inv.cat_glow[i] = 0.0f;
    }
    for (int i = 0; i < 8; i++) {
        bool c_en = (static_cast<uint32_t>(i) < snap.cmd_cnt) && snap.cmd_enabled[i];
        float tgt = 0.0f;
        if (c_en) {
            if (g_inv.pointer_mode) {
                if (g_inv.hover_cmd == i) tgt = 1.0f;
                else if (g_inv.cmd_visible && g_inv.hover_cmd < 0 && snap.cmd_sel == static_cast<uint32_t>(i)) tgt = 0.55f;
            } else {
                if (g_inv.cmd_visible && snap.cmd_sel == static_cast<uint32_t>(i)) tgt = 1.0f;
            }
        }
        float rate = (tgt > g_inv.cmd_glow[i]) ? glow_in : glow_out;
        g_inv.cmd_glow[i] += (tgt - g_inv.cmd_glow[i]) * rate;
        if (g_inv.cmd_glow[i] < 0.003f && tgt == 0.0f) g_inv.cmd_glow[i] = 0.0f;
    }

    if (main_alpha > 0.005f) {
        const float tab_sz = 34.0f * scale;
        const float tab_track = 3.2f * scale;
        const float tab_cy = vp_y + vp_h * 0.068f;
        const float tab_gap = vp_w * 0.044f;
        float tx = vp_x + vp_w * 0.056f;

        for (int i = 0; i < 4; i++) {
            const char *lbl = snap.tab_labels[i];
            float tw = measure_tracked_text_utf8(serif, tab_sz, tab_track, lbl);
            float tcx = tx + tw * 0.5f;
            float pad_x = 18.0f * scale;
            float pad_y = 22.0f * scale;
            g_inv.tab_rects[i] = {
                (tx - pad_x) / disp_w, (tab_cy - pad_y) / disp_h,
                (tx + tw + pad_x) / disp_w, (tab_cy + pad_y) / disp_h,
            };

            float g = g_inv.tab_glow[i];
            if (g > 0.005f) {
                draw_smooth_radial_glow(dl, tcx, tab_cy, tw * 0.5f + 56.0f * scale, 34.0f * scale,
                                        176, 132, 98, static_cast<int>(108.0f * main_alpha * g * pulse));
            }
            int tr = static_cast<int>(154.0f + (250.0f - 154.0f) * g);
            int tg = static_cast<int>(145.0f + (243.0f - 145.0f) * g);
            int tb = static_cast<int>(136.0f + (232.0f - 136.0f) * g);
            int ta = static_cast<int>((188.0f + (255.0f - 188.0f) * g) * main_alpha);
            ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((190.0f + 45.0f * g) * main_alpha));
            draw_tracked_text_left(dl, serif, tab_sz, tx, tab_cy - tab_sz * 0.52f, tab_track,
                                   IM_COL32(tr, tg, tb, ta), shd, 1.8f * scale, lbl);
            tx += tw + tab_gap;
        }

        {
            uint32_t pw = 0, ph = 0;
            uint64_t ptex = d3d12_get_inv_portrait_tex(&pw, &ph);
            float px0 = vp_x + vp_w * 0.018f;
            float py0 = vp_y + vp_h * 0.112f;
            float box_h = vp_h * 0.325f;
            float aspect = (pw > 0 && ph > 0) ? (static_cast<float>(pw) / static_cast<float>(ph)) : 1.273f;
            float box_w = box_h * aspect;
            float max_w = vp_w * 0.228f;
            if (box_w > max_w) {
                box_w = max_w;
                box_h = box_w / aspect;
            }
            if (ptex != 0ull) {
                dl->AddImage(static_cast<ImTextureID>(ptex),
                             ImVec2(px0, py0), ImVec2(px0 + box_w, py0 + box_h),
                             ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                             IM_COL32(255, 255, 255, static_cast<int>(255.0f * main_alpha)));
            }
        }

        const float cat_sz = 34.0f * scale;
        const float cat_track = 2.6f * scale;
        const float cat_x = vp_x + vp_w * 0.082f;
        const float cat_first_cy = vp_y + vp_h * 0.486f;
        const float cat_step = vp_h * 0.072f;

        if (snap.in_combine) {
            draw_tracked_text_left(dl, serif, 20.0f * scale, cat_x, cat_first_cy - vp_h * 0.056f, 2.2f * scale,
                                   IM_COL32(226, 174, 128, static_cast<int>(220.0f * main_alpha)),
                                   IM_COL32(0, 0, 0, static_cast<int>(195.0f * main_alpha)),
                                   1.4f * scale, snap.combine_label);
        }

        for (int i = 0; i < 3; i++) {
            const char *lbl = snap.cat_labels[i];
            float cy = cat_first_cy + static_cast<float>(i) * cat_step;
            float tw = measure_tracked_text_utf8(serif, cat_sz, cat_track, lbl);
            float lcx = cat_x + tw * 0.5f;
            g_inv.cat_rects[i] = {
                (cat_x - 36.0f * scale) / disp_w, (cy - cat_step * 0.44f) / disp_h,
                (cat_x + std::max(tw, 170.0f * scale) + 32.0f * scale) / disp_w, (cy + cat_step * 0.44f) / disp_h,
            };

            float g = g_inv.cat_glow[i];
            if (g > 0.005f) {
                float gw = std::max(tw * 0.5f + 104.0f * scale, 168.0f * scale);
                float gh = 38.0f * scale;
                draw_smooth_radial_glow(dl, lcx, cy, gw, gh,
                                        176, 118, 92, static_cast<int>(132.0f * main_alpha * g * pulse));
            }

            float dim = (snap.cat_counts[i] == 0u) ? 0.58f : 1.0f;
            int tr = static_cast<int>((152.0f + (252.0f - 152.0f) * g) * dim);
            int tg = static_cast<int>((144.0f + (246.0f - 144.0f) * g) * dim);
            int tb = static_cast<int>((136.0f + (238.0f - 136.0f) * g) * dim);
            int ta = static_cast<int>((186.0f + (255.0f - 186.0f) * g) * main_alpha);
            ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((190.0f + 45.0f * g) * main_alpha));
            draw_tracked_text_left(dl, serif, cat_sz, cat_x, cy - cat_sz * 0.52f, cat_track,
                                   IM_COL32(tr, tg, tb, ta), shd, 1.9f * scale, lbl);
        }

        if (snap.item_id != 0u && snap.status_label[0] != '\0') {
            float sx = vp_x + vp_w * 0.515f;
            float sy = vp_y + vp_h * 0.596f;
            draw_tracked_text_centered(dl, serif, 24.5f * scale, sx, sy, 1.0f * scale,
                                       IM_COL32(198, 188, 176, static_cast<int>(222.0f * main_alpha)),
                                       IM_COL32(0, 0, 0, static_cast<int>(204.0f * main_alpha)),
                                       1.5f * scale, snap.status_label);
        }

        g_inv.radio_meter_rect_valid = false;
        if (snap.radio_meter_visible && snap.radio_vol_max > 0u) {
            uint32_t bars = std::min<uint32_t>(snap.radio_vol_max, 20u);
            uint32_t cur  = std::min<uint32_t>(snap.radio_vol_cur, bars);
            float mcx = vp_x + vp_w * 0.515f;
            float base_y = vp_y + vp_h * (g_inv.is_radio_vol ? 0.678f : 0.672f);
            float bar_w = 5.5f * scale;
            float bar_gap = 5.0f * scale;
            float total_w = static_cast<float>(bars) * bar_w + static_cast<float>(bars - 1u) * bar_gap;
            float x0 = mcx - total_w * 0.5f;
            g_inv.radio_meter_rect = {
                (x0 - 16.0f * scale) / disp_w, (base_y - 44.0f * scale) / disp_h,
                (x0 + total_w + 16.0f * scale) / disp_w, (base_y + 18.0f * scale) / disp_h,
            };
            g_inv.radio_meter_rect_valid = true;

            if (g_inv.is_radio_vol) {
                draw_smooth_radial_glow(dl, mcx, base_y - 12.0f * scale, total_w * 0.68f + 42.0f * scale, 34.0f * scale,
                                        184, 118, 72, static_cast<int>(110.0f * main_alpha * pulse));
            }
            for (uint32_t b = 0; b < bars; b++) {
                float frac = (bars > 1u) ? (static_cast<float>(b) / static_cast<float>(bars - 1u)) : 1.0f;
                float bh = (8.0f + 22.0f * frac) * scale;
                float bx0 = floorf(x0 + static_cast<float>(b) * (bar_w + bar_gap) + 0.5f);
                float bx1 = bx0 + floorf(bar_w + 0.5f);
                float by0 = floorf(base_y - bh + 0.5f);
                float by1 = floorf(base_y + 0.5f);
                bool lit = (b < cur);

                dl->AddRectFilled(ImVec2(bx0 + 1.5f * scale, by0 + 2.0f * scale),
                                  ImVec2(bx1 + 1.5f * scale, by1 + 2.0f * scale),
                                  IM_COL32(0, 0, 0, static_cast<int>(155.0f * main_alpha)), 1.5f * scale);
                ImU32 col;
                if (lit && snap.radio_is_on) {
                    int cr = g_inv.is_radio_vol ? 248 : 228;
                    int cg = g_inv.is_radio_vol ? 202 : 178;
                    int cb = g_inv.is_radio_vol ? 132 : 120;
                    int ca = static_cast<int>((g_inv.is_radio_vol ? 248.0f : 215.0f) * main_alpha);
                    col = IM_COL32(cr, cg, cb, ca);
                } else if (lit) {
                    col = IM_COL32(150, 144, 138, static_cast<int>(155.0f * main_alpha));
                } else {
                    col = IM_COL32(82, 74, 68, static_cast<int>(92.0f * main_alpha));
                }
                dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), col, 1.5f * scale);
            }
        }

        g_inv.cmd_rect_count = 0;
        if (snap.item_id != 0u && snap.cmd_cnt > 0u && !g_inv.is_radio_vol) {
            const float cmd_sz = 34.0f * scale;
            const float cmd_track = 1.2f * scale;
            const float cmd_x = vp_x + vp_w * 0.652f;
            const float cmd_first_cy = vp_y + vp_h * 0.585f;
            const float cmd_step = vp_h * 0.052f;
            float list_vis = g_inv.cmd_visible ? 1.0f : 0.72f;

            for (uint32_t i = 0; i < snap.cmd_cnt && i < 8u; i++) {
                const char *clbl = snap.cmd_labels[i];
                bool c_en = snap.cmd_enabled[i];
                float cy = cmd_first_cy + static_cast<float>(i) * cmd_step;
                float tw = measure_tracked_text_utf8(serif, cmd_sz, cmd_track, clbl);
                float ccx = cmd_x + tw * 0.5f;
                g_inv.cmd_rects[i] = {
                    (cmd_x - 24.0f * scale) / disp_w, (cy - cmd_step * 0.46f) / disp_h,
                    (cmd_x + std::max(tw, 160.0f * scale) + 28.0f * scale) / disp_w, (cy + cmd_step * 0.46f) / disp_h,
                };
                g_inv.cmd_rect_count = static_cast<int>(i + 1);

                float g = c_en ? g_inv.cmd_glow[i] : 0.0f;
                float alpha_c = main_alpha * std::max(list_vis, g);

                if (g > 0.005f) {
                    float gw = std::max(tw * 0.5f + 92.0f * scale, 152.0f * scale);
                    float gh = 36.0f * scale;
                    draw_smooth_radial_glow(dl, ccx, cy, gw, gh,
                                            172, 114, 88, static_cast<int>(134.0f * alpha_c * g * pulse));
                }

                ImU32 col, shd;
                if (!c_en) {
                    col = IM_COL32(118, 110, 102, static_cast<int>(112.0f * main_alpha * list_vis));
                    shd = IM_COL32(0, 0, 0, static_cast<int>(115.0f * main_alpha * list_vis));
                } else {
                    int tr = static_cast<int>(164.0f + (254.0f - 164.0f) * g);
                    int tg = static_cast<int>(156.0f + (248.0f - 156.0f) * g);
                    int tb = static_cast<int>(148.0f + (240.0f - 148.0f) * g);
                    int ta = static_cast<int>((196.0f + (255.0f - 196.0f) * g) * alpha_c);
                    col = IM_COL32(tr, tg, tb, ta);
                    shd = IM_COL32(0, 0, 0, static_cast<int>((195.0f + 42.0f * g) * alpha_c));
                }
                draw_tracked_text_left(dl, serif, cmd_sz, cmd_x, cy - cmd_sz * 0.52f, cmd_track,
                                       col, shd, 1.9f * scale, clbl);
            }
        }

        if (snap.item_id != 0u) {
            float info_cx = vp_x + vp_w * 0.545f;
            float name_y  = vp_y + vp_h * 0.798f;
            float desc_y  = vp_y + vp_h * 0.844f;

            if (snap.item_name[0]) {
                draw_tracked_text_centered(dl, serif, 31.0f * scale, info_cx, name_y, 1.0f * scale,
                                           IM_COL32(246, 239, 228, static_cast<int>(246.0f * main_alpha)),
                                           IM_COL32(0, 0, 0, static_cast<int>(220.0f * main_alpha)),
                                           1.8f * scale, snap.item_name);
            }
            if (snap.item_desc[0]) {
                ImU32 dcol = snap.has_override_msg
                    ? IM_COL32(236, 188, 146, static_cast<int>(238.0f * main_alpha))
                    : IM_COL32(194, 185, 174, static_cast<int>(226.0f * main_alpha));
                draw_multiline_centered(dl, serif, 22.0f * scale, info_cx, desc_y, 26.5f * scale,
                                        dcol, IM_COL32(0, 0, 0, static_cast<int>(212.0f * main_alpha)),
                                        1.5f * scale, snap.item_desc);
            }
        }
    }

    {
        float bar_cy = vp_y + vp_h * 0.938f;
        float right_edge = vp_x + vp_w * 0.950f;
        float gap = 26.0f * scale;

        if (g_inv.is_examine) {
            float w_esc = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, "Back");
            draw_role_prompt(dl, sans, serif, right_edge - w_esc, bar_cy, scale, ui_fade, PROMPT_ROLE_CANCEL, "Back", nullptr);
        } else if (g_inv.is_radio_vol) {
            float w1 = measure_arrow_keycap_prompt(sans, serif, scale, "Volume");
            float w2 = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, "Back");
            float bx = right_edge - (w1 + gap + w2);
            float nx = bx;
            draw_arrow_keycap_prompt(dl, sans, serif, nx, bar_cy, scale, ui_fade, true, "Volume", &nx);
            draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_CANCEL, "Back", nullptr);
        } else {
            float w1 = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, "Select");
            float w2 = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, "Back");
            float bx = right_edge - (w1 + gap + w2);
            float nx = bx;
            draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, ui_fade, PROMPT_ROLE_CONFIRM, "Select", &nx);
            draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_CANCEL, "Back", nullptr);
        }
    }
}

int modern_dik_to_sdl_scancode(uint8_t dik) {
    switch (dik) {
    case 0x01u: return SDL_SCANCODE_ESCAPE;
    case 0x02u: return SDL_SCANCODE_1; case 0x03u: return SDL_SCANCODE_2; case 0x04u: return SDL_SCANCODE_3;
    case 0x05u: return SDL_SCANCODE_4; case 0x06u: return SDL_SCANCODE_5; case 0x07u: return SDL_SCANCODE_6;
    case 0x08u: return SDL_SCANCODE_7; case 0x09u: return SDL_SCANCODE_8; case 0x0Au: return SDL_SCANCODE_9;
    case 0x0Bu: return SDL_SCANCODE_0; case 0x0Cu: return SDL_SCANCODE_MINUS; case 0x0Du: return SDL_SCANCODE_EQUALS;
    case 0x0Eu: return SDL_SCANCODE_BACKSPACE; case 0x0Fu: return SDL_SCANCODE_TAB;
    case 0x10u: return SDL_SCANCODE_Q; case 0x11u: return SDL_SCANCODE_W; case 0x12u: return SDL_SCANCODE_E;
    case 0x13u: return SDL_SCANCODE_R; case 0x14u: return SDL_SCANCODE_T; case 0x15u: return SDL_SCANCODE_Y;
    case 0x16u: return SDL_SCANCODE_U; case 0x17u: return SDL_SCANCODE_I; case 0x18u: return SDL_SCANCODE_O;
    case 0x19u: return SDL_SCANCODE_P; case 0x1Au: return SDL_SCANCODE_LEFTBRACKET; case 0x1Bu: return SDL_SCANCODE_RIGHTBRACKET;
    case 0x1Cu: return SDL_SCANCODE_RETURN; case 0x1Du: return SDL_SCANCODE_LCTRL;
    case 0x1Eu: return SDL_SCANCODE_A; case 0x1Fu: return SDL_SCANCODE_S; case 0x20u: return SDL_SCANCODE_D;
    case 0x21u: return SDL_SCANCODE_F; case 0x22u: return SDL_SCANCODE_G; case 0x23u: return SDL_SCANCODE_H;
    case 0x24u: return SDL_SCANCODE_J; case 0x25u: return SDL_SCANCODE_K; case 0x26u: return SDL_SCANCODE_L;
    case 0x27u: return SDL_SCANCODE_SEMICOLON; case 0x28u: return SDL_SCANCODE_APOSTROPHE; case 0x29u: return SDL_SCANCODE_GRAVE;
    case 0x2Au: return SDL_SCANCODE_LSHIFT; case 0x2Bu: return SDL_SCANCODE_BACKSLASH;
    case 0x2Cu: return SDL_SCANCODE_Z; case 0x2Du: return SDL_SCANCODE_X; case 0x2Eu: return SDL_SCANCODE_C;
    case 0x2Fu: return SDL_SCANCODE_V; case 0x30u: return SDL_SCANCODE_B; case 0x31u: return SDL_SCANCODE_N;
    case 0x32u: return SDL_SCANCODE_M; case 0x33u: return SDL_SCANCODE_COMMA; case 0x34u: return SDL_SCANCODE_PERIOD;
    case 0x35u: return SDL_SCANCODE_SLASH; case 0x36u: return SDL_SCANCODE_RSHIFT; case 0x37u: return SDL_SCANCODE_KP_MULTIPLY;
    case 0x38u: return SDL_SCANCODE_LALT; case 0x39u: return SDL_SCANCODE_SPACE; case 0x3Au: return SDL_SCANCODE_CAPSLOCK;
    case 0x3Bu: return SDL_SCANCODE_F1; case 0x3Cu: return SDL_SCANCODE_F2; case 0x3Du: return SDL_SCANCODE_F3;
    case 0x3Eu: return SDL_SCANCODE_F4; case 0x3Fu: return SDL_SCANCODE_F5; case 0x40u: return SDL_SCANCODE_F6;
    case 0x41u: return SDL_SCANCODE_F7; case 0x42u: return SDL_SCANCODE_F8; case 0x43u: return SDL_SCANCODE_F9;
    case 0x44u: return SDL_SCANCODE_F10;
    case 0x47u: return SDL_SCANCODE_KP_7; case 0x48u: return SDL_SCANCODE_KP_8; case 0x49u: return SDL_SCANCODE_KP_9;
    case 0x4Au: return SDL_SCANCODE_KP_MINUS; case 0x4Bu: return SDL_SCANCODE_KP_4; case 0x4Cu: return SDL_SCANCODE_KP_5;
    case 0x4Du: return SDL_SCANCODE_KP_6; case 0x4Eu: return SDL_SCANCODE_KP_PLUS; case 0x4Fu: return SDL_SCANCODE_KP_1;
    case 0x50u: return SDL_SCANCODE_KP_2; case 0x51u: return SDL_SCANCODE_KP_3; case 0x52u: return SDL_SCANCODE_KP_0;
    case 0x53u: return SDL_SCANCODE_KP_PERIOD; case 0x57u: return SDL_SCANCODE_F11; case 0x58u: return SDL_SCANCODE_F12;
    case 0x9Cu: return SDL_SCANCODE_KP_ENTER; case 0x9Du: return SDL_SCANCODE_RCTRL; case 0xB5u: return SDL_SCANCODE_KP_DIVIDE;
    case 0xB8u: return SDL_SCANCODE_RALT; case 0xC7u: return SDL_SCANCODE_HOME; case 0xC8u: return SDL_SCANCODE_UP;
    case 0xC9u: return SDL_SCANCODE_PAGEUP; case 0xCBu: return SDL_SCANCODE_LEFT; case 0xCDu: return SDL_SCANCODE_RIGHT;
    case 0xCFu: return SDL_SCANCODE_END; case 0xD0u: return SDL_SCANCODE_DOWN; case 0xD1u: return SDL_SCANCODE_PAGEDOWN;
    case 0xD2u: return SDL_SCANCODE_INSERT; case 0xD3u: return SDL_SCANCODE_DELETE;
    default: return 0;
    }
}

const char *modern_dik_display_name(uint8_t dik) {
    switch (dik) {
    case 0x02u: return "1"; case 0x03u: return "2"; case 0x04u: return "3"; case 0x05u: return "4";
    case 0x06u: return "5"; case 0x07u: return "6"; case 0x08u: return "7"; case 0x09u: return "8";
    case 0x0Au: return "9"; case 0x0Bu: return "0"; case 0x0Cu: return "-"; case 0x0Du: return "=";
    case 0x0Eu: return "Backspace"; case 0x0Fu: return "Tab";
    case 0x10u: return "Q"; case 0x11u: return "W"; case 0x12u: return "E"; case 0x13u: return "R";
    case 0x14u: return "T"; case 0x15u: return "Y"; case 0x16u: return "U"; case 0x17u: return "I";
    case 0x18u: return "O"; case 0x19u: return "P"; case 0x1Au: return "["; case 0x1Bu: return "]";
    case 0x1Cu: return "Enter"; case 0x1Du: return "LCtrl";
    case 0x1Eu: return "A"; case 0x1Fu: return "S"; case 0x20u: return "D"; case 0x21u: return "F";
    case 0x22u: return "G"; case 0x23u: return "H"; case 0x24u: return "J"; case 0x25u: return "K";
    case 0x26u: return "L"; case 0x27u: return ";"; case 0x28u: return "'"; case 0x29u: return "`";
    case 0x2Au: return "LShift"; case 0x2Bu: return "\\";
    case 0x2Cu: return "Z"; case 0x2Du: return "X"; case 0x2Eu: return "C"; case 0x2Fu: return "V";
    case 0x30u: return "B"; case 0x31u: return "N"; case 0x32u: return "M"; case 0x33u: return ",";
    case 0x34u: return "."; case 0x35u: return "/"; case 0x36u: return "RShift"; case 0x37u: return "Num *";
    case 0x38u: return "LAlt"; case 0x39u: return "Space"; case 0x3Au: return "CapsLock";
    case 0x3Bu: return "F1"; case 0x3Cu: return "F2"; case 0x3Du: return "F3"; case 0x3Eu: return "F4";
    case 0x3Fu: return "F5"; case 0x40u: return "F6"; case 0x41u: return "F7"; case 0x42u: return "F8";
    case 0x43u: return "F9"; case 0x44u: return "F10"; case 0x57u: return "F11"; case 0x58u: return "F12";
    case 0x47u: return "Num 7"; case 0x48u: return "Num 8"; case 0x49u: return "Num 9"; case 0x4Au: return "Num -";
    case 0x4Bu: return "Num 4"; case 0x4Cu: return "Num 5"; case 0x4Du: return "Num 6"; case 0x4Eu: return "Num +";
    case 0x4Fu: return "Num 1"; case 0x50u: return "Num 2"; case 0x51u: return "Num 3"; case 0x52u: return "Num 0";
    case 0x53u: return "Num ."; case 0x9Cu: return "Num Enter"; case 0x9Du: return "RCtrl"; case 0xB5u: return "Num /";
    case 0xB8u: return "RAlt"; case 0xC7u: return "Home"; case 0xC8u: return "Up"; case 0xC9u: return "PgUp";
    case 0xCBu: return "Left"; case 0xCDu: return "Right"; case 0xCFu: return "End"; case 0xD0u: return "Down";
    case 0xD1u: return "PgDn"; case 0xD2u: return "Insert"; case 0xD3u: return "Delete";
    case kBindMouseLMB: return "LMB";
    case kBindMouseRMB: return "RMB";
    case kBindMouseMMB: return "MMB";
    case kBindMouseX1:  return "Mouse 4";
    case kBindMouseX2:  return "Mouse 5";
    default: return "---";
    }
}

bool modern_kb_mouse_bind_down(uint8_t code) {
    if (code == kBindMouseLMB) return rt_mouse_button_down(1);
    if (code == kBindMouseRMB) return rt_mouse_button_down(3);
    if (code == kBindMouseMMB) return rt_mouse_button_down(2);
    if (code == kBindMouseX1)  return rt_mouse_button_down(4);
    if (code == kBindMouseX2)  return rt_mouse_button_down(5);
    int sc = modern_dik_to_sdl_scancode(code);
    return (sc > 0) && dinput_key_down(sc);
}

const char *modern_pad_btn_name(uint8_t pad_btn, bool is_ps) {
    if (is_ps) {
        switch (pad_btn) {
        case PAD_SOUTH:      return "Cross (X)";
        case PAD_EAST:       return "Circle (O)";
        case PAD_WEST:       return "Square";
        case PAD_NORTH:      return "Triangle";
        case PAD_LB:         return "L1";
        case PAD_RB:         return "R1";
        case PAD_LT:         return "L2";
        case PAD_RT:         return "R2";
        case PAD_BACK:       return "Touchpad";
        case PAD_START:      return "Options";
        case PAD_L3:         return "L3";
        case PAD_R3:         return "R3";
        case PAD_DPAD_UP:    return "D-Pad Up";
        case PAD_DPAD_DOWN:  return "D-Pad Down";
        case PAD_DPAD_LEFT:  return "D-Pad Left";
        case PAD_DPAD_RIGHT: return "D-Pad Right";
        default: return "---";
        }
    }
    switch (pad_btn) {
    case PAD_SOUTH:      return "A";
    case PAD_EAST:       return "B";
    case PAD_WEST:       return "X";
    case PAD_NORTH:      return "Y";
    case PAD_LB:         return "LB";
    case PAD_RB:         return "RB";
    case PAD_LT:         return "LT";
    case PAD_RT:         return "RT";
    case PAD_BACK:       return "View";
    case PAD_START:      return "Menu";
    case PAD_L3:         return "L3";
    case PAD_R3:         return "R3";
    case PAD_DPAD_UP:    return "D-Pad Up";
    case PAD_DPAD_DOWN:  return "D-Pad Down";
    case PAD_DPAD_LEFT:  return "D-Pad Left";
    case PAD_DPAD_RIGHT: return "D-Pad Right";
    default: return "---";
    }
}

namespace {

enum OptTab : int {
    OPT_TAB_DISPLAY  = 0,
    OPT_TAB_GRAPHICS = 1,
    OPT_TAB_AUDIO    = 2,
    OPT_TAB_CONTROLS = 3,
    OPT_TAB_GENERAL  = 4,
    OPT_TAB_COUNT    = 5,
};

static const char *kOptTabNames[OPT_TAB_COUNT] = {
    "DISPLAY",
    "GRAPHICS",
    "AUDIO",
    "CONTROLS",
    "GENERAL",
};

static const char *kSchemeTabNames[3] = {
    "KEYBOARD & MOUSE",
    "XBOX CONTROLLER",
    "PLAYSTATION CONTROLLER",
};

enum OptRowKind : int {
    OPT_KIND_ENUM    = 0,
    OPT_KIND_SLIDER  = 1,
    OPT_KIND_KEY     = 2,
    OPT_KIND_ACTION  = 3,
    OPT_KIND_HEADER  = 4,
    OPT_KIND_PAD_KEY = 5,
    OPT_KIND_SUBMENU = 6,
};

enum OptId : int {
    OPT_HDR_INPUT = 1,
    OPT_HDR_CAMERA,
    OPT_HDR_KEYBINDS,
    OPT_HDR_GFX_UPSCALING,
    OPT_HDR_GFX_RT,
    OPT_HDR_GFX_QUALITY,
    OPT_HDR_GFX_POST,
    OPT_UI_STYLE,
    OPT_SCREEN_MODE,
    OPT_RESOLUTION,
    OPT_VSYNC,
    OPT_FPS_CAP,
    OPT_WIDESCREEN_HOR,
    OPT_UI_WIDESCREEN,
    OPT_UPSCALER,
    OPT_UPSCALE_QUALITY,
    OPT_ANTI_ALIASING,
    OPT_FRAME_GEN,
    OPT_REFLEX,
    OPT_RENDER_TIER,
    OPT_SHADOWS,
    OPT_RT_SHADOWS,
    OPT_RT_AO,
    OPT_RT_REFLECTIONS,
    OPT_RT_PATHTRACING,
    OPT_LENS_FLARE,
    OPT_NOISE_EFFECT,
    OPT_ANISO_16X,
    OPT_POSTPROCESS,
    OPT_FLASHLIGHT_BOOST,
    OPT_GAMMA,
    OPT_MASTER_VOL,
    OPT_MUSIC_VOL,
    OPT_SFX_VOL,
    OPT_SOUND_OUT,
    OPT_CONTROL_SCHEME,
    OPT_BUTTON_PROMPTS,
    OPT_CAM_MODE,
    OPT_MOUSE_SENS,
    OPT_PAD_SENS,
    OPT_INVERT_Y,
    OPT_AIM_CROSSHAIR,
    OPT_VIBRATION,
    OPT_EDIT_KEYBINDS,
    OPT_KEY_FWD,
    OPT_KEY_BACK,
    OPT_KEY_LEFT,
    OPT_KEY_RIGHT,
    OPT_KEY_AIM,
    OPT_KEY_FIRE,
    OPT_KEY_RELOAD,
    OPT_KEY_INTERACT,
    OPT_KEY_RUN,
    OPT_KEY_FREELOOK,
    OPT_KEY_FLASHLIGHT,
    OPT_KEY_INVENTORY,
    OPT_KEY_MAP,
    OPT_KEY_QSAVE,
    OPT_KEY_QLOAD,
    OPT_RESET_KB_BINDS,
    OPT_PAD_AIM,
    OPT_PAD_FIRE,
    OPT_PAD_INTERACT,
    OPT_PAD_RUN,
    OPT_PAD_RELOAD,
    OPT_PAD_FLASHLIGHT,
    OPT_PAD_INVENTORY,
    OPT_PAD_MAP,
    OPT_PAD_PAUSE,
    OPT_PAD_FREELOOK,
    OPT_PAD_CANCEL,
    OPT_RESET_PAD_BINDS,
    OPT_SUBTITLES,
    OPT_LANGUAGE,
    OPT_BLOOD_COLOR,
    OPT_BLOOD_VOL,
    OPT_WALK_RUN,
    OPT_MAP_ZOOM,
    OPT_LOW_HEALTH,
    OPT_DISPLAY_SHARP,
    OPT_CONTROL_TYPE,
    OPT_BULLET_ADJUST,
    OPT_LIFE_DISPLAY,
    OPT_BEGINNER_MODE,
    OPT_CLASSIC_BACK,
};

struct OptRowDesc {
    OptId id;
    OptRowKind kind;
    const char *label;
    const char *desc;
};

struct RenderTierDef {
    const char *name;
    uint32_t w;
    uint32_t h;
};

static const RenderTierDef kRenderTiers[5] = {
    {"Very Low",   512u,  512u},
    {"Low",       1024u, 1024u},
    {"Medium",    2048u, 1024u},
    {"High",      2048u, 2048u},
    {"Very High", 4096u, 4096u},
};

static constexpr int kOptVisibleRows = 9;
static constexpr int kOptMaxRows     = 28;

struct OptUiState {
    bool active = false;
    int last_tick_frame = -1000;
    Uint64 open_ms = 0;
    Uint64 tab_change_ms = 0;
    Uint64 last_render_ms = 0;
    bool closing = false;
    Uint64 close_ms = 0;

    int cur_tab = OPT_TAB_DISPLAY;
    bool in_keybinds_screen = false;
    int kb_saved_sel_row = 0;
    int kb_saved_scroll_top = 0;
    int sel_row = 0;
    int active_row = 0;
    int scroll_top = 0;

    OptRowDesc rows[kOptMaxRows] = {};
    int row_count = 0;

    bool capturing_key = false;
    bool capturing_is_pad = false;
    OptId capturing_id = OPT_KEY_FWD;
    bool capture_wait_release = false;
    bool native_sys_dirty = false;
    uint32_t last_input_seq = 0u;

    uint32_t pending_rr_w = 0u;
    uint32_t pending_rr_h = 0u;
    Uint64 pending_rr_apply_ms = 0u;
    Uint64 last_slider_sfx_ms = 0u;

    bool dragging_slider = false;
    int drag_row_idx = -1;

    float tab_glow[OPT_TAB_COUNT] = {};
    float scheme_glow[3] = {};
    float row_glow[kOptMaxRows] = {};
    float ctrl_btn_glow[PAD_BTN_COUNT] = {};

    bool pointer_mode = false;
    float kb_anchor_mx = -1.0f;
    float kb_anchor_my = -1.0f;
    int hover_tab = -1;
    int hover_scheme = -1;
    int hover_row = -1;
    float pending_wheel = 0.0f;

    bool prev_up = false;
    bool prev_down = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_tab_l = false;
    bool prev_tab_r = false;
    bool prev_confirm = false;
    bool prev_cancel = false;
    bool prev_del = false;
    bool prev_lmb = false;
    bool prev_rmb = false;
    Uint64 repeat_next_ms = 0;
    Uint64 lr_repeat_next_ms = 0;

    NormRect tab_rects[OPT_TAB_COUNT] = {};
    NormRect scheme_rects[3] = {};
    NormRect row_rects[kOptVisibleRows] = {};
    NormRect arrow_l_rects[kOptVisibleRows] = {};
    NormRect arrow_r_rects[kOptVisibleRows] = {};
    NormRect slider_rects[kOptVisibleRows] = {};
    int vis_row_map[kOptVisibleRows] = {};
    int vis_row_count = 0;
};

static OptUiState g_opt;

static uint8_t sdl_scancode_to_dik_opt(SDL_Scancode sc) {
    static const uint8_t kBindableDiks[] = {
        0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Du, 0x0Eu, 0x0Fu,
        0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x15u, 0x16u, 0x17u, 0x18u, 0x19u, 0x1Au, 0x1Bu, 0x1Cu, 0x1Du,
        0x1Eu, 0x1Fu, 0x20u, 0x21u, 0x22u, 0x23u, 0x24u, 0x25u, 0x26u, 0x27u, 0x28u, 0x29u, 0x2Au, 0x2Bu,
        0x2Cu, 0x2Du, 0x2Eu, 0x2Fu, 0x30u, 0x31u, 0x32u, 0x33u, 0x34u, 0x35u, 0x36u, 0x37u, 0x38u, 0x39u,
        0x3Au, 0x3Fu, 0x40u, 0x41u, 0x42u, 0x43u, 0x44u, 0x47u, 0x48u, 0x49u, 0x4Au, 0x4Bu, 0x4Cu, 0x4Du,
        0x4Eu, 0x4Fu, 0x50u, 0x51u, 0x52u, 0x53u, 0x57u, 0x58u, 0x9Cu, 0x9Du, 0xB5u, 0xB8u, 0xC7u, 0xC8u,
        0xC9u, 0xCBu, 0xCDu, 0xCFu, 0xD0u, 0xD1u, 0xD2u, 0xD3u,
    };
    for (uint8_t d : kBindableDiks) {
        if (modern_dik_to_sdl_scancode(d) == static_cast<int>(sc)) return d;
    }
    return 0u;
}

static uint8_t *keybind_ptr_for_id(OptId id, uint8_t *out_default = nullptr) {
    switch (id) {
    case OPT_KEY_FWD:        if (out_default) *out_default = 0x11u;         return &g_sh3_config.key_forward;
    case OPT_KEY_BACK:       if (out_default) *out_default = 0x1Fu;         return &g_sh3_config.key_backward;
    case OPT_KEY_LEFT:       if (out_default) *out_default = 0x1Eu;         return &g_sh3_config.key_left;
    case OPT_KEY_RIGHT:      if (out_default) *out_default = 0x20u;         return &g_sh3_config.key_right;
    case OPT_KEY_AIM:        if (out_default) *out_default = kBindMouseRMB; return &g_sh3_config.key_aim;
    case OPT_KEY_FIRE:       if (out_default) *out_default = kBindMouseLMB; return &g_sh3_config.key_fire;
    case OPT_KEY_INTERACT:   if (out_default) *out_default = 0x12u;         return &g_sh3_config.key_interact;
    case OPT_KEY_FLASHLIGHT: if (out_default) *out_default = 0x21u;         return &g_sh3_config.key_flashlight;
    case OPT_KEY_INVENTORY:  if (out_default) *out_default = 0x0Fu;         return &g_sh3_config.key_inventory;
    case OPT_KEY_RELOAD:     if (out_default) *out_default = 0x13u;         return &g_sh3_config.key_reload;
    case OPT_KEY_RUN:        if (out_default) *out_default = 0x2Au;         return &g_sh3_config.key_run;
    case OPT_KEY_MAP:        if (out_default) *out_default = 0x32u;         return &g_sh3_config.key_map;
    case OPT_KEY_FREELOOK:   if (out_default) *out_default = 0x38u;         return &g_sh3_config.key_free_look;
    case OPT_KEY_QSAVE:      if (out_default) *out_default = 0x3Fu;         return &g_sh3_config.key_quicksave;
    case OPT_KEY_QLOAD:      if (out_default) *out_default = 0x43u;         return &g_sh3_config.key_quickload;
    default: return nullptr;
    }
}

static uint8_t *pad_bind_ptr_for_id(OptId id, uint8_t *out_default = nullptr) {
    switch (id) {
    case OPT_PAD_AIM:        if (out_default) *out_default = PAD_LT;    return &g_sh3_config.pad_aim;
    case OPT_PAD_FIRE:       if (out_default) *out_default = PAD_RT;    return &g_sh3_config.pad_fire;
    case OPT_PAD_INTERACT:   if (out_default) *out_default = PAD_SOUTH; return &g_sh3_config.pad_interact;
    case OPT_PAD_RUN:        if (out_default) *out_default = PAD_L3;    return &g_sh3_config.pad_run;
    case OPT_PAD_RELOAD:     if (out_default) *out_default = PAD_WEST;  return &g_sh3_config.pad_reload;
    case OPT_PAD_FLASHLIGHT: if (out_default) *out_default = PAD_RB;    return &g_sh3_config.pad_flashlight;
    case OPT_PAD_INVENTORY:  if (out_default) *out_default = PAD_NORTH; return &g_sh3_config.pad_inventory;
    case OPT_PAD_MAP:        if (out_default) *out_default = PAD_BACK;  return &g_sh3_config.pad_map;
    case OPT_PAD_PAUSE:      if (out_default) *out_default = PAD_START; return &g_sh3_config.pad_pause;
    case OPT_PAD_FREELOOK:   if (out_default) *out_default = PAD_R3;    return &g_sh3_config.pad_free_look;
    case OPT_PAD_CANCEL:     if (out_default) *out_default = PAD_EAST;  return &g_sh3_config.pad_cancel;
    default: return nullptr;
    }
}

static int opt_visible_row_cap(void) {
    return kOptVisibleRows;
}

static bool opt_row_selectable(int idx) {
    return idx >= 0 && idx < g_opt.row_count && g_opt.rows[idx].kind != OPT_KIND_HEADER;
}

static int find_first_selectable_opt_row(void) {
    for (int i = 0; i < g_opt.row_count; i++) {
        if (opt_row_selectable(i)) return i;
    }
    return 0;
}

static int step_selectable_opt_row(int cur, int dir) {
    if (g_opt.row_count <= 0) return 0;
    for (int step = 1; step <= g_opt.row_count; step++) {
        int cand = (cur + dir * step + g_opt.row_count * 4) % g_opt.row_count;
        if (opt_row_selectable(cand)) return cand;
    }
    return cur;
}

static int current_render_tier(void) {
    uint32_t w = g_sh3_config.render_res_w ? g_sh3_config.render_res_w : g_sh3_config.stats.render_res_w;
    uint32_t h = g_sh3_config.render_res_h ? g_sh3_config.render_res_h : g_sh3_config.stats.render_res_h;
    if (w >= 3072u) return 4;
    if (w >= 2048u && h >= 1536u) return 3;
    if (w >= 2048u) return 2;
    if (w >= 1024u) return 1;
    return 0;
}

static void apply_sh3_u32_setter(uint32_t fn_va, uint32_t arg) {
    InvGuestGuard guard;
    guest_call(fn_va, 1, &arg, 0);
    if (fn_va != 0x0060B360u) {
        g_opt.native_sys_dirty = true;
    }
}

static void apply_sh3_ini_int(uint32_t key_va, uint32_t val) {
    InvGuestGuard guard;
    uint32_t a[2] = {key_va, val};
    guest_call(0x005F04B0u, 2, a, 0);
}

static void apply_sh3_ini_float(uint32_t key_va, float val) {
    InvGuestGuard guard;
    uint32_t bits = 0u;
    memcpy(&bits, &val, 4);
    uint32_t a[2] = {key_va, bits};
    guest_call(0x005F05B0u, 2, a, 0);
}

static void apply_sh3_volume_float(uint32_t fn_va, float vol01) {
    InvGuestGuard guard;
    uint32_t bits = 0u;
    memcpy(&bits, &vol01, 4);
    guest_call(fn_va, 1, &bits, 0);
}

static void play_opt_sfx(uint32_t sfx_id) {
    InvGuestGuard guard;
    uint32_t a[3] = {sfx_id, 0x3F800000u, 0u};
    guest_call(0x0046CD50u, 3, a, 0);
}

static void play_opt_slider_sfx(uint32_t sfx_id, float vol, Uint64 cooldown_ms) {
    Uint64 now_ms = SDL_GetTicks();
    if (g_opt.last_slider_sfx_ms != 0u && now_ms < g_opt.last_slider_sfx_ms + cooldown_ms) {
        return;
    }
    g_opt.last_slider_sfx_ms = now_ms;
    InvGuestGuard guard;
    uint32_t vol_bits = 0u;
    memcpy(&vol_bits, &vol, 4);
    uint32_t a[3] = {sfx_id, vol_bits, 0u};
    guest_call(0x0046CD50u, 3, a, 0);
}

static void flush_pending_render_res_if_ready(Uint64 now_ms, bool force) {
    if (g_opt.pending_rr_w >= 256u && g_opt.pending_rr_h >= 256u) {
        if (force || now_ms >= g_opt.pending_rr_apply_ms) {
            g_sh3_config.pending_render_w = g_opt.pending_rr_w;
            g_sh3_config.pending_render_h = g_opt.pending_rr_h;
            g_opt.pending_rr_w = 0u;
            g_opt.pending_rr_h = 0u;
            g_opt.pending_rr_apply_ms = 0u;
        }
    }
}

static void build_opt_rows_for_tab(int tab) {
    int n = 0;
    auto push = [&](OptId id, OptRowKind kind, const char *lbl, const char *desc) {
        if (n < kOptMaxRows) {
            g_opt.rows[n++] = {id, kind, lbl, desc};
        }
    };

    switch (tab) {
    case OPT_TAB_DISPLAY:
        push(OPT_UI_STYLE,       OPT_KIND_ENUM, "UI Style",              "Switch between Definitive Edition UI and Original 2003 Classic UI.");
        push(OPT_SCREEN_MODE,    OPT_KIND_ENUM, "Screen Mode",           "Switch between Windowed, Borderless, and Full Screen display.");
        push(OPT_RESOLUTION,     OPT_KIND_ENUM, "Resolution",            "Sets the display output resolution.");
        push(OPT_VSYNC,          OPT_KIND_ENUM, "VSync",                 "Synchronizes frame presentation with your monitor refresh rate.");
        push(OPT_FPS_CAP,        OPT_KIND_ENUM, "Frame Rate Limit",      "Sets the maximum frame rate target for the game.");
        push(OPT_WIDESCREEN_HOR, OPT_KIND_ENUM, "Widescreen (Hor+)",     "Expands the horizontal field of view for widescreen monitors.");
        push(OPT_UI_WIDESCREEN,  OPT_KIND_ENUM, "Borderless 16:9 Menus", "Expands menu backdrops edge-to-edge without side black bars.");
        break;

    case OPT_TAB_GRAPHICS: {
        int um = std::clamp(g_sh3_config.dx12_upscaler, 0, 3);
        push(OPT_HDR_GFX_UPSCALING, OPT_KIND_HEADER, "UPSCALING & PERFORMANCE", "");
        push(OPT_UPSCALER,         OPT_KIND_ENUM,   "Upscaler",              "Selects Off, NVIDIA DLSS, NVIDIA DLAA, or AMD FidelityFX FSR.");
        if (um == UPSCALER_DLSS || um == UPSCALER_FSR) {
            push(OPT_UPSCALE_QUALITY, OPT_KIND_ENUM, "Upscaler Quality",     "Adjusts internal resolution scaling preset for DLSS or FSR.");
        }
        push(OPT_ANTI_ALIASING,    OPT_KIND_ENUM,   "Anti-Aliasing",         "Selects Off, FXAA, 3-pass SMAA, Hardware MSAA 2x/4x, DLAA, or FSR Native AA.");
        if (dx_upscaler_fg_any_available()) {
            push(OPT_FRAME_GEN,    OPT_KIND_ENUM,   "Frame Generation",      "Generates intermediate frames via NVIDIA DLSS-G or AMD FSR Frame Gen.");
        }
        if (dx_upscaler_reflex_available()) {
            push(OPT_REFLEX,       OPT_KIND_ENUM,   "NVIDIA Reflex",         "Reduces system render latency on NVIDIA GPUs.");
        }
        push(OPT_RENDER_TIER,      OPT_KIND_ENUM,   "Render Resolution",     "Internal DirectX 12 render resolution (managed automatically while upscaling).");
        if (dx_rt_supported()) {
            push(OPT_HDR_GFX_RT,     OPT_KIND_HEADER, "RAY TRACING", "");
            push(OPT_RT_SHADOWS,     OPT_KIND_ENUM, "RT Flashlight Shadows", "DXR 1.1 soft ray-traced shadows cast by Heather's flashlight.");
            push(OPT_RT_AO,          OPT_KIND_ENUM, "RT Ambient Occlusion",  "DXR 1.1 ray-traced contact shadows in corners, corridors, and creases.");
            push(OPT_RT_REFLECTIONS, OPT_KIND_ENUM, "RT Wet Reflections",    "DXR 1.1 glossy ray-traced reflections on damp floors and puddles.");
            push(OPT_RT_PATHTRACING, OPT_KIND_ENUM, "RT Path Tracing (Exp)", "Experimental multi-bounce DXR 1.1 path-traced indirect lighting.");
        }
        push(OPT_HDR_GFX_QUALITY,  OPT_KIND_HEADER, "QUALITY & LIGHTING", "");
        push(OPT_SHADOWS,          OPT_KIND_ENUM,   "Real-Time Shadows",     "Enables dynamic real-time character and flashlight shadows.");
        push(OPT_ANISO_16X,        OPT_KIND_ENUM,   "Anisotropic Filtering", "Sharpens floor and wall textures viewed at oblique angles.");
        push(OPT_LENS_FLARE,       OPT_KIND_ENUM,   "Lens Flare",            "Controls flashlight and light-source lens flare quality.");
        push(OPT_HDR_GFX_POST,     OPT_KIND_HEADER, "POST-PROCESSING & CALIBRATION", "");
        push(OPT_POSTPROCESS,      OPT_KIND_ENUM,   "Post-Processing",       "Toggles DirectX 12 adaptive sharpening and subtle color grading.");
        push(OPT_NOISE_EFFECT,     OPT_KIND_ENUM,   "Noise Effect",          "Toggles Silent Hill 3's signature film grain screen filter.");
        push(OPT_FLASHLIGHT_BOOST, OPT_KIND_SLIDER, "Flashlight Intensity",  "Adjusts the brightness of Heather's pocket flashlight.");
        push(OPT_GAMMA,            OPT_KIND_SLIDER, "Gamma",                 "Adjusts overall display brightness and gamma curve.");
        break;
    }

    case OPT_TAB_AUDIO:
        push(OPT_MASTER_VOL, OPT_KIND_SLIDER, "Master Volume", "Adjusts overall master volume for all game audio.");
        push(OPT_MUSIC_VOL,  OPT_KIND_SLIDER, "Music Volume",  "Adjusts background music and ambient soundtrack volume.");
        push(OPT_SFX_VOL,    OPT_KIND_SLIDER, "SFX Volume",    "Adjusts sound effects, footsteps, weapons, and menu audio.");
        push(OPT_SOUND_OUT,  OPT_KIND_ENUM,   "Sound Output",  "Selects Stereo or Monaural audio output mixing.");
        break;

    case OPT_TAB_CONTROLS:
        if (g_opt.in_keybinds_screen) {
            if (g_sh3_config.control_scheme == SCHEME_KB_MOUSE) {
                push(OPT_KEY_FWD,        OPT_KIND_KEY,    "Move Forward",      "Rebind the Move Forward key or mouse button.");
                push(OPT_KEY_BACK,       OPT_KIND_KEY,    "Move Backward",     "Rebind the Move Backward key or mouse button.");
                push(OPT_KEY_LEFT,       OPT_KIND_KEY,    "Move Left",         "Rebind the Move Left / Strafe Left key or mouse button.");
                push(OPT_KEY_RIGHT,      OPT_KIND_KEY,    "Move Right",        "Rebind the Move Right / Strafe Right key or mouse button.");
                push(OPT_KEY_AIM,        OPT_KIND_KEY,    "Aim Weapon",        "Hold to raise and aim Heather's equipped weapon.");
                push(OPT_KEY_FIRE,       OPT_KIND_KEY,    "Fire / Attack",     "Fire an aimed firearm or swing a melee weapon.");
                push(OPT_KEY_RELOAD,     OPT_KIND_KEY,    "Reload Weapon",     "Reload Heather's currently equipped firearm.");
                push(OPT_KEY_INTERACT,   OPT_KIND_KEY,    "Interact / Action", "Examine objects, open doors, and pick up items.");
                push(OPT_KEY_RUN,        OPT_KIND_KEY,    "Run / Dash",        "Hold to sprint or guard during movement.");
                push(OPT_KEY_FREELOOK,   OPT_KIND_KEY,    "Free Look",         "Hold to look around freely without turning Heather's body.");
                push(OPT_KEY_FLASHLIGHT, OPT_KIND_KEY,    "Flashlight",        "Toggle Heather's pocket flashlight on or off.");
                push(OPT_KEY_INVENTORY,  OPT_KIND_KEY,    "Inventory",         "Open Heather's status, items, weapons, and supplies.");
                push(OPT_KEY_MAP,        OPT_KIND_KEY,    "Map",               "Open the current area map directly.");
                push(OPT_KEY_QSAVE,      OPT_KIND_KEY,    "Quick Save",        "Quickly save progress at supported locations.");
                push(OPT_KEY_QLOAD,      OPT_KIND_KEY,    "Quick Load",        "Quickly reload the most recent quick save.");
                push(OPT_RESET_KB_BINDS, OPT_KIND_ACTION, "Reset to Defaults", "Restore all Keyboard & Mouse bindings to their defaults.");
            } else {
                push(OPT_PAD_AIM,         OPT_KIND_PAD_KEY, "Aim Weapon",        "Hold to raise and aim Heather's equipped weapon.");
                push(OPT_PAD_FIRE,        OPT_KIND_PAD_KEY, "Fire / Attack",     "Fire an aimed firearm or swing a melee weapon.");
                push(OPT_PAD_INTERACT,    OPT_KIND_PAD_KEY, "Interact / Action", "Examine objects, open doors, and pick up items.");
                push(OPT_PAD_RUN,         OPT_KIND_PAD_KEY, "Run / Dash",        "Click or hold L3 to sprint while moving (rebindable to any button).");
                push(OPT_PAD_RELOAD,      OPT_KIND_PAD_KEY, "Reload Weapon",     "Reload Heather's currently equipped firearm.");
                push(OPT_PAD_FLASHLIGHT,  OPT_KIND_PAD_KEY, "Flashlight",        "Toggle Heather's pocket flashlight on or off.");
                push(OPT_PAD_INVENTORY,   OPT_KIND_PAD_KEY, "Inventory",         "Open Heather's status, items, weapons, and supplies.");
                push(OPT_PAD_MAP,         OPT_KIND_PAD_KEY, "Map",               "Open the current area map directly.");
                push(OPT_PAD_PAUSE,       OPT_KIND_PAD_KEY, "Pause Menu",        "Pause gameplay and open the pause menu.");
                push(OPT_PAD_FREELOOK,    OPT_KIND_PAD_KEY, "Free Look",         "Hold to look around freely without turning Heather's body.");
                push(OPT_PAD_CANCEL,      OPT_KIND_PAD_KEY, "Cancel / Back",     "Cancel actions or step back in menus.");
                push(OPT_RESET_PAD_BINDS, OPT_KIND_ACTION,  "Reset to Defaults", "Restore all Controller bindings to their defaults.");
            }
        } else {
            push(OPT_HDR_INPUT,      OPT_KIND_HEADER,  "INPUT",             "");
            push(OPT_CONTROL_SCHEME, OPT_KIND_ENUM,    "Control Scheme",    "Select Keyboard & Mouse, Xbox Controller, or PlayStation Controller layout.");
            push(OPT_BUTTON_PROMPTS, OPT_KIND_ENUM,    "Button Prompts",    "Choose Auto live device detection or force Keyboard, Xbox, or PlayStation icons.");
            push(OPT_HDR_CAMERA,     OPT_KIND_HEADER,  "CAMERA & AIM",      "");
            push(OPT_CAM_MODE,       OPT_KIND_ENUM,    "Camera Mode",       "Choose Modern Over-the-Shoulder camera or Original fixed angles.");
            if (g_sh3_config.control_scheme == SCHEME_KB_MOUSE) {
                push(OPT_MOUSE_SENS, OPT_KIND_SLIDER,  "Mouse Sensitivity",      "Adjusts mouse camera look and free-aim sensitivity.");
            } else {
                push(OPT_PAD_SENS,   OPT_KIND_SLIDER,  "Controller Sensitivity", "Adjusts right-stick camera look and aiming sensitivity.");
            }
            push(OPT_INVERT_Y,       OPT_KIND_ENUM,    "Invert Y-Axis",     "Inverts vertical camera look and aiming direction.");
            push(OPT_AIM_CROSSHAIR,  OPT_KIND_ENUM,    "Aim Crosshair",     "Displays a clean aiming reticle while readying a firearm.");
            if (g_sh3_config.control_scheme != SCHEME_KB_MOUSE) {
                push(OPT_VIBRATION,  OPT_KIND_ENUM,    "Vibration",         "Adjusts controller force-feedback vibration intensity.");
            }
            push(OPT_HDR_KEYBINDS,   OPT_KIND_HEADER,  "KEYBINDINGS",       "");
            push(OPT_EDIT_KEYBINDS,  OPT_KIND_SUBMENU, "Edit Keybindings",  "Open the dedicated keybindings menu for Keyboard & Mouse or Controllers.");
        }
        break;

    case OPT_TAB_GENERAL:
        push(OPT_SUBTITLES,     OPT_KIND_ENUM, "Subtitles",            "Toggles dialogue and cutscene subtitles on or off.");
        push(OPT_LANGUAGE,      OPT_KIND_ENUM, "Language",             "Selects the in-game text and subtitle language.");
        push(OPT_BLOOD_COLOR,   OPT_KIND_ENUM, "Blood Color",          "Changes the color of blood effects in the game.");
        push(OPT_BLOOD_VOL,     OPT_KIND_ENUM, "Blood Volume",         "Adjusts the amount of blood displayed during combat.");
        push(OPT_WALK_RUN,      OPT_KIND_ENUM, "Walk / Run Control",   "Normal holds Run to sprint; Reverse runs by default.");
        push(OPT_MAP_ZOOM,      OPT_KIND_ENUM, "Default Map Zoom",     "Sets whether the area map opens zoomed in or zoomed out.");
        push(OPT_LOW_HEALTH,    OPT_KIND_ENUM, "Low Health Indicator", "Displays a subtle on-screen warning when Heather's health is critical.");
        push(OPT_DISPLAY_SHARP, OPT_KIND_ENUM, "Display Sharpness",    "Selects Normal soft or Sharp crisp native display filtering.");
        push(OPT_CONTROL_TYPE,  OPT_KIND_ENUM, "Classic Control Type", "Sets 2D camera-relative or 3D tank controls when in Original camera.");
        if (MEM8(0x00BCC194u) != 0u) {
            push(OPT_BULLET_ADJUST, OPT_KIND_ENUM, "Bullet Adjust", "Multiplies ammunition pickups found throughout the world.");
        }
        if (MEM8(0x00BCC195u) != 0u) {
            push(OPT_LIFE_DISPLAY, OPT_KIND_ENUM, "Life Display", "Displays Heather's health gauge on screen during gameplay.");
        }
        if (MEM8(0x00BCC196u) != 0u) {
            push(OPT_BEGINNER_MODE, OPT_KIND_ENUM, "Beginner Mode", "Reduces enemy difficulty to Beginner action level.");
        }
        break;
    }

    g_opt.row_count = n;
    if (g_opt.sel_row >= n) g_opt.sel_row = std::max(0, n - 1);
    if (!opt_row_selectable(g_opt.sel_row)) g_opt.sel_row = find_first_selectable_opt_row();
    if (g_opt.active_row >= n || (g_opt.active_row >= 0 && !opt_row_selectable(g_opt.active_row))) {
        g_opt.active_row = g_opt.pointer_mode ? -1 : g_opt.sel_row;
    }
    int vis_cap = opt_visible_row_cap();
    int max_scroll = std::max(0, n - vis_cap);
    if (g_opt.scroll_top > max_scroll) g_opt.scroll_top = max_scroll;
    if (g_opt.scroll_top < 0) g_opt.scroll_top = 0;
}

static void ensure_opt_sel_visible(void) {
    int vis_cap = opt_visible_row_cap();
    if (g_opt.sel_row < g_opt.scroll_top) {
        g_opt.scroll_top = g_opt.sel_row;
        if (g_opt.scroll_top > 0 && g_opt.rows[g_opt.scroll_top - 1].kind == OPT_KIND_HEADER) {
            g_opt.scroll_top--;
        }
    } else if (g_opt.sel_row >= g_opt.scroll_top + vis_cap) {
        g_opt.scroll_top = g_opt.sel_row - vis_cap + 1;
    }
    int max_scroll = std::max(0, g_opt.row_count - vis_cap);
    if (g_opt.scroll_top > max_scroll) g_opt.scroll_top = max_scroll;
    if (g_opt.scroll_top < 0) g_opt.scroll_top = 0;
}

static void format_opt_value(OptId id, char *buf, size_t cap, float *out_slider_t = nullptr) {
    if (out_slider_t) *out_slider_t = 0.0f;
    switch (id) {
    case OPT_UI_STYLE:
        snprintf(buf, cap, "%s", g_sh3_config.modern_mode ? "Definitive" : "Classic");
        break;
    case OPT_CLASSIC_BACK:
        buf[0] = '\0';
        break;
    case OPT_SCREEN_MODE: {
        static const char *kModes[3] = {"Windowed", "Borderless", "Full Screen"};
        int sm = std::clamp(g_sh3_config.screen_mode, 0, 2);
        snprintf(buf, cap, "%s", kModes[sm]);
        break;
    }
    case OPT_RESOLUTION: {
        uint32_t w = g_sh3_config.default_game_w ? g_sh3_config.default_game_w : 1920u;
        uint32_t h = g_sh3_config.default_game_h ? g_sh3_config.default_game_h : 1080u;
        snprintf(buf, cap, "%u x %u", w, h);
        break;
    }
    case OPT_VSYNC:          snprintf(buf, cap, "%s", g_sh3_config.vsync ? "On" : "Off"); break;
    case OPT_FPS_CAP: {
        static const char *kFps[5] = {"60 FPS", "30 FPS", "Uncapped", "120 FPS", "144 FPS"};
        int fc = std::clamp(g_sh3_config.fps_cap, 0, 4);
        snprintf(buf, cap, "%s", kFps[fc]);
        break;
    }
    case OPT_WIDESCREEN_HOR: snprintf(buf, cap, "%s", g_sh3_config.widescreen_fix ? "On" : "Off"); break;
    case OPT_UI_WIDESCREEN:  snprintf(buf, cap, "%s", g_sh3_config.modern_ui_widescreen ? "On" : "Off"); break;

    case OPT_UPSCALER: {
        static const char *kUp[4] = {"Off", "DLSS", "DLAA", "FSR"};
        int um = std::clamp(g_sh3_config.dx12_upscaler, 0, 3);
        snprintf(buf, cap, "%s", kUp[um]);
        break;
    }
    case OPT_UPSCALE_QUALITY: {
        int um = std::clamp(g_sh3_config.dx12_upscaler, 0, 3);
        if (um == UPSCALER_OFF) {
            snprintf(buf, cap, "Off");
        } else if (um == UPSCALER_DLAA) {
            snprintf(buf, cap, "Native (DLAA)");
        } else {
            static const char *kQual[5] = {"Quality", "Balanced", "Performance", "Ultra Perf", "Native AA"};
            int q = std::clamp(g_sh3_config.dx12_upscale_quality, 0, (um == UPSCALER_FSR) ? 4 : 3);
            snprintf(buf, cap, "%s", kQual[q]);
        }
        break;
    }
    case OPT_ANTI_ALIASING: {
        int um = std::clamp(g_sh3_config.dx12_upscaler, 0, 3);
        if (um == UPSCALER_DLSS) {
            snprintf(buf, cap, "Auto (DLSS)");
        } else if (um == UPSCALER_FSR) {
            snprintf(buf, cap, "Auto (FSR)");
        } else if (um == UPSCALER_DLAA) {
            snprintf(buf, cap, "DLAA");
        } else {
            static const char *kAa[7] = {"Off", "FXAA", "SMAA", "MSAA 2x", "MSAA 4x", "DLAA", "FSR Native AA"};
            int am = std::clamp(g_sh3_config.dx12_aa_mode, 0, 6);
            snprintf(buf, cap, "%s", kAa[am]);
        }
        break;
    }
    case OPT_FRAME_GEN:
        if (!dx_upscaler_fg_any_available()) {
            snprintf(buf, cap, "Unavailable");
        } else if (g_sh3_config.dx12_frame_gen) {
            snprintf(buf, cap, "%s", dx_upscaler_fg_resolved_label());
        } else {
            snprintf(buf, cap, "Off");
        }
        break;
    case OPT_REFLEX: {
        static const char *kRef[3] = {"Off", "On", "On + Boost"};
        int rm = std::clamp(g_sh3_config.dx12_reflex, 0, 2);
        bool fg_forces_reflex = g_sh3_config.dx12_frame_gen && dx_upscaler_dlssg_available() &&
                                g_sh3_config.dx12_upscaler != UPSCALER_FSR &&
                                g_sh3_config.dx12_fg_backend != FG_BACKEND_FSR_FG;
        if (fg_forces_reflex && rm == REFLEX_OFF) {
            snprintf(buf, cap, "On (DLSS FG)");
        } else {
            snprintf(buf, cap, "%s", kRef[rm]);
        }
        break;
    }
    case OPT_RENDER_TIER:
        if (dx_upscaler_is_scaling_active()) {
            uint32_t rw = g_sh3_config.stats.upscale_in_w ? g_sh3_config.stats.upscale_in_w : g_sh3_config.stats.render_res_w;
            uint32_t rh = g_sh3_config.stats.upscale_in_h ? g_sh3_config.stats.upscale_in_h : g_sh3_config.stats.render_res_h;
            if (rw > 0u && rh > 0u) snprintf(buf, cap, "Auto (%ux%u)", rw, rh);
            else snprintf(buf, cap, "Auto (Upscaler)");
        } else {
            snprintf(buf, cap, "%s", kRenderTiers[current_render_tier()].name);
        }
        break;
    case OPT_SHADOWS:        snprintf(buf, cap, "%s", (MEM8(0x00BCC1BAu) == 0u) ? "On" : "Off"); break;
    case OPT_RT_SHADOWS:     snprintf(buf, cap, "%s", g_sh3_config.dx12_rt_shadows ? "On" : "Off"); break;
    case OPT_RT_AO:          snprintf(buf, cap, "%s", g_sh3_config.dx12_rt_ao ? "On" : "Off"); break;
    case OPT_RT_REFLECTIONS: snprintf(buf, cap, "%s", g_sh3_config.dx12_rt_reflections ? "On" : "Off"); break;
    case OPT_RT_PATHTRACING: snprintf(buf, cap, "%s", g_sh3_config.dx12_rt_pathtracing ? "On" : "Off"); break;
    case OPT_LENS_FLARE:     snprintf(buf, cap, "%s", (MEM8(0x00BCC1B9u) == 0u) ? "High" : "Low"); break;
    case OPT_NOISE_EFFECT:   snprintf(buf, cap, "%s", (MEM8(0x00BCC1AEu) != 0u) ? "On" : "Off"); break;
    case OPT_ANISO_16X:      snprintf(buf, cap, "%s", g_sh3_config.dx12_aniso_16x ? "16x" : "Off"); break;
    case OPT_POSTPROCESS:    snprintf(buf, cap, "%s", g_sh3_config.dx12_postprocess ? "On" : "Off"); break;
    case OPT_FLASHLIGHT_BOOST: {
        float v = clamp_f(g_sh3_config.dx12_flashlight_boost, 0.5f, 2.2f);
        if (out_slider_t) *out_slider_t = (v - 0.5f) / (2.2f - 0.5f);
        snprintf(buf, cap, "%.2fx", v);
        break;
    }
    case OPT_GAMMA: {
        float v = clamp_f(g_sh3_config.dx12_gamma, 0.5f, 2.0f);
        if (out_slider_t) *out_slider_t = (v - 0.5f) / (2.0f - 0.5f);
        snprintf(buf, cap, "%.1f", v);
        break;
    }

    case OPT_MASTER_VOL: {
        float v = clamp_f(g_sh3_config.master_volume, 0.0f, 1.0f);
        if (out_slider_t) *out_slider_t = v;
        snprintf(buf, cap, "%d%%", static_cast<int>(v * 100.0f + 0.5f));
        break;
    }
    case OPT_MUSIC_VOL: {
        int v = std::clamp(static_cast<int>(MEM8(0x00BCC1A6u)), 0, 15);
        if (out_slider_t) *out_slider_t = static_cast<float>(v) / 15.0f;
        snprintf(buf, cap, "%d%%", static_cast<int>((static_cast<float>(v) / 15.0f) * 100.0f + 0.5f));
        break;
    }
    case OPT_SFX_VOL: {
        int v = std::clamp(static_cast<int>(MEM8(0x00BCC1A7u)), 0, 15);
        if (out_slider_t) *out_slider_t = static_cast<float>(v) / 15.0f;
        snprintf(buf, cap, "%d%%", static_cast<int>((static_cast<float>(v) / 15.0f) * 100.0f + 0.5f));
        break;
    }
    case OPT_SOUND_OUT:      snprintf(buf, cap, "%s", (MEM8(0x00BCC1A5u) == 0u) ? "Stereo" : "Monaural"); break;

    case OPT_CONTROL_SCHEME: {
        static const char *kSchemes[3] = {"Keyboard & Mouse", "Xbox Controller", "PlayStation Controller"};
        int cs = std::clamp(g_sh3_config.control_scheme, 0, 2);
        snprintf(buf, cap, "%s", kSchemes[cs]);
        break;
    }
    case OPT_BUTTON_PROMPTS: {
        static const char *kPrompts[4] = {"Auto", "Keyboard", "Xbox", "PlayStation"};
        int bp = std::clamp(g_sh3_config.button_prompts, 0, 3);
        snprintf(buf, cap, "%s", kPrompts[bp]);
        break;
    }
    case OPT_CAM_MODE:       snprintf(buf, cap, "%s", g_sh3_config.camera_mode == CAM_OTS ? "Over-the-Shoulder" : "Original"); break;
    case OPT_MOUSE_SENS: {
        float v = clamp_f(g_sh3_config.mouse_sensitivity, 0.2f, 3.0f);
        if (out_slider_t) *out_slider_t = (v - 0.2f) / (3.0f - 0.2f);
        snprintf(buf, cap, "%.2f", v);
        break;
    }
    case OPT_PAD_SENS: {
        float v = clamp_f(g_sh3_config.controller_sensitivity, 0.2f, 3.0f);
        if (out_slider_t) *out_slider_t = (v - 0.2f) / (3.0f - 0.2f);
        snprintf(buf, cap, "%.2f", v);
        break;
    }
    case OPT_INVERT_Y:       snprintf(buf, cap, "%s", g_sh3_config.invert_y ? "On" : "Off"); break;
    case OPT_AIM_CROSSHAIR:  snprintf(buf, cap, "%s", g_sh3_config.modern_hud ? "On" : "Off"); break;
    case OPT_VIBRATION: {
        static const char *kVib[4] = {"Off", "Soft", "Normal", "Hard"};
        int v = std::clamp(static_cast<int>(MEM8(0x00BCC1A4u)), 0, 3);
        snprintf(buf, cap, "%s", kVib[v]);
        break;
    }
    case OPT_EDIT_KEYBINDS: {
        static const char *kShortScheme[3] = {"Keyboard & Mouse", "Xbox Controller", "PlayStation"};
        int cs = std::clamp(g_sh3_config.control_scheme, 0, 2);
        snprintf(buf, cap, "%s", kShortScheme[cs]);
        break;
    }
    case OPT_RESET_KB_BINDS:
    case OPT_RESET_PAD_BINDS:
        snprintf(buf, cap, "Restore Defaults");
        break;

    case OPT_SUBTITLES:      snprintf(buf, cap, "%s", (MEM8(0x00BCC1A2u) == 1u) ? "On" : "Off"); break;
    case OPT_LANGUAGE: {
        static const char *kLang[8] = {"Japanese", "English", "French", "German", "Italian", "Spanish", "Korean", "Chinese"};
        int v = std::clamp(static_cast<int>(MEM8(0x070E66B1u)), 0, 7);
        snprintf(buf, cap, "%s", kLang[v]);
        break;
    }
    case OPT_BLOOD_COLOR: {
        static const char *kBC[4] = {"Normal", "Green", "Violet", "Black"};
        int v = std::clamp(static_cast<int>(MEM8(0x00BCC1AAu)), 0, 3);
        snprintf(buf, cap, "%s", kBC[v]);
        break;
    }
    case OPT_BLOOD_VOL: {
        static const char *kBV[3] = {"Little", "Normal", "Much"};
        int v = std::clamp(static_cast<int>(MEM8(0x00BCC1ABu)), 0, 2);
        snprintf(buf, cap, "%s", kBV[v]);
        break;
    }
    case OPT_WALK_RUN:       snprintf(buf, cap, "%s", (MEM8(0x00BCC1ACu) == 0u) ? "Normal" : "Reverse"); break;
    case OPT_MAP_ZOOM:       snprintf(buf, cap, "%s", (MEM8(0x00BCC1ADu) == 0u) ? "Zoom In" : "Zoom Out"); break;
    case OPT_LOW_HEALTH:     snprintf(buf, cap, "%s", (MEM8(0x00BCC1B0u) != 0u) ? "On" : "Off"); break;
    case OPT_DISPLAY_SHARP:  snprintf(buf, cap, "%s", (MEM8(0x00BCC1AFu) == 0u) ? "Normal" : "Sharp"); break;
    case OPT_CONTROL_TYPE:   snprintf(buf, cap, "%s", (MEM8(0x00BCC1A8u) == 0u) ? "3D Type" : "2D Type"); break;
    case OPT_BULLET_ADJUST: {
        int v = std::clamp(static_cast<int>(MEM8(0x00BCC1B1u)), 1, 5);
        snprintf(buf, cap, "x%d", v);
        break;
    }
    case OPT_LIFE_DISPLAY:   snprintf(buf, cap, "%s", (MEM8(0x00BCC1B2u) != 0u) ? "On" : "Off"); break;
    case OPT_BEGINNER_MODE:  snprintf(buf, cap, "%s", (MEM8(0x00BCC1B3u) != 0u) ? "On" : "Off"); break;

    default: {
        uint8_t *kp = keybind_ptr_for_id(id);
        if (kp) {
            if (g_opt.capturing_key && !g_opt.capturing_is_pad && g_opt.capturing_id == id) {
                snprintf(buf, cap, "Press key / mouse...");
            } else {
                snprintf(buf, cap, "%s", modern_dik_display_name(*kp));
            }
            break;
        }
        uint8_t *pp = pad_bind_ptr_for_id(id);
        if (pp) {
            bool is_ps = (g_sh3_config.control_scheme == SCHEME_PS);
            if (g_opt.capturing_key && g_opt.capturing_is_pad && g_opt.capturing_id == id) {
                snprintf(buf, cap, "Press button...");
            } else {
                snprintf(buf, cap, "%s", modern_pad_btn_name(*pp, is_ps));
            }
            break;
        }
        buf[0] = '\0';
        break;
    }
    }
}

static void set_opt_slider_norm(OptId id, float t, bool play_tick) {
    t = clamp_f(t, 0.0f, 1.0f);
    switch (id) {
    case OPT_FLASHLIGHT_BOOST: {
        float v = 0.5f + t * (2.2f - 0.5f);
        v = floorf(v * 20.0f + 0.5f) / 20.0f;
        if (fabsf(v - g_sh3_config.dx12_flashlight_boost) > 0.001f) {
            g_sh3_config.dx12_flashlight_boost = v;
            if (play_tick) play_opt_slider_sfx(5u, 0.65f, 140u);
        }
        break;
    }
    case OPT_GAMMA: {
        float v = 0.5f + t * (2.0f - 0.5f);
        v = floorf(v * 20.0f + 0.5f) / 20.0f;
        if (fabsf(v - g_sh3_config.dx12_gamma) > 0.001f) {
            g_sh3_config.dx12_gamma = v;
            MEMF(0x00BCC098u) = v;
            MEMF(0x00BCC09Cu) = v;
            MEMF(0x00BCC0A0u) = v;
            apply_sh3_ini_float(0x0068EEA8u, v);
            apply_sh3_ini_float(0x0068EEA0u, v);
            apply_sh3_ini_float(0x0068EE98u, v);
            if (play_tick) play_opt_slider_sfx(5u, 0.65f, 140u);
        }
        break;
    }
    case OPT_MASTER_VOL: {
        float v = floorf(t * 20.0f + 0.5f) / 20.0f;
        if (fabsf(v - g_sh3_config.master_volume) > 0.001f) {
            g_sh3_config.master_volume = v;
            if (play_tick) play_opt_slider_sfx(7u, 0.56f, 240u);
        }
        break;
    }
    case OPT_MUSIC_VOL: {
        int iv = std::clamp(static_cast<int>(t * 15.0f + 0.5f), 0, 15);
        if (iv != static_cast<int>(MEM8(0x00BCC1A6u))) {
            MEM8(0x00BCC1A6u) = static_cast<uint8_t>(iv);
            g_sh3_config.sh3_music_volume = iv;
            apply_sh3_u32_setter(0x0060D130u, static_cast<uint32_t>(iv));
            apply_sh3_volume_float(0x0046DC00u, static_cast<float>(iv) / 15.0f);
            if (play_tick) play_opt_slider_sfx(5u, 0.55f, 180u);
        }
        break;
    }
    case OPT_SFX_VOL: {
        int iv = std::clamp(static_cast<int>(t * 15.0f + 0.5f), 0, 15);
        if (iv != static_cast<int>(MEM8(0x00BCC1A7u))) {
            MEM8(0x00BCC1A7u) = static_cast<uint8_t>(iv);
            g_sh3_config.sh3_sfx_volume = iv;
            apply_sh3_u32_setter(0x0060D160u, static_cast<uint32_t>(iv));
            apply_sh3_volume_float(0x0046C9A0u, static_cast<float>(iv) / 15.0f);
            if (play_tick) play_opt_slider_sfx(7u, 0.56f, 240u);
        }
        break;
    }
    case OPT_MOUSE_SENS: {
        float v = 0.2f + t * (3.0f - 0.2f);
        v = floorf(v * 20.0f + 0.5f) / 20.0f;
        if (fabsf(v - g_sh3_config.mouse_sensitivity) > 0.001f) {
            g_sh3_config.mouse_sensitivity = v;
            if (play_tick) play_opt_slider_sfx(5u, 0.65f, 140u);
        }
        break;
    }
    case OPT_PAD_SENS: {
        float v = 0.2f + t * (3.0f - 0.2f);
        v = floorf(v * 20.0f + 0.5f) / 20.0f;
        if (fabsf(v - g_sh3_config.controller_sensitivity) > 0.001f) {
            g_sh3_config.controller_sensitivity = v;
            if (play_tick) play_opt_slider_sfx(5u, 0.65f, 140u);
        }
        break;
    }
    default:
        break;
    }
}

static void step_opt_row(OptId id, int delta) {
    if (delta == 0) return;
    switch (id) {
    case OPT_UI_STYLE:
        g_sh3_config.modern_mode = !g_sh3_config.modern_mode;
        play_opt_sfx(5u);
        sh3_save_config();
        if (!g_sh3_config.modern_mode) {
            flush_pending_render_res_if_ready(SDL_GetTicks(), true);
            g_opt.active = false;
            g_opt.closing = false;
            g_opt.in_keybinds_screen = false;
            g_opt.capturing_key = false;
            g_opt.capturing_is_pad = false;
            g_opt.dragging_slider = false;
            MEM8(0x00BCC17Au) = 0u;
            MEM8(0x00BCC17Bu) = 0u;
            MEM8(0x00BCC17Cu) = 0u;
            rt_show_toast("UI Style: Classic");
        } else {
            rt_show_toast("UI Style: Definitive");
        }
        break;
    case OPT_SCREEN_MODE: {
        int sm = (g_sh3_config.screen_mode + delta + 3) % 3;
        rt_set_screen_mode(sm, g_sh3_config.default_game_w, g_sh3_config.default_game_h);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_RESOLUTION: {
        uint32_t nmodes = 0;
        const Sh3DisplayMode *modes = rt_get_display_modes(&nmodes);
        if (modes && nmodes > 0) {
            int cur = 0;
            for (uint32_t i = 0; i < nmodes; i++) {
                if (modes[i].w == g_sh3_config.default_game_w && modes[i].h == g_sh3_config.default_game_h) {
                    cur = static_cast<int>(i);
                    break;
                }
            }
            int next = (cur + delta + static_cast<int>(nmodes)) % static_cast<int>(nmodes);
            uint32_t nw = modes[next].w, nh = modes[next].h;
            g_sh3_config.default_game_w = nw;
            g_sh3_config.default_game_h = nh;
            rt_res_w = nw;
            rt_res_h = nh;
            MEM32(0x0072C780u) = nw;
            MEM32(0x0072C784u) = nh;
            MEM32(0x0072C788u) = nw;
            MEM32(0x0072C78Cu) = nh;
            MEM8(0x0072C655u) = 1u;
            if (g_sh3_config.screen_mode == SCREEN_WINDOWED) {
                rt_set_screen_mode(SCREEN_WINDOWED, nw, nh);
            }
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    }
    case OPT_VSYNC:
        g_sh3_config.vsync = !g_sh3_config.vsync;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_FPS_CAP: {
        static const int kOrder[5] = {FPS_CAP_30, FPS_CAP_60, FPS_CAP_120, FPS_CAP_144, FPS_CAP_UNCAPPED};
        int pos = 1;
        for (int i = 0; i < 5; i++) if (kOrder[i] == g_sh3_config.fps_cap) { pos = i; break; }
        pos = (pos + delta + 5) % 5;
        g_sh3_config.fps_cap = kOrder[pos];
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_WIDESCREEN_HOR:
        g_sh3_config.widescreen_fix = !g_sh3_config.widescreen_fix;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_UI_WIDESCREEN:
        g_sh3_config.modern_ui_widescreen = !g_sh3_config.modern_ui_widescreen;
        play_opt_sfx(5u);
        sh3_save_config();
        break;

    case OPT_UPSCALER: {
        int avail[4];
        int count = 0;
        avail[count++] = UPSCALER_OFF;
        if (dx_upscaler_dlss_available()) {
            avail[count++] = UPSCALER_DLSS;
            avail[count++] = UPSCALER_DLAA;
        }
        if (dx_upscaler_fsr_available()) {
            avail[count++] = UPSCALER_FSR;
        }
        int pos = 0;
        for (int i = 0; i < count; i++) {
            if (avail[i] == g_sh3_config.dx12_upscaler) { pos = i; break; }
        }
        pos = (pos + delta + count) % count;
        g_sh3_config.dx12_upscaler = avail[pos];
        if (g_sh3_config.dx12_upscaler == UPSCALER_DLAA) {
            g_sh3_config.dx12_aa_mode = AA_DLAA;
        } else if (g_sh3_config.dx12_upscaler == UPSCALER_OFF &&
                   (g_sh3_config.dx12_aa_mode == AA_DLAA || g_sh3_config.dx12_aa_mode == AA_FSR_NATIVE)) {
            g_sh3_config.dx12_aa_mode = AA_OFF;
        }
        if (g_sh3_config.dx12_upscaler == UPSCALER_DLSS && g_sh3_config.dx12_upscale_quality > UPSCALE_ULTRA_PERF) {
            g_sh3_config.dx12_upscale_quality = UPSCALE_QUALITY;
        }
        build_opt_rows_for_tab(OPT_TAB_GRAPHICS);
        for (int r = 0; r < g_opt.row_count; r++) {
            if (g_opt.rows[r].id == OPT_UPSCALER) {
                g_opt.sel_row = r;
                g_opt.active_row = g_opt.pointer_mode ? -1 : r;
                break;
            }
        }
        ensure_opt_sel_visible();
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_ANTI_ALIASING: {
        int um = g_sh3_config.dx12_upscaler;
        if (um == UPSCALER_DLSS || um == UPSCALER_FSR) break;
        int avail[7];
        int count = 0;
        avail[count++] = AA_OFF;
        avail[count++] = AA_FXAA;
        avail[count++] = AA_SMAA;
        avail[count++] = AA_MSAA_2X;
        avail[count++] = AA_MSAA_4X;
        if (dx_upscaler_dlss_available()) avail[count++] = AA_DLAA;
        if (dx_upscaler_fsr_available()) avail[count++] = AA_FSR_NATIVE;
        int cur = (um == UPSCALER_DLAA) ? AA_DLAA : g_sh3_config.dx12_aa_mode;
        int pos = 0;
        for (int i = 0; i < count; i++) {
            if (avail[i] == cur) { pos = i; break; }
        }
        pos = (pos + delta + count) % count;
        int next_aa = avail[pos];
        g_sh3_config.dx12_aa_mode = next_aa;
        if (next_aa == AA_DLAA) {
            g_sh3_config.dx12_upscaler = UPSCALER_DLAA;
        } else if (g_sh3_config.dx12_upscaler == UPSCALER_DLAA) {
            g_sh3_config.dx12_upscaler = UPSCALER_OFF;
        }
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_UPSCALE_QUALITY: {
        int um = g_sh3_config.dx12_upscaler;
        if (um == UPSCALER_DLSS || um == UPSCALER_FSR) {
            int nq = (um == UPSCALER_FSR) ? 5 : 4;
            int q = std::clamp(g_sh3_config.dx12_upscale_quality, 0, nq - 1);
            g_sh3_config.dx12_upscale_quality = (q + delta + nq) % nq;
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    }
    case OPT_FRAME_GEN:
        if (dx_upscaler_fg_any_available()) {
            g_sh3_config.dx12_frame_gen = !g_sh3_config.dx12_frame_gen;
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    case OPT_REFLEX:
        if (dx_upscaler_reflex_available()) {
            g_sh3_config.dx12_reflex = (g_sh3_config.dx12_reflex + delta + 3) % 3;
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    case OPT_RENDER_TIER: {
        if (dx_upscaler_is_scaling_active()) break;
        int tier = (current_render_tier() + delta + 5) % 5;
        uint32_t rw = kRenderTiers[tier].w;
        uint32_t rh = kRenderTiers[tier].h;
        g_sh3_config.render_res_w = rw;
        g_sh3_config.render_res_h = rh;
        g_sh3_config.user_render_res_w = rw;
        g_sh3_config.user_render_res_h = rh;
        g_sh3_config.stats.render_res_w = rw;
        g_sh3_config.stats.render_res_h = rh;
        g_opt.pending_rr_w = rw;
        g_opt.pending_rr_h = rh;
        g_opt.pending_rr_apply_ms = SDL_GetTicks() + 240u;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_SHADOWS: {
        uint8_t nv = (MEM8(0x00BCC1BAu) == 0u) ? 1u : 0u;
        MEM8(0x00BCC1BAu) = nv;
        g_sh3_config.sh3_shadows = static_cast<int>(nv);
        apply_sh3_ini_int(0x006942ACu, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_RT_SHADOWS:
        if (dx_rt_supported()) {
            g_sh3_config.dx12_rt_shadows = !g_sh3_config.dx12_rt_shadows;
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    case OPT_RT_AO:
        if (dx_rt_supported()) {
            g_sh3_config.dx12_rt_ao = !g_sh3_config.dx12_rt_ao;
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    case OPT_RT_REFLECTIONS:
        if (dx_rt_supported()) {
            g_sh3_config.dx12_rt_reflections = !g_sh3_config.dx12_rt_reflections;
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    case OPT_RT_PATHTRACING:
        if (dx_rt_supported()) {
            g_sh3_config.dx12_rt_pathtracing = !g_sh3_config.dx12_rt_pathtracing;
            play_opt_sfx(5u);
            sh3_save_config();
        }
        break;
    case OPT_LENS_FLARE: {
        uint8_t nv = (MEM8(0x00BCC1B9u) == 0u) ? 1u : 0u;
        MEM8(0x00BCC1B9u) = nv;
        g_sh3_config.sh3_lens_flare = static_cast<int>(nv);
        apply_sh3_ini_int(0x00691250u, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_NOISE_EFFECT: {
        uint8_t nv = (MEM8(0x00BCC1AEu) != 0u) ? 0u : 1u;
        MEM8(0x00BCC1AEu) = nv;
        g_sh3_config.sh3_noise_effect = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CCE0u, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_ANISO_16X:
        g_sh3_config.dx12_aniso_16x = !g_sh3_config.dx12_aniso_16x;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_POSTPROCESS:
        g_sh3_config.dx12_postprocess = !g_sh3_config.dx12_postprocess;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_FLASHLIGHT_BOOST: {
        float t = (g_sh3_config.dx12_flashlight_boost - 0.5f) / (2.2f - 0.5f) + static_cast<float>(delta) * 0.05f;
        set_opt_slider_norm(OPT_FLASHLIGHT_BOOST, t, true);
        sh3_save_config();
        break;
    }
    case OPT_GAMMA: {
        float v = clamp_f(g_sh3_config.dx12_gamma + static_cast<float>(delta) * 0.1f, 0.5f, 2.0f);
        set_opt_slider_norm(OPT_GAMMA, (v - 0.5f) / (2.0f - 0.5f), true);
        sh3_save_config();
        break;
    }

    case OPT_MASTER_VOL: {
        float v = clamp_f(g_sh3_config.master_volume + static_cast<float>(delta) * 0.05f, 0.0f, 1.0f);
        set_opt_slider_norm(OPT_MASTER_VOL, v, true);
        sh3_save_config();
        break;
    }
    case OPT_MUSIC_VOL: {
        int nv = std::clamp(static_cast<int>(MEM8(0x00BCC1A6u)) + delta, 0, 15);
        set_opt_slider_norm(OPT_MUSIC_VOL, static_cast<float>(nv) / 15.0f, true);
        sh3_save_config();
        break;
    }
    case OPT_SFX_VOL: {
        int nv = std::clamp(static_cast<int>(MEM8(0x00BCC1A7u)) + delta, 0, 15);
        set_opt_slider_norm(OPT_SFX_VOL, static_cast<float>(nv) / 15.0f, true);
        sh3_save_config();
        break;
    }
    case OPT_SOUND_OUT: {
        uint8_t nv = (MEM8(0x00BCC1A5u) == 0u) ? 2u : 0u;
        MEM8(0x00BCC1A5u) = nv;
        g_sh3_config.sh3_sound_output = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CBD0u, nv);
        apply_sh3_u32_setter(0x0046BAA0u, (nv == 2u) ? 1u : 0u);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }

    case OPT_CONTROL_SCHEME:
        g_sh3_config.control_scheme = (g_sh3_config.control_scheme + delta + 3) % 3;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_BUTTON_PROMPTS:
        g_sh3_config.button_prompts = (g_sh3_config.button_prompts + delta + 4) % 4;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_CAM_MODE:
        g_sh3_config.camera_mode = (g_sh3_config.camera_mode == CAM_OTS) ? CAM_ORIGINAL : CAM_OTS;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_MOUSE_SENS: {
        float v = clamp_f(g_sh3_config.mouse_sensitivity + static_cast<float>(delta) * 0.1f, 0.2f, 3.0f);
        set_opt_slider_norm(OPT_MOUSE_SENS, (v - 0.2f) / (3.0f - 0.2f), true);
        sh3_save_config();
        break;
    }
    case OPT_PAD_SENS: {
        float v = clamp_f(g_sh3_config.controller_sensitivity + static_cast<float>(delta) * 0.1f, 0.2f, 3.0f);
        set_opt_slider_norm(OPT_PAD_SENS, (v - 0.2f) / (3.0f - 0.2f), true);
        sh3_save_config();
        break;
    }
    case OPT_INVERT_Y:
        g_sh3_config.invert_y = !g_sh3_config.invert_y;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_AIM_CROSSHAIR:
        g_sh3_config.modern_hud = !g_sh3_config.modern_hud;
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    case OPT_VIBRATION: {
        int nv = (static_cast<int>(MEM8(0x00BCC1A4u)) + delta + 4) % 4;
        MEM8(0x00BCC1A4u) = static_cast<uint8_t>(nv);
        g_sh3_config.sh3_vibration = nv;
        apply_sh3_u32_setter(0x0060CB10u, static_cast<uint32_t>(nv));
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }

    case OPT_SUBTITLES: {
        uint8_t nv = (MEM8(0x00BCC1A2u) == 1u) ? 0u : 1u;
        MEM8(0x00BCC1A2u) = nv;
        g_sh3_config.sh3_subtitles = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CAF0u, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_LANGUAGE: {
        int nv = (static_cast<int>(MEM8(0x070E66B1u)) + delta + 8) % 8;
        MEM8(0x00BCC1A1u) = static_cast<uint8_t>(nv);
        g_sh3_config.sh3_language = nv;
        apply_sh3_u32_setter(0x0060CAD0u, static_cast<uint32_t>(nv));
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_BLOOD_COLOR: {
        int nv = (static_cast<int>(MEM8(0x00BCC1AAu)) + delta + 4) % 4;
        MEM8(0x00BCC1AAu) = static_cast<uint8_t>(nv);
        g_sh3_config.sh3_blood_color = nv;
        apply_sh3_u32_setter(0x0060CC20u, static_cast<uint32_t>(nv));
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_BLOOD_VOL: {
        int nv = (static_cast<int>(MEM8(0x00BCC1ABu)) + delta + 3) % 3;
        MEM8(0x00BCC1ABu) = static_cast<uint8_t>(nv);
        g_sh3_config.sh3_blood_volume = nv;
        apply_sh3_u32_setter(0x0060CC40u, static_cast<uint32_t>(nv));
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_WALK_RUN: {
        uint8_t nv = (MEM8(0x00BCC1ACu) == 0u) ? 1u : 0u;
        MEM8(0x00BCC1ACu) = nv;
        g_sh3_config.sh3_walk_run = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CC60u, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_MAP_ZOOM: {
        uint8_t nv = (MEM8(0x00BCC1ADu) == 0u) ? 1u : 0u;
        MEM8(0x00BCC1ADu) = nv;
        g_sh3_config.sh3_map_zoom = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CCC0u, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_LOW_HEALTH: {
        uint8_t nv = (MEM8(0x00BCC1B0u) != 0u) ? 0u : 1u;
        MEM8(0x00BCC1B0u) = nv;
        g_sh3_config.sh3_low_health = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CB90u, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_DISPLAY_SHARP: {
        uint8_t nv = (MEM8(0x00BCC1AFu) == 0u) ? 1u : 0u;
        MEM8(0x00BCC1AFu) = nv;
        g_sh3_config.sh3_display_sharp = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CF20u, nv);
        {
            InvGuestGuard guard;
            guest_call(nv ? 0x00426D30u : 0x00426D50u, 0, nullptr, 0);
        }
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_CONTROL_TYPE: {
        uint8_t nv = (MEM8(0x00BCC1A8u) == 0u) ? 1u : 0u;
        MEM8(0x00BCC1A8u) = nv;
        g_sh3_config.sh3_control_type = static_cast<int>(nv);
        apply_sh3_u32_setter(0x0060CC80u, nv);
        play_opt_sfx(5u);
        sh3_save_config();
        break;
    }
    case OPT_BULLET_ADJUST: {
        int cur = std::clamp(static_cast<int>(MEM8(0x00BCC1B1u)), 1, 5);
        int nv = ((cur - 1 + delta + 5) % 5) + 1;
        MEM8(0x00BCC1B1u) = static_cast<uint8_t>(nv);
        apply_sh3_u32_setter(0x0060CCA0u, static_cast<uint32_t>(nv));
        play_opt_sfx(5u);
        break;
    }
    case OPT_LIFE_DISPLAY: {
        uint8_t nv = (MEM8(0x00BCC1B2u) != 0u) ? 0u : 1u;
        MEM8(0x00BCC1B2u) = nv;
        apply_sh3_u32_setter(0x0060CE50u, nv);
        play_opt_sfx(5u);
        break;
    }
    case OPT_BEGINNER_MODE: {
        uint8_t nv = (MEM8(0x00BCC1B3u) != 0u) ? 0u : 1u;
        MEM8(0x00BCC1B3u) = nv;
        apply_sh3_u32_setter(0x0060CEB0u, nv);
        play_opt_sfx(5u);
        break;
    }
    default:
        break;
    }
}

static void assign_keybind_no_conflict(OptId target_id, uint8_t new_dik) {
    uint8_t *dst = keybind_ptr_for_id(target_id);
    if (!dst || new_dik == 0u) return;
    uint8_t old_dik = *dst;
    static const OptId kAllKeys[] = {
        OPT_KEY_FWD, OPT_KEY_BACK, OPT_KEY_LEFT, OPT_KEY_RIGHT,
        OPT_KEY_AIM, OPT_KEY_FIRE, OPT_KEY_INTERACT,
        OPT_KEY_FLASHLIGHT, OPT_KEY_INVENTORY, OPT_KEY_RELOAD, OPT_KEY_RUN,
        OPT_KEY_MAP, OPT_KEY_FREELOOK, OPT_KEY_QSAVE, OPT_KEY_QLOAD,
    };
    for (OptId other : kAllKeys) {
        if (other == target_id) continue;
        uint8_t *op = keybind_ptr_for_id(other);
        if (op && *op == new_dik) {
            *op = old_dik;
        }
    }
    *dst = new_dik;
    sh3_save_config();
}

static void assign_pad_bind_no_conflict(OptId target_id, uint8_t new_pad) {
    uint8_t *dst = pad_bind_ptr_for_id(target_id);
    if (!dst || new_pad >= PAD_BTN_COUNT) return;
    uint8_t old_pad = *dst;
    static const OptId kAllPads[] = {
        OPT_PAD_AIM, OPT_PAD_FIRE, OPT_PAD_INTERACT, OPT_PAD_RUN, OPT_PAD_RELOAD,
        OPT_PAD_FLASHLIGHT, OPT_PAD_INVENTORY, OPT_PAD_MAP, OPT_PAD_PAUSE,
        OPT_PAD_FREELOOK, OPT_PAD_CANCEL,
    };
    for (OptId other : kAllPads) {
        if (other == target_id) continue;
        uint8_t *op = pad_bind_ptr_for_id(other);
        if (op && *op == new_pad) {
            *op = old_pad;
        }
    }
    *dst = new_pad;
    sh3_save_config();
}

static void draw_sh3_options_subway_bg(void) {
    InvGuestGuard guard;
    guest_call(0x005FAAD0u, 0, nullptr, 0);
    uint32_t zero = 0u, four = 4u;
    uint32_t esi_va = guest_call(0x004DC540u, 1, &zero, 0);
    uint32_t tex_va = guest_call(0x004DC530u, 1, &four, 0);
    if (valid_guest_ptr(esi_va)) {
        MEM32(esi_va)       = tex_va;
        MEM32(esi_va + 4u)  = 0xFFFFFFFFu;
        MEM32(esi_va + 8u)  = 0xFFFFFFFFu;
        MEM16(esi_va + 0xCu) = 0u;
        guest_call(0x004DCCB0u, 1, &esi_va, 0);
    }
    uint32_t ebp_va = guest_call(0x004DC510u, 1, &zero, 0);
    if (valid_guest_ptr(ebp_va)) {
        memcpy(GPTR(ebp_va), GPTR(0x00BB3100u), 0x11u * 4u);
        uint32_t tex2_va = guest_call(0x004DC530u, 1, &four, 0);
        MEM32(ebp_va)       = tex2_va;
        MEM32(ebp_va + 4u)  = 0xFFFFFFFFu;
        MEM32(ebp_va + 8u)  = 0xFFFFFFFFu;
        MEM16(ebp_va + 0x40u) = 1u;
        MEM16(ebp_va + 0x42u) = static_cast<uint16_t>(MEM16(ebp_va + 0x42u) | 1u);
        guest_call(0x004DCCC0u, 1, &ebp_va, 0);
    }
}

static int detected_device_to_scheme(int dev) {
    if (dev == PROMPT_PS) return SCHEME_PS;
    if (dev == PROMPT_XBOX) return SCHEME_XBOX;
    return SCHEME_KB_MOUSE;
}

static void switch_opt_tab(int new_tab, Uint64 now_ms) {
    new_tab = (new_tab + OPT_TAB_COUNT) % OPT_TAB_COUNT;
    if (new_tab == g_opt.cur_tab && !g_opt.in_keybinds_screen) return;
    g_opt.cur_tab = new_tab;
    g_opt.in_keybinds_screen = false;
    g_opt.scroll_top = 0;
    g_opt.capturing_key = false;
    g_opt.capturing_is_pad = false;
    g_opt.dragging_slider = false;
    g_opt.tab_change_ms = now_ms;
    build_opt_rows_for_tab(new_tab);
    g_opt.sel_row = find_first_selectable_opt_row();
    g_opt.active_row = g_opt.pointer_mode ? -1 : g_opt.sel_row;
    memset(g_opt.row_glow, 0, sizeof(g_opt.row_glow));
    if (!g_opt.pointer_mode && g_opt.sel_row >= 0 && g_opt.sel_row < kOptMaxRows) {
        g_opt.row_glow[g_opt.sel_row] = 1.0f;
    }
    play_opt_sfx(1u);
}

static void enter_keybinds_screen(Uint64 now_ms) {
    g_opt.kb_saved_sel_row = g_opt.sel_row;
    g_opt.kb_saved_scroll_top = g_opt.scroll_top;
    g_opt.in_keybinds_screen = true;
    g_opt.scroll_top = 0;
    g_opt.capturing_key = false;
    g_opt.capturing_is_pad = false;
    g_opt.dragging_slider = false;
    g_opt.tab_change_ms = now_ms;
    build_opt_rows_for_tab(OPT_TAB_CONTROLS);
    g_opt.sel_row = find_first_selectable_opt_row();
    g_opt.active_row = g_opt.pointer_mode ? -1 : g_opt.sel_row;
    memset(g_opt.row_glow, 0, sizeof(g_opt.row_glow));
    memset(g_opt.scheme_glow, 0, sizeof(g_opt.scheme_glow));
    int cs = std::clamp(g_sh3_config.control_scheme, 0, 2);
    g_opt.scheme_glow[cs] = 1.0f;
    if (!g_opt.pointer_mode && g_opt.sel_row >= 0 && g_opt.sel_row < kOptMaxRows) {
        g_opt.row_glow[g_opt.sel_row] = 1.0f;
    }
    play_opt_sfx(3u);
}

static void exit_keybinds_screen(Uint64 now_ms) {
    g_opt.in_keybinds_screen = false;
    g_opt.capturing_key = false;
    g_opt.capturing_is_pad = false;
    g_opt.dragging_slider = false;
    g_opt.tab_change_ms = now_ms;
    build_opt_rows_for_tab(OPT_TAB_CONTROLS);
    g_opt.sel_row = std::clamp(g_opt.kb_saved_sel_row, 0, std::max(0, g_opt.row_count - 1));
    if (!opt_row_selectable(g_opt.sel_row)) g_opt.sel_row = find_first_selectable_opt_row();
    g_opt.scroll_top = g_opt.kb_saved_scroll_top;
    ensure_opt_sel_visible();
    g_opt.active_row = g_opt.pointer_mode ? -1 : g_opt.sel_row;
    memset(g_opt.row_glow, 0, sizeof(g_opt.row_glow));
    if (!g_opt.pointer_mode && g_opt.sel_row >= 0 && g_opt.sel_row < kOptMaxRows) {
        g_opt.row_glow[g_opt.sel_row] = 1.0f;
    }
    play_opt_sfx(4u);
}

static void switch_keybind_scheme(int new_scheme, Uint64 now_ms) {
    new_scheme = (new_scheme + 3) % 3;
    if (new_scheme == g_sh3_config.control_scheme) return;
    g_sh3_config.control_scheme = new_scheme;
    sh3_save_config();
    g_opt.capturing_key = false;
    g_opt.capturing_is_pad = false;
    g_opt.scroll_top = 0;
    g_opt.tab_change_ms = now_ms;
    build_opt_rows_for_tab(OPT_TAB_CONTROLS);
    g_opt.sel_row = find_first_selectable_opt_row();
    g_opt.active_row = g_opt.pointer_mode ? -1 : g_opt.sel_row;
    memset(g_opt.row_glow, 0, sizeof(g_opt.row_glow));
    if (!g_opt.pointer_mode && g_opt.sel_row >= 0 && g_opt.sel_row < kOptMaxRows) {
        g_opt.row_glow[g_opt.sel_row] = 1.0f;
    }
    play_opt_sfx(1u);
}

static void draw_controller_diagram(ImDrawList *dl, ImFont *serif, ImFont *sans,
                                    float vp_x, float vp_y, float vp_w, float vp_h,
                                    float scale, float alpha, float pulse, float glow_in, float glow_out,
                                    bool is_ps, int highlighted_pad_btn) {
    if (alpha <= 0.01f) return;

    uint32_t tex_w = 0, tex_h = 0;
    uint64_t tex_id = is_ps ? d3d12_get_ps_ctrl_tex(&tex_w, &tex_h)
                            : d3d12_get_xbox_ctrl_tex(&tex_w, &tex_h);
    if (tex_id == 0ull || tex_w == 0 || tex_h == 0) return;

    float aspect = static_cast<float>(tex_w) / static_cast<float>(tex_h);
    float img_w  = vp_w * 0.252f;
    float img_h  = img_w / aspect;
    float diag_cx = vp_x + vp_w * 0.742f;
    float diag_cy = vp_y + vp_h * 0.486f;
    float img_x0 = diag_cx - img_w * 0.5f;
    float img_y0 = diag_cy - img_h * 0.5f;
    float img_x1 = img_x0 + img_w;
    float img_y1 = img_y0 + img_h;

    draw_smooth_radial_glow(dl, diag_cx, diag_cy, img_w * 0.68f, img_h * 0.74f,
                            18, 11, 10, static_cast<int>(135.0f * alpha));

    struct CtrlPt { float u; float v; float ax; float ay; int align; };
    static const CtrlPt kXboxPts[PAD_BTN_COUNT] = {
         {0.754f, 0.402f,  1.075f,  0.56f, +1},
         {0.822f, 0.309f,  1.075f,  0.40f, +1},
         {0.687f, 0.309f,  1.075f,  0.72f, +1},
         {0.754f, 0.218f,  1.075f,  0.24f, +1},
         {0.245f, 0.085f, -0.075f,  0.09f, -1},
         {0.755f, 0.085f,  1.075f,  0.08f, +1},
         {0.265f, 0.048f, -0.075f, -0.09f, -1},
         {0.735f, 0.048f,  1.075f, -0.09f, +1},
         {0.427f, 0.309f,  0.340f, -0.19f,  0},
         {0.573f, 0.309f,  0.660f, -0.19f,  0},
         {0.242f, 0.312f, -0.075f,  0.30f, -1},
         {0.625f, 0.525f,  0.640f,  1.06f,  0},
         {0.371f, 0.458f, -0.075f,  0.48f, -1},
         {0.371f, 0.598f, -0.075f,  0.80f, -1},
         {0.322f, 0.528f, -0.075f,  0.64f, -1},
         {0.420f, 0.528f,  0.380f,  1.06f,  0},
    };
    static const CtrlPt kPsPts[PAD_BTN_COUNT] = {
         {0.803f, 0.411f,  1.075f,  0.56f, +1},
         {0.873f, 0.309f,  1.075f,  0.40f, +1},
         {0.733f, 0.309f,  1.075f,  0.72f, +1},
         {0.803f, 0.207f,  1.075f,  0.24f, +1},
         {0.198f, 0.068f, -0.075f,  0.09f, -1},
         {0.802f, 0.068f,  1.075f,  0.08f, +1},
         {0.200f, 0.036f, -0.075f, -0.09f, -1},
         {0.800f, 0.036f,  1.075f, -0.09f, +1},
         {0.500f, 0.210f,  0.380f, -0.19f,  0},
         {0.726f, 0.155f,  0.680f, -0.19f,  0},
         {0.346f, 0.505f,  0.340f,  1.06f,  0},
         {0.654f, 0.505f,  0.660f,  1.06f,  0},
         {0.197f, 0.236f, -0.075f,  0.28f, -1},
         {0.197f, 0.382f, -0.075f,  0.60f, -1},
         {0.149f, 0.309f, -0.075f,  0.44f, -1},
         {0.245f, 0.309f, -0.075f,  0.76f, -1},
    };
    const CtrlPt *pts = is_ps ? kPsPts : kXboxPts;

    for (int b = 0; b < PAD_BTN_COUNT; b++) {
        float target = (b == highlighted_pad_btn) ? 1.0f : 0.0f;
        float rate = (target > g_opt.ctrl_btn_glow[b]) ? glow_in : glow_out;
        g_opt.ctrl_btn_glow[b] += (target - g_opt.ctrl_btn_glow[b]) * rate;
    }

    dl->AddImage(static_cast<ImTextureID>(tex_id),
                 ImVec2(img_x0, img_y0), ImVec2(img_x1, img_y1),
                 ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                 IM_COL32(236, 228, 218, static_cast<int>(212.0f * alpha)));

    for (int b = 0; b < PAD_BTN_COUNT; b++) {
        float bg = clamp_f(g_opt.ctrl_btn_glow[b], 0.0f, 1.0f);
        if (bg <= 0.005f) continue;
        float bx = img_x0 + pts[b].u * img_w;
        float by = img_y0 + pts[b].v * img_h;
        float r_outer = 34.0f * scale * (0.92f + 0.14f * pulse);
        float r_inner = 15.0f * scale;
        draw_smooth_radial_glow(dl, bx, by, r_outer, r_outer,
                                204, 62, 46, static_cast<int>(225.0f * alpha * bg * pulse));
        draw_smooth_radial_glow(dl, bx, by, r_inner, r_inner,
                                255, 194, 162, static_cast<int>(165.0f * alpha * bg * pulse));
    }

    struct LiveBindItem { uint8_t btn; const char *short_lbl; };
    const LiveBindItem live_binds[11] = {
        {g_sh3_config.pad_aim,        "Aim"},
        {g_sh3_config.pad_fire,       "Fire / Attack"},
        {g_sh3_config.pad_interact,   "Interact"},
        {g_sh3_config.pad_run,        "Run"},
        {g_sh3_config.pad_reload,     "Reload"},
        {g_sh3_config.pad_flashlight, "Flashlight"},
        {g_sh3_config.pad_inventory,  "Inventory"},
        {g_sh3_config.pad_map,        "Map"},
        {g_sh3_config.pad_pause,      "Pause"},
        {g_sh3_config.pad_free_look,  "Free Look"},
        {g_sh3_config.pad_cancel,     "Cancel"},
    };

    float lbl_sz = 17.5f * scale;
    float key_sz = 12.5f * scale;
    float line_th = std::max(1.0f, 1.15f * scale);

    for (const LiveBindItem &bi : live_binds) {
        if (bi.btn >= PAD_BTN_COUNT) continue;
        const CtrlPt &pt = pts[bi.btn];
        float bg = clamp_f(g_opt.ctrl_btn_glow[bi.btn], 0.0f, 1.0f);

        float bx = img_x0 + pt.u * img_w;
        float by = img_y0 + pt.v * img_h;
        float ax = img_x0 + pt.ax * img_w;
        float ay = img_y0 + pt.ay * img_h;

        ImU32 ln_col = IM_COL32(
            static_cast<int>(184.0f + (246.0f - 184.0f) * bg),
            static_cast<int>(172.0f + (152.0f - 172.0f) * bg),
            static_cast<int>(160.0f + (126.0f - 160.0f) * bg),
            static_cast<int>((78.0f + 150.0f * bg) * alpha));
        ImU32 dot_col = IM_COL32(
            static_cast<int>(218.0f + (255.0f - 218.0f) * bg),
            static_cast<int>(204.0f + (208.0f - 204.0f) * bg),
            static_cast<int>(188.0f + (178.0f - 188.0f) * bg),
            static_cast<int>((135.0f + 120.0f * bg) * alpha));

        float mid_x = (pt.align != 0) ? (ax + (pt.align < 0 ? 18.0f : -18.0f) * scale) : ax;
        float mid_y = (pt.align != 0) ? ay : (ay + ((ay < by) ? 14.0f : -14.0f) * scale);
        dl->AddLine(ImVec2(bx, by), ImVec2(mid_x, mid_y), ln_col, line_th * (1.0f + 0.35f * bg));
        dl->AddLine(ImVec2(mid_x, mid_y), ImVec2(ax, ay), ln_col, line_th * (1.0f + 0.35f * bg));
        dl->AddCircleFilled(ImVec2(bx, by), (2.4f + 1.4f * bg) * scale, dot_col, 12);

        const char *bname = modern_pad_btn_name(bi.btn, is_ps);
        ImVec2 lsz = serif->CalcTextSizeA(lbl_sz, FLT_MAX, 0.0f, bi.short_lbl);
        ImVec2 bsz = sans->CalcTextSizeA(key_sz, FLT_MAX, 0.0f, bname);

        ImU32 txt_col = IM_COL32(
            static_cast<int>(184.0f + (255.0f - 184.0f) * bg),
            static_cast<int>(176.0f + (246.0f - 176.0f) * bg),
            static_cast<int>(166.0f + (236.0f - 166.0f) * bg),
            static_cast<int>((182.0f + 73.0f * bg) * alpha));
        ImU32 tag_col = IM_COL32(
            static_cast<int>(174.0f + (236.0f - 174.0f) * bg),
            static_cast<int>(142.0f + (146.0f - 142.0f) * bg),
            static_cast<int>(124.0f + (116.0f - 124.0f) * bg),
            static_cast<int>((165.0f + 85.0f * bg) * alpha));
        ImU32 shd_col = IM_COL32(0, 0, 0, static_cast<int>(205.0f * alpha));

        float pad = 7.0f * scale;
        float tx = ax;
        float ty = ay - lsz.y * 0.56f;
        float sub_x = ax;
        float sub_y = ay + lsz.y * 0.40f;

        if (pt.align < 0) {
            tx    = ax - pad - lsz.x;
            sub_x = ax - pad - bsz.x;
        } else if (pt.align > 0) {
            tx    = ax + pad;
            sub_x = ax + pad;
        } else {
            bool above = (ay < by);
            tx    = ax - lsz.x * 0.5f;
            sub_x = ax - bsz.x * 0.5f;
            ty    = above ? (ay - lsz.y - bsz.y - 3.0f * scale) : (ay + 4.0f * scale);
            sub_y = ty + lsz.y - 1.0f * scale;
        }

        if (bg > 0.05f) {
            float gcx = tx + lsz.x * 0.5f;
            float gcy = ty + lsz.y * 0.5f;
            draw_smooth_radial_glow(dl, gcx, gcy, lsz.x * 0.75f + 16.0f * scale, 16.0f * scale,
                                    186, 72, 54, static_cast<int>(110.0f * alpha * bg));
        }

        dl->AddText(serif, lbl_sz, ImVec2(tx + 1.2f * scale, ty + 1.3f * scale), shd_col, bi.short_lbl);
        dl->AddText(serif, lbl_sz, ImVec2(tx, ty), txt_col, bi.short_lbl);
        dl->AddText(sans,  key_sz, ImVec2(sub_x + 1.0f * scale, sub_y + 1.0f * scale), shd_col, bname);
        dl->AddText(sans,  key_sz, ImVec2(sub_x, sub_y), tag_col, bname);
    }
}

}

bool modern_options_active(void) {
    if (!g_sh3_config.modern_mode || !g_opt.active) return false;
    return (rt_frame - g_opt.last_tick_frame) <= 3;
}

void modern_options_on_close_cleanup(void) {
    flush_pending_render_res_if_ready(SDL_GetTicks(), true);
    g_opt.active = false;
    g_opt.closing = false;
    g_opt.in_keybinds_screen = false;
    g_opt.capturing_key = false;
    g_opt.capturing_is_pad = false;
    g_opt.dragging_slider = false;
}

static bool g_saved_native_opts_applied = false;

static void apply_saved_native_options_once(void) {
    if (g_saved_native_opts_applied) return;
    g_saved_native_opts_applied = true;
    bool prev_dirty = g_opt.native_sys_dirty;
    if (g_sh3_config.sh3_shadows >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_shadows ? 1 : 0);
        MEM8(0x00BCC1BAu) = nv;
        apply_sh3_ini_int(0x006942ACu, nv);
    }
    if (g_sh3_config.sh3_lens_flare >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_lens_flare ? 1 : 0);
        MEM8(0x00BCC1B9u) = nv;
        apply_sh3_ini_int(0x00691250u, nv);
    }
    if (g_sh3_config.sh3_noise_effect >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_noise_effect ? 1 : 0);
        MEM8(0x00BCC1AEu) = nv;
        apply_sh3_u32_setter(0x0060CCE0u, nv);
    }
    if (g_sh3_config.sh3_music_volume >= 0) {
        int iv = std::clamp(g_sh3_config.sh3_music_volume, 0, 15);
        MEM8(0x00BCC1A6u) = static_cast<uint8_t>(iv);
        apply_sh3_u32_setter(0x0060D130u, static_cast<uint32_t>(iv));
        apply_sh3_volume_float(0x0046DC00u, static_cast<float>(iv) / 15.0f);
    }
    if (g_sh3_config.sh3_sfx_volume >= 0) {
        int iv = std::clamp(g_sh3_config.sh3_sfx_volume, 0, 15);
        MEM8(0x00BCC1A7u) = static_cast<uint8_t>(iv);
        apply_sh3_u32_setter(0x0060D160u, static_cast<uint32_t>(iv));
        apply_sh3_volume_float(0x0046C9A0u, static_cast<float>(iv) / 15.0f);
    }
    if (g_sh3_config.sh3_sound_output >= 0) {
        uint8_t nv = (g_sh3_config.sh3_sound_output == 2) ? 2u : 0u;
        MEM8(0x00BCC1A5u) = nv;
        apply_sh3_u32_setter(0x0060CBD0u, nv);
        apply_sh3_u32_setter(0x0046BAA0u, (nv == 2u) ? 1u : 0u);
    }
    if (g_sh3_config.sh3_vibration >= 0) {
        int nv = std::clamp(g_sh3_config.sh3_vibration, 0, 3);
        MEM8(0x00BCC1A4u) = static_cast<uint8_t>(nv);
        apply_sh3_u32_setter(0x0060CB10u, static_cast<uint32_t>(nv));
    }
    if (g_sh3_config.sh3_subtitles >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_subtitles ? 1 : 0);
        MEM8(0x00BCC1A2u) = nv;
        apply_sh3_u32_setter(0x0060CAF0u, nv);
    }
    if (g_sh3_config.sh3_language >= 0) {
        int nv = std::clamp(g_sh3_config.sh3_language, 0, 7);
        MEM8(0x00BCC1A1u) = static_cast<uint8_t>(nv);
        apply_sh3_u32_setter(0x0060CAD0u, static_cast<uint32_t>(nv));
    }
    if (g_sh3_config.sh3_blood_color >= 0) {
        int nv = std::clamp(g_sh3_config.sh3_blood_color, 0, 3);
        MEM8(0x00BCC1AAu) = static_cast<uint8_t>(nv);
        apply_sh3_u32_setter(0x0060CC20u, static_cast<uint32_t>(nv));
    } else if (MEM8(0x00BCC1AAu) > 3u) {
        MEM8(0x00BCC1AAu) = 0u;
    }
    if (g_sh3_config.sh3_blood_volume >= 0) {
        int nv = std::clamp(g_sh3_config.sh3_blood_volume, 0, 2);
        MEM8(0x00BCC1ABu) = static_cast<uint8_t>(nv);
        apply_sh3_u32_setter(0x0060CC40u, static_cast<uint32_t>(nv));
    }
    if (g_sh3_config.sh3_walk_run >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_walk_run ? 1 : 0);
        MEM8(0x00BCC1ACu) = nv;
        apply_sh3_u32_setter(0x0060CC60u, nv);
    }
    if (g_sh3_config.sh3_map_zoom >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_map_zoom ? 1 : 0);
        MEM8(0x00BCC1ADu) = nv;
        apply_sh3_u32_setter(0x0060CCC0u, nv);
    }
    if (g_sh3_config.sh3_low_health >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_low_health ? 1 : 0);
        MEM8(0x00BCC1B0u) = nv;
        apply_sh3_u32_setter(0x0060CB90u, nv);
    }
    if (g_sh3_config.sh3_display_sharp >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_display_sharp ? 1 : 0);
        MEM8(0x00BCC1AFu) = nv;
        apply_sh3_u32_setter(0x0060CF20u, nv);
        InvGuestGuard guard;
        guest_call(nv ? 0x00426D30u : 0x00426D50u, 0, nullptr, 0);
    }
    if (g_sh3_config.sh3_control_type >= 0) {
        uint8_t nv = static_cast<uint8_t>(g_sh3_config.sh3_control_type ? 1 : 0);
        MEM8(0x00BCC1A8u) = nv;
        apply_sh3_u32_setter(0x0060CC80u, nv);
    }
    MEMF(0x00BCC098u) = g_sh3_config.dx12_gamma;
    MEMF(0x00BCC09Cu) = g_sh3_config.dx12_gamma;
    MEMF(0x00BCC0A0u) = g_sh3_config.dx12_gamma;
    g_opt.native_sys_dirty = prev_dirty;
}

uint32_t modern_options_menu_tick(void) {
    apply_saved_native_options_once();
    Uint64 now_ms = SDL_GetTicks();
    flush_pending_render_res_if_ready(now_ms, false);
    bool fresh_open = !g_opt.active || (rt_frame - g_opt.last_tick_frame > 4);
    g_opt.last_tick_frame = rt_frame;

    if (d3d12_get_options_bg_tex(nullptr, nullptr) == 0ull) {
        draw_sh3_options_subway_bg();
    }

    for (uint32_t a = 0x070E641Bu; a <= 0x070E6420u; a++) {
        MEM8(a) = 0u;
    }

    if (fresh_open) {
        if (MEM8(0x00BCC1AAu) > 3u) {
            MEM8(0x00BCC1AAu) = 0u;
        }
        g_opt.active = true;
        g_opt.closing = false;
        g_opt.open_ms = now_ms;
        g_opt.tab_change_ms = now_ms;
        g_opt.last_render_ms = now_ms;
        g_opt.cur_tab = OPT_TAB_DISPLAY;
        g_opt.in_keybinds_screen = false;
        g_opt.kb_saved_sel_row = 0;
        g_opt.kb_saved_scroll_top = 0;
        g_opt.sel_row = 0;
        g_opt.active_row = 0;
        g_opt.scroll_top = 0;
        g_opt.capturing_key = false;
        g_opt.capturing_is_pad = false;
        g_opt.capture_wait_release = false;
        g_opt.native_sys_dirty = false;
        g_opt.dragging_slider = false;
        g_opt.drag_row_idx = -1;
        g_opt.pointer_mode = false;
        g_opt.hover_tab = -1;
        g_opt.hover_scheme = -1;
        g_opt.hover_row = -1;
        g_opt.pending_wheel = 0.0f;
        memset(g_opt.tab_glow, 0, sizeof(g_opt.tab_glow));
        memset(g_opt.scheme_glow, 0, sizeof(g_opt.scheme_glow));
        memset(g_opt.row_glow, 0, sizeof(g_opt.row_glow));
        memset(g_opt.ctrl_btn_glow, 0, sizeof(g_opt.ctrl_btn_glow));
        g_opt.tab_glow[OPT_TAB_DISPLAY] = 1.0f;
        g_opt.row_glow[0] = 1.0f;

        g_opt.prev_up = g_opt.prev_down = g_opt.prev_left = g_opt.prev_right = true;
        g_opt.prev_tab_l = g_opt.prev_tab_r = true;
        g_opt.prev_confirm = g_opt.prev_cancel = g_opt.prev_del = true;
        g_opt.prev_lmb = g_opt.prev_rmb = true;
        g_opt.repeat_next_ms = now_ms + 300u;
        g_opt.lr_repeat_next_ms = now_ms + 300u;

        float mx = 0.0f, my = 0.0f;
        bool lmb = false, rmb = false;
        if (rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb)) {
            g_opt.kb_anchor_mx = mx;
            g_opt.kb_anchor_my = my;
            g_opt.prev_lmb = lmb;
            g_opt.prev_rmb = rmb;
        } else {
            g_opt.kb_anchor_mx = -1.0f;
            g_opt.kb_anchor_my = -1.0f;
        }

        g_sh3_config.control_scheme = detected_device_to_scheme(rt_get_detected_input_device());
        g_opt.last_input_seq = rt_get_input_device_seq();

        build_opt_rows_for_tab(g_opt.cur_tab);
        g_opt.sel_row = find_first_selectable_opt_row();
        g_opt.active_row = g_opt.sel_row;
        return 0u;
    }

    if (g_opt.closing) {
        if (now_ms >= g_opt.close_ms + 220u) {
            if (g_opt.native_sys_dirty) {
                apply_sh3_u32_setter(0x0060B360u, 0xEu);
            }
            flush_pending_render_res_if_ready(now_ms, true);
            sh3_save_config();
            g_opt.active = false;
            g_opt.closing = false;
            g_opt.in_keybinds_screen = false;
            g_opt.capturing_key = false;
            g_opt.capturing_is_pad = false;
            g_opt.dragging_slider = false;
            modern_stage_mes_guard_tick(true);
            return 1u;
        }
        return 0u;
    }

    if (!g_opt.capturing_key && !g_sh3_config.show_overlay) {
        uint32_t cur_seq = rt_get_input_device_seq();
        if (cur_seq != g_opt.last_input_seq) {
            g_opt.last_input_seq = cur_seq;
            int auto_scheme = detected_device_to_scheme(rt_get_detected_input_device());
            if (auto_scheme != g_sh3_config.control_scheme) {
                OptId prev_id = (g_opt.sel_row >= 0 && g_opt.sel_row < g_opt.row_count)
                    ? g_opt.rows[g_opt.sel_row].id : OPT_CONTROL_SCHEME;
                g_sh3_config.control_scheme = auto_scheme;
                g_opt.dragging_slider = false;
                g_opt.drag_row_idx = -1;
                if (g_opt.cur_tab == OPT_TAB_CONTROLS) {
                    if (prev_id == OPT_MOUSE_SENS && auto_scheme != SCHEME_KB_MOUSE) prev_id = OPT_PAD_SENS;
                    else if (prev_id == OPT_PAD_SENS && auto_scheme == SCHEME_KB_MOUSE) prev_id = OPT_MOUSE_SENS;
                    build_opt_rows_for_tab(OPT_TAB_CONTROLS);
                    if (g_opt.in_keybinds_screen) {
                        g_opt.scroll_top = 0;
                        g_opt.sel_row = find_first_selectable_opt_row();
                        g_opt.tab_change_ms = now_ms;
                        memset(g_opt.row_glow, 0, sizeof(g_opt.row_glow));
                        memset(g_opt.scheme_glow, 0, sizeof(g_opt.scheme_glow));
                        g_opt.scheme_glow[auto_scheme] = 1.0f;
                    } else {
                        int found = -1;
                        for (int r = 0; r < g_opt.row_count; r++) {
                            if (g_opt.rows[r].id == prev_id && opt_row_selectable(r)) { found = r; break; }
                        }
                        if (found >= 0) g_opt.sel_row = found;
                        ensure_opt_sel_visible();
                    }
                    g_opt.active_row = g_opt.pointer_mode ? -1 : g_opt.sel_row;
                }
            }
        }
    }

    build_opt_rows_for_tab(g_opt.cur_tab);

    if (g_sh3_config.show_overlay) {
        return 0u;
    }

    if (g_opt.capturing_key) {
        int nkeys = 0;
        const bool *ks = SDL_GetKeyboardState(&nkeys);
        SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
        int pad_down = dinput_pad_poll_any_pressed();

        if (g_opt.capture_wait_release) {
            bool any_down = (mb != 0u) || (pad_down >= 0);
            if (!any_down && ks) {
                for (int i = 0; i < nkeys; i++) {
                    if (ks[i]) { any_down = true; break; }
                }
            }
            if (!any_down) {
                g_opt.capture_wait_release = false;
                g_opt.prev_lmb = false;
                g_opt.prev_rmb = false;
            }
            return 0u;
        }

        if (ks && rt_window_focused() && SDL_SCANCODE_ESCAPE < nkeys && ks[SDL_SCANCODE_ESCAPE]) {
            g_opt.capturing_key = false;
            g_opt.capturing_is_pad = false;
            g_opt.prev_cancel = true;
            play_opt_sfx(4u);
            return 0u;
        }

        if (g_opt.capturing_is_pad) {
            if (pad_down >= 0 && pad_down < PAD_BTN_COUNT) {
                assign_pad_bind_no_conflict(g_opt.capturing_id, static_cast<uint8_t>(pad_down));
                g_opt.capturing_key = false;
                g_opt.capturing_is_pad = false;
                g_opt.prev_confirm = g_opt.prev_cancel = g_opt.prev_del = true;
                g_opt.prev_up = g_opt.prev_down = g_opt.prev_left = g_opt.prev_right = true;
                g_opt.prev_tab_l = g_opt.prev_tab_r = true;
                play_opt_sfx(3u);
                return 0u;
            }
            float mx = 0.0f, my = 0.0f;
            bool lmb = false, rmb = false;
            if (rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb)) {
                if (rmb && !g_opt.prev_rmb) {
                    g_opt.capturing_key = false;
                    g_opt.capturing_is_pad = false;
                    play_opt_sfx(4u);
                }
                g_opt.prev_lmb = lmb;
                g_opt.prev_rmb = rmb;
            }
            return 0u;
        } else {
            if (rt_window_focused()) {
                uint8_t mbind = 0u;
                if (mb & SDL_BUTTON_LMASK)       mbind = kBindMouseLMB;
                else if (mb & SDL_BUTTON_RMASK)  mbind = kBindMouseRMB;
                else if (mb & SDL_BUTTON_MMASK)  mbind = kBindMouseMMB;
                else if (mb & SDL_BUTTON_X1MASK) mbind = kBindMouseX1;
                else if (mb & SDL_BUTTON_X2MASK) mbind = kBindMouseX2;
                if (mbind != 0u) {
                    assign_keybind_no_conflict(g_opt.capturing_id, mbind);
                    g_opt.capturing_key = false;
                    g_opt.prev_lmb = g_opt.prev_rmb = true;
                    g_opt.prev_confirm = g_opt.prev_cancel = true;
                    play_opt_sfx(3u);
                    return 0u;
                }
                if (ks) {
                    for (int i = 0; i < nkeys; i++) {
                        if (!ks[i]) continue;
                        uint8_t dik = sdl_scancode_to_dik_opt(static_cast<SDL_Scancode>(i));
                        if (dik != 0u) {
                            assign_keybind_no_conflict(g_opt.capturing_id, dik);
                            g_opt.capturing_key = false;
                            g_opt.prev_confirm = true;
                            g_opt.prev_up = g_opt.prev_down = g_opt.prev_left = g_opt.prev_right = true;
                            g_opt.prev_tab_l = g_opt.prev_tab_r = true;
                            play_opt_sfx(3u);
                            return 0u;
                        }
                    }
                }
            }
            return 0u;
        }
    }

    uint32_t pad = dinput_pad_menu_mask();
    bool up_now      = dinput_key_down(SDL_SCANCODE_UP)    || dinput_key_down(SDL_SCANCODE_W) || ((pad & 1u) != 0u);
    bool down_now    = dinput_key_down(SDL_SCANCODE_DOWN)  || dinput_key_down(SDL_SCANCODE_S) || ((pad & 2u) != 0u);
    bool left_now    = dinput_key_down(SDL_SCANCODE_LEFT)  || dinput_key_down(SDL_SCANCODE_A) || ((pad & 4u) != 0u);
    bool right_now   = dinput_key_down(SDL_SCANCODE_RIGHT) || dinput_key_down(SDL_SCANCODE_D) || ((pad & 8u) != 0u);
    bool tab_l_now   = dinput_key_down(SDL_SCANCODE_Q)     || dinput_key_down(SDL_SCANCODE_LEFTBRACKET)  || ((pad & 64u) != 0u);
    bool tab_r_now   = dinput_key_down(SDL_SCANCODE_E)     || dinput_key_down(SDL_SCANCODE_RIGHTBRACKET) || ((pad & 128u) != 0u);
    bool confirm_now = dinput_key_down(SDL_SCANCODE_RETURN)|| dinput_key_down(SDL_SCANCODE_KP_ENTER) ||
                       dinput_key_down(SDL_SCANCODE_SPACE) || ((pad & 16u) != 0u);
    bool cancel_now  = dinput_key_down(SDL_SCANCODE_ESCAPE)|| dinput_key_down(SDL_SCANCODE_BACKSPACE) || ((pad & 32u) != 0u);
    bool del_now     = dinput_key_down(SDL_SCANCODE_DELETE)|| ((pad & 256u) != 0u);

    bool up_trig = up_now && !g_opt.prev_up;
    bool down_trig = down_now && !g_opt.prev_down;
    if ((up_now || down_now) && !(up_trig || down_trig) && now_ms >= g_opt.repeat_next_ms) {
        up_trig = up_now;
        down_trig = down_now;
        g_opt.repeat_next_ms = now_ms + 115u;
    } else if (up_trig || down_trig) {
        g_opt.repeat_next_ms = now_ms + 320u;
    }

    bool left_trig = left_now && !g_opt.prev_left;
    bool right_trig = right_now && !g_opt.prev_right;
    if ((left_now || right_now) && !(left_trig || right_trig) && now_ms >= g_opt.lr_repeat_next_ms) {
        left_trig = left_now;
        right_trig = right_now;
        g_opt.lr_repeat_next_ms = now_ms + 85u;
    } else if (left_trig || right_trig) {
        g_opt.lr_repeat_next_ms = now_ms + 290u;
    }

    bool tab_l_trig   = tab_l_now && !g_opt.prev_tab_l;
    bool tab_r_trig   = tab_r_now && !g_opt.prev_tab_r;
    bool confirm_trig = confirm_now && !g_opt.prev_confirm;
    bool cancel_trig  = cancel_now && !g_opt.prev_cancel;
    bool del_trig     = del_now && !g_opt.prev_del;

    g_opt.prev_up = up_now;
    g_opt.prev_down = down_now;
    g_opt.prev_left = left_now;
    g_opt.prev_right = right_now;
    g_opt.prev_tab_l = tab_l_now;
    g_opt.prev_tab_r = tab_r_now;
    g_opt.prev_confirm = confirm_now;
    g_opt.prev_cancel = cancel_now;
    g_opt.prev_del = del_now;

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool has_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);
    bool lmb_click = has_mouse && lmb && !g_opt.prev_lmb;
    bool rmb_click = has_mouse && rmb && !g_opt.prev_rmb;
    g_opt.prev_lmb = has_mouse ? lmb : false;
    g_opt.prev_rmb = has_mouse ? rmb : false;

    if (!lmb) {
        if (g_opt.dragging_slider) {
            g_opt.dragging_slider = false;
            g_opt.drag_row_idx = -1;
            sh3_save_config();
        }
    }

    int vis_cap = opt_visible_row_cap();
    if (fabsf(g_opt.pending_wheel) > 0.1f && g_opt.row_count > vis_cap) {
        int dir = (g_opt.pending_wheel > 0.0f) ? -1 : 1;
        g_opt.pending_wheel = 0.0f;
        int max_scroll = std::max(0, g_opt.row_count - vis_cap);
        g_opt.scroll_top = std::clamp(g_opt.scroll_top + dir, 0, max_scroll);
        if (!g_opt.pointer_mode) {
            int clamped = std::clamp(g_opt.sel_row, g_opt.scroll_top, g_opt.scroll_top + vis_cap - 1);
            if (!opt_row_selectable(clamped)) clamped = step_selectable_opt_row(clamped, dir > 0 ? 1 : -1);
            g_opt.sel_row = clamped;
        }
    } else {
        g_opt.pending_wheel = 0.0f;
    }

    if (g_opt.dragging_slider && has_mouse && lmb &&
        g_opt.drag_row_idx >= 0 && g_opt.drag_row_idx < g_opt.vis_row_count) {
        const NormRect &sr = g_opt.slider_rects[g_opt.drag_row_idx];
        int r_idx = g_opt.vis_row_map[g_opt.drag_row_idx];
        if (r_idx >= 0 && r_idx < g_opt.row_count && sr.x1 > sr.x0 + 0.005f) {
            float t = clamp_f((mx - sr.x0) / (sr.x1 - sr.x0), 0.0f, 1.0f);
            set_opt_slider_norm(g_opt.rows[r_idx].id, t, true);
            g_opt.sel_row = r_idx;
            g_opt.active_row = r_idx;
        }
        return 0u;
    }

    if (has_mouse) {
        if (g_opt.kb_anchor_mx < 0.0f) {
            g_opt.kb_anchor_mx = mx;
            g_opt.kb_anchor_my = my;
        }
        float adx = mx - g_opt.kb_anchor_mx;
        float ady = my - g_opt.kb_anchor_my;
        if (adx * adx + ady * ady > 0.000018f || lmb_click) {
            g_opt.pointer_mode = true;
            g_opt.kb_anchor_mx = mx;
            g_opt.kb_anchor_my = my;
        }
    }

    if (up_trig || down_trig || left_trig || right_trig || tab_l_trig || tab_r_trig || confirm_trig) {
        g_opt.pointer_mode = false;
        if (has_mouse) {
            g_opt.kb_anchor_mx = mx;
            g_opt.kb_anchor_my = my;
        }
    }

    if (tab_l_trig || tab_r_trig) {
        int dir = tab_r_trig ? 1 : -1;
        if (g_opt.in_keybinds_screen) {
            switch_keybind_scheme(g_sh3_config.control_scheme + dir, now_ms);
        } else {
            switch_opt_tab(g_opt.cur_tab + dir, now_ms);
        }
        return 0u;
    }

    if (up_trig && g_opt.row_count > 0) {
        g_opt.sel_row = step_selectable_opt_row(g_opt.sel_row, -1);
        g_opt.active_row = g_opt.sel_row;
        ensure_opt_sel_visible();
        play_opt_sfx(1u);
    } else if (down_trig && g_opt.row_count > 0) {
        g_opt.sel_row = step_selectable_opt_row(g_opt.sel_row, 1);
        g_opt.active_row = g_opt.sel_row;
        ensure_opt_sel_visible();
        play_opt_sfx(1u);
    }

    if ((left_trig || right_trig) && g_opt.sel_row >= 0 && g_opt.sel_row < g_opt.row_count) {
        const OptRowDesc &row = g_opt.rows[g_opt.sel_row];
        g_opt.active_row = g_opt.sel_row;
        if (row.kind == OPT_KIND_ENUM || row.kind == OPT_KIND_SLIDER) {
            step_opt_row(row.id, right_trig ? 1 : -1);
        } else if (g_opt.in_keybinds_screen) {
        }
    }

    if (confirm_trig && g_opt.sel_row >= 0 && g_opt.sel_row < g_opt.row_count) {
        const OptRowDesc &row = g_opt.rows[g_opt.sel_row];
        g_opt.active_row = g_opt.sel_row;
        if (row.kind == OPT_KIND_SUBMENU && row.id == OPT_EDIT_KEYBINDS) {
            enter_keybinds_screen(now_ms);
            return 0u;
        } else if (row.kind == OPT_KIND_KEY) {
            g_opt.capturing_key = true;
            g_opt.capturing_is_pad = false;
            g_opt.capturing_id = row.id;
            g_opt.capture_wait_release = true;
            play_opt_sfx(3u);
        } else if (row.kind == OPT_KIND_PAD_KEY) {
            g_opt.capturing_key = true;
            g_opt.capturing_is_pad = true;
            g_opt.capturing_id = row.id;
            g_opt.capture_wait_release = true;
            play_opt_sfx(3u);
        } else if (row.kind == OPT_KIND_ACTION && row.id == OPT_RESET_KB_BINDS) {
            sh3_reset_default_keybinds();
            sh3_save_config();
            play_opt_sfx(3u);
        } else if (row.kind == OPT_KIND_ACTION && row.id == OPT_RESET_PAD_BINDS) {
            sh3_reset_default_pad_binds();
            sh3_save_config();
            play_opt_sfx(3u);
        } else if (row.kind == OPT_KIND_ENUM) {
            step_opt_row(row.id, 1);
        }
    }

    if (del_trig && g_opt.sel_row >= 0 && g_opt.sel_row < g_opt.row_count) {
        const OptRowDesc &row = g_opt.rows[g_opt.sel_row];
        uint8_t def_val = 0u;
        if (row.kind == OPT_KIND_KEY && keybind_ptr_for_id(row.id, &def_val)) {
            assign_keybind_no_conflict(row.id, def_val);
            play_opt_sfx(5u);
        } else if (row.kind == OPT_KIND_PAD_KEY && pad_bind_ptr_for_id(row.id, &def_val)) {
            assign_pad_bind_no_conflict(row.id, def_val);
            play_opt_sfx(5u);
        }
    }

    if (has_mouse && g_opt.pointer_mode) {
        if (g_opt.in_keybinds_screen) {
            g_opt.hover_tab = -1;
            int h_sch = -1;
            for (int s = 0; s < 3; s++) {
                const NormRect &r = g_opt.scheme_rects[s];
                if (mx >= r.x0 && mx <= r.x1 && my >= r.y0 && my <= r.y1) {
                    h_sch = s;
                    break;
                }
            }
            g_opt.hover_scheme = h_sch;
            if (lmb_click && h_sch >= 0) {
                switch_keybind_scheme(h_sch, now_ms);
                return 0u;
            }
        } else {
            g_opt.hover_scheme = -1;
            int h_tab = -1;
            for (int t = 0; t < OPT_TAB_COUNT; t++) {
                const NormRect &r = g_opt.tab_rects[t];
                if (mx >= r.x0 && mx <= r.x1 && my >= r.y0 && my <= r.y1) {
                    h_tab = t;
                    break;
                }
            }
            g_opt.hover_tab = h_tab;
            if (lmb_click && h_tab >= 0) {
                switch_opt_tab(h_tab, now_ms);
                return 0u;
            }
        }

        int h_vis = -1;
        for (int v = 0; v < g_opt.vis_row_count; v++) {
            int r_idx = g_opt.vis_row_map[v];
            if (!opt_row_selectable(r_idx)) continue;
            const NormRect &r = g_opt.row_rects[v];
            if (mx >= r.x0 && mx <= r.x1 && my >= r.y0 && my <= r.y1) {
                h_vis = v;
                break;
            }
        }

        if (h_vis >= 0) {
            int r_idx = g_opt.vis_row_map[h_vis];
            g_opt.hover_row = r_idx;
            if (r_idx != g_opt.active_row) {
                g_opt.active_row = r_idx;
                g_opt.sel_row = r_idx;
                play_opt_sfx(1u);
            }
            if (lmb_click && r_idx >= 0 && r_idx < g_opt.row_count) {
                const OptRowDesc &row = g_opt.rows[r_idx];
                if (row.kind == OPT_KIND_SLIDER) {
                    const NormRect &sr = g_opt.slider_rects[h_vis];
                    if (sr.x1 > sr.x0 + 0.005f && mx >= sr.x0 - 0.015f && mx <= sr.x1 + 0.015f) {
                        float t = clamp_f((mx - sr.x0) / (sr.x1 - sr.x0), 0.0f, 1.0f);
                        set_opt_slider_norm(row.id, t, true);
                        g_opt.dragging_slider = true;
                        g_opt.drag_row_idx = h_vis;
                    }
                } else if (row.kind == OPT_KIND_ENUM) {
                    const NormRect &al = g_opt.arrow_l_rects[h_vis];
                    const NormRect &ar = g_opt.arrow_r_rects[h_vis];
                    if (mx >= al.x0 && mx <= al.x1 && my >= al.y0 && my <= al.y1) {
                        step_opt_row(row.id, -1);
                    } else if (mx >= ar.x0 && mx <= ar.x1 && my >= ar.y0 && my <= ar.y1) {
                        step_opt_row(row.id, 1);
                    } else {
                        step_opt_row(row.id, 1);
                    }
                } else if (row.kind == OPT_KIND_SUBMENU && row.id == OPT_EDIT_KEYBINDS) {
                    enter_keybinds_screen(now_ms);
                    return 0u;
                } else if (row.kind == OPT_KIND_KEY) {
                    g_opt.capturing_key = true;
                    g_opt.capturing_is_pad = false;
                    g_opt.capturing_id = row.id;
                    g_opt.capture_wait_release = true;
                    play_opt_sfx(3u);
                } else if (row.kind == OPT_KIND_PAD_KEY) {
                    g_opt.capturing_key = true;
                    g_opt.capturing_is_pad = true;
                    g_opt.capturing_id = row.id;
                    g_opt.capture_wait_release = true;
                    play_opt_sfx(3u);
                } else if (row.kind == OPT_KIND_ACTION && row.id == OPT_RESET_KB_BINDS) {
                    sh3_reset_default_keybinds();
                    sh3_save_config();
                    play_opt_sfx(3u);
                } else if (row.kind == OPT_KIND_ACTION && row.id == OPT_RESET_PAD_BINDS) {
                    sh3_reset_default_pad_binds();
                    sh3_save_config();
                    play_opt_sfx(3u);
                }
            }
        } else {
            g_opt.hover_row = -1;
            g_opt.active_row = -1;
        }
    } else if (!g_opt.pointer_mode) {
        g_opt.hover_tab = -1;
        g_opt.hover_scheme = -1;
        g_opt.hover_row = -1;
        g_opt.active_row = g_opt.sel_row;
    }

    if (cancel_trig || rmb_click) {
        if (g_opt.in_keybinds_screen) {
            exit_keybinds_screen(now_ms);
            return 0u;
        }
        play_opt_sfx(4u);
        g_opt.closing = true;
        g_opt.close_ms = now_ms;
        g_opt.capturing_key = false;
        g_opt.capturing_is_pad = false;
        g_opt.dragging_slider = false;
        return 0u;
    }

    return 0u;
}

void modern_render_options_menu(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_options_active()) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    ImFont *serif = d3d12_get_serif_font();
    ImFont *sans  = d3d12_get_sans_font();
    if (!serif) serif = ImGui::GetFont();
    if (!sans)  sans  = ImGui::GetFont();

    const ImGuiIO &io = ImGui::GetIO();
    if (!g_sh3_config.show_overlay && fabsf(io.MouseWheel) > 0.01f) {
        g_opt.pending_wheel += io.MouseWheel;
    }

    Uint64 now_ms = SDL_GetTicks();
    float dt = (g_opt.last_render_ms > 0) ? clamp_f(static_cast<float>(now_ms - g_opt.last_render_ms) * 0.001f, 0.001f, 0.05f) : (1.0f / 60.0f);
    g_opt.last_render_ms = now_ms;

    float ui_fade = ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_opt.open_ms) * 0.001f / 0.34f, 0.0f, 1.0f));
    float tab_fade = ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_opt.tab_change_ms) * 0.001f / 0.22f, 0.0f, 1.0f));
    float body_alpha = ui_fade * (0.20f + 0.80f * tab_fade);

    const float scale = clamp_f(vp_h / 1080.0f, 0.55f, 2.2f);
    const float t_sec = static_cast<float>(now_ms) * 0.001f;
    const float pulse = 0.94f + 0.06f * sinf(t_sec * 2.2f);
    const float glow_in  = 1.0f - expf(-11.0f * dt);
    const float glow_out = 1.0f - expf(-9.0f * dt);

    const bool show_ctrl_diag = (g_opt.cur_tab == OPT_TAB_CONTROLS) &&
                                (g_sh3_config.control_scheme == SCHEME_XBOX ||
                                 g_sh3_config.control_scheme == SCHEME_PS);
    const bool diag_is_ps     = (g_sh3_config.control_scheme == SCHEME_PS);

    {
        uint32_t bg_w = 0, bg_h = 0;
        uint64_t bg_tex = d3d12_get_options_bg_tex(&bg_w, &bg_h);
        if (bg_tex != 0ull && bg_w > 0u && bg_h > 0u) {
            float src_asp = static_cast<float>(bg_w) / static_cast<float>(bg_h);
            float dst_asp = vp_w / vp_h;
            float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
            if (dst_asp > src_asp) {
                float keep = src_asp / dst_asp;
                v0 = (1.0f - keep) * 0.5f;
                v1 = 1.0f - v0;
            } else if (dst_asp < src_asp) {
                float keep = dst_asp / src_asp;
                u0 = (1.0f - keep) * 0.5f;
                u1 = 1.0f - u0;
            }
            dl->AddImage(static_cast<ImTextureID>(bg_tex),
                         ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                         ImVec2(u0, v0), ImVec2(u1, v1),
                         IM_COL32(255, 255, 255, 255));
        }
    }

    {
        ImU32 blk_hi  = IM_COL32(4, 3, 3, static_cast<int>(246.0f * ui_fade));
        ImU32 blk_mid = IM_COL32(4, 3, 3, static_cast<int>(195.0f * ui_fade));
        ImU32 blk_0   = IM_COL32(4, 3, 3, 0);

        float top_solid = vp_y + vp_h * 0.118f;
        float top_fade  = vp_y + vp_h * 0.185f;
        dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, top_solid), blk_hi);
        dl->AddRectFilledMultiColor(ImVec2(vp_x, top_solid), ImVec2(vp_x + vp_w, top_fade),
                                    blk_hi, blk_hi, blk_0, blk_0);

        float bot_fade  = vp_y + vp_h * 0.775f;
        float bot_solid = vp_y + vp_h * 0.835f;
        dl->AddRectFilledMultiColor(ImVec2(vp_x, bot_fade), ImVec2(vp_x + vp_w, bot_solid),
                                    blk_0, blk_0, blk_hi, blk_hi);
        dl->AddRectFilled(ImVec2(vp_x, bot_solid), ImVec2(vp_x + vp_w, vp_y + vp_h), blk_hi);

        if (show_ctrl_diag) {
            draw_smooth_radial_glow(dl, vp_x + vp_w * 0.275f, vp_y + vp_h * 0.485f,
                                    vp_w * 0.28f, vp_h * 0.37f,
                                    8, 5, 5, static_cast<int>(178.0f * ui_fade));
            draw_smooth_radial_glow(dl, vp_x + vp_w * 0.742f, vp_y + vp_h * 0.485f,
                                    vp_w * 0.29f, vp_h * 0.36f,
                                    6, 4, 4, static_cast<int>(165.0f * ui_fade));
        } else {
            draw_smooth_radial_glow(dl, vp_x + vp_w * 0.535f, vp_y + vp_h * 0.485f,
                                    vp_w * 0.36f, vp_h * 0.36f,
                                    8, 5, 5, static_cast<int>(165.0f * ui_fade));
        }
        dl->AddRectFilledMultiColor(ImVec2(vp_x, top_solid), ImVec2(vp_x + vp_w * 0.09f, bot_solid),
                                    blk_mid, blk_0, blk_0, blk_mid);
        dl->AddRectFilledMultiColor(ImVec2(vp_x + vp_w * 0.91f, top_solid), ImVec2(vp_x + vp_w, bot_solid),
                                    blk_0, blk_mid, blk_mid, blk_0);
    }

    if (!g_opt.in_keybinds_screen) {
        float tab_sz    = 33.5f * scale;
        float tab_track = 3.0f * scale;
        float tab_gap   = 56.0f * scale;
        float tab_cy    = vp_y + vp_h * 0.068f;

        float widths[OPT_TAB_COUNT] = {};
        float total_w = 0.0f;
        for (int i = 0; i < OPT_TAB_COUNT; i++) {
            widths[i] = measure_tracked_text_utf8(serif, tab_sz, tab_track, kOptTabNames[i]);
            total_w += widths[i];
            if (i + 1 < OPT_TAB_COUNT) total_w += tab_gap;
        }

        float cur_x = vp_x + (vp_w - total_w) * 0.5f;
        for (int i = 0; i < OPT_TAB_COUNT; i++) {
            bool is_cur = (i == g_opt.cur_tab);
            bool is_hov = (g_opt.pointer_mode && g_opt.hover_tab == i);
            float target = is_cur ? 1.0f : (is_hov ? 0.45f : 0.0f);
            float rate = (target > g_opt.tab_glow[i]) ? glow_in : glow_out;
            g_opt.tab_glow[i] += (target - g_opt.tab_glow[i]) * rate;
            float g = clamp_f(g_opt.tab_glow[i], 0.0f, 1.0f);

            float tcx = cur_x + widths[i] * 0.5f;
            float hit_pad_x = 22.0f * scale;
            float hit_pad_y = 22.0f * scale;
            g_opt.tab_rects[i] = {
                (cur_x - hit_pad_x - vp_x) / vp_w,
                (tab_cy - hit_pad_y - vp_y) / vp_h,
                (cur_x + widths[i] + hit_pad_x - vp_x) / vp_w,
                (tab_cy + hit_pad_y - vp_y) / vp_h,
            };

            if (g > 0.005f) {
                float gw = widths[i] * 0.72f + 46.0f * scale;
                float gh = 36.0f * scale;
                draw_smooth_radial_glow(dl, tcx, tab_cy, gw, gh,
                                        186, 108, 76, static_cast<int>(138.0f * ui_fade * g * pulse));
            }

            int tr = static_cast<int>(148.0f + (254.0f - 148.0f) * g);
            int tg = static_cast<int>(140.0f + (248.0f - 140.0f) * g);
            int tb = static_cast<int>(132.0f + (238.0f - 132.0f) * g);
            int ta = static_cast<int>((188.0f + (255.0f - 188.0f) * g) * ui_fade);
            ImU32 col = IM_COL32(tr, tg, tb, ta);
            ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((190.0f + 50.0f * g) * ui_fade));

            draw_tracked_text_left(dl, serif, tab_sz, cur_x, tab_cy - tab_sz * 0.52f, tab_track,
                                   col, shd, 1.8f * scale, kOptTabNames[i]);
            cur_x += widths[i] + tab_gap;
        }
    } else {
        static const char *kSchemeTabs[3] = {"KEYBOARD & MOUSE", "XBOX CONTROLLER", "PLAYSTATION CONTROLLER"};
        float sub_sz = 15.0f * scale;
        draw_tracked_text_centered(dl, sans, sub_sz, vp_x + vp_w * 0.50f, vp_y + vp_h * 0.024f, 4.2f * scale,
                                   IM_COL32(182, 166, 152, static_cast<int>(198.0f * ui_fade)),
                                   IM_COL32(0, 0, 0, static_cast<int>(185.0f * ui_fade)),
                                   1.2f * scale, "CONTROLS  /  EDIT KEYBINDINGS");

        float tab_sz    = 28.5f * scale;
        float tab_track = 2.6f * scale;
        float tab_gap   = 52.0f * scale;
        float tab_cy    = vp_y + vp_h * 0.077f;

        float widths[3] = {};
        float total_w = 0.0f;
        for (int s = 0; s < 3; s++) {
            widths[s] = measure_tracked_text_utf8(serif, tab_sz, tab_track, kSchemeTabs[s]);
            total_w += widths[s];
            if (s + 1 < 3) total_w += tab_gap;
        }

        int cur_scheme = std::clamp(g_sh3_config.control_scheme, 0, 2);
        float cur_x = vp_x + (vp_w - total_w) * 0.5f;
        for (int s = 0; s < 3; s++) {
            bool is_cur = (s == cur_scheme);
            bool is_hov = (g_opt.pointer_mode && g_opt.hover_scheme == s);
            float target = is_cur ? 1.0f : (is_hov ? 0.45f : 0.0f);
            float rate = (target > g_opt.scheme_glow[s]) ? glow_in : glow_out;
            g_opt.scheme_glow[s] += (target - g_opt.scheme_glow[s]) * rate;
            float g = clamp_f(g_opt.scheme_glow[s], 0.0f, 1.0f);

            float tcx = cur_x + widths[s] * 0.5f;
            float hit_pad_x = 18.0f * scale;
            float hit_pad_y = 20.0f * scale;
            g_opt.scheme_rects[s] = {
                (cur_x - hit_pad_x - vp_x) / vp_w,
                (tab_cy - hit_pad_y - vp_y) / vp_h,
                (cur_x + widths[s] + hit_pad_x - vp_x) / vp_w,
                (tab_cy + hit_pad_y - vp_y) / vp_h,
            };

            if (g > 0.005f) {
                float gw = widths[s] * 0.68f + 42.0f * scale;
                float gh = 32.0f * scale;
                draw_smooth_radial_glow(dl, tcx, tab_cy, gw, gh,
                                        186, 108, 76, static_cast<int>(136.0f * ui_fade * g * pulse));
            }

            int tr = static_cast<int>(146.0f + (254.0f - 146.0f) * g);
            int tg = static_cast<int>(138.0f + (248.0f - 138.0f) * g);
            int tb = static_cast<int>(130.0f + (238.0f - 130.0f) * g);
            int ta = static_cast<int>((185.0f + (255.0f - 185.0f) * g) * ui_fade);
            ImU32 col = IM_COL32(tr, tg, tb, ta);
            ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((190.0f + 50.0f * g) * ui_fade));

            draw_tracked_text_left(dl, serif, tab_sz, cur_x, tab_cy - tab_sz * 0.52f, tab_track,
                                   col, shd, 1.8f * scale, kSchemeTabs[s]);
            cur_x += widths[s] + tab_gap;
        }
    }

    {
        int vis_cap = opt_visible_row_cap();
        int vis_n = std::min(vis_cap, std::max(0, g_opt.row_count - g_opt.scroll_top));
        g_opt.vis_row_count = vis_n;

        float row_sz    = (show_ctrl_diag ? 27.5f : 31.5f) * scale;
        float row_track = (show_ctrl_diag ? 0.6f : 0.9f) * scale;
        float row_step  = (g_opt.row_count >= 9) ? (vp_h * 0.0605f) : (vp_h * 0.0645f);
        float list_h    = static_cast<float>(std::max(vis_n, 1) - 1) * row_step;
        float start_cy  = (vis_n <= 6) ? (vp_y + vp_h * 0.475f - list_h * 0.5f) : (vp_y + vp_h * 0.222f);

        float label_x = vp_x + vp_w * (show_ctrl_diag ? 0.082f : 0.348f);
        float val_x   = vp_x + vp_w * (show_ctrl_diag ? 0.292f : 0.628f);
        float row_x0  = vp_x + vp_w * (show_ctrl_diag ? 0.064f : 0.320f);
        float row_x1  = vp_x + vp_w * (show_ctrl_diag ? 0.472f : 0.805f);
        float glow_cx = vp_x + vp_w * (show_ctrl_diag ? 0.268f : 0.550f);
        float glow_hw = vp_w * (show_ctrl_diag ? 0.228f : 0.280f);
        float glow_hh = (show_ctrl_diag ? 26.5f : 30.0f) * scale;
        float sb_x    = vp_x + vp_w * (show_ctrl_diag ? 0.484f : 0.820f);

        for (int r = 0; r < g_opt.row_count; r++) {
            bool is_act = (r == g_opt.active_row && opt_row_selectable(r));
            float target = is_act ? 1.0f : 0.0f;
            float rate = (target > g_opt.row_glow[r]) ? glow_in : glow_out;
            g_opt.row_glow[r] += (target - g_opt.row_glow[r]) * rate;
        }

        for (int v = 0; v < vis_n; v++) {
            int r_idx = g_opt.scroll_top + v;
            g_opt.vis_row_map[v] = r_idx;
            const OptRowDesc &row = g_opt.rows[r_idx];

            float cy = start_cy + static_cast<float>(v) * row_step;
            float g  = clamp_f(g_opt.row_glow[r_idx], 0.0f, 1.0f);

            g_opt.row_rects[v] = {
                (row_x0 - vp_x) / vp_w,
                (cy - row_step * 0.48f - vp_y) / vp_h,
                (row_x1 - vp_x) / vp_w,
                (cy + row_step * 0.48f - vp_y) / vp_h,
            };
            g_opt.arrow_l_rects[v] = {0, 0, 0, 0};
            g_opt.arrow_r_rects[v] = {0, 0, 0, 0};
            g_opt.slider_rects[v]  = {0, 0, 0, 0};

            if (row.kind == OPT_KIND_HEADER) {
                float hdr_sz = (show_ctrl_diag ? 16.5f : 18.0f) * scale;
                float hdr_tr = 4.2f * scale;
                ImU32 hcol = IM_COL32(204, 152, 128, static_cast<int>(195.0f * body_alpha));
                ImU32 hshd = IM_COL32(0, 0, 0, static_cast<int>(190.0f * body_alpha));
                draw_tracked_text_left(dl, sans, hdr_sz, label_x, cy - hdr_sz * 0.42f + 2.0f * scale,
                                       hdr_tr, hcol, hshd, 1.2f * scale, row.label);
                continue;
            }

            if (g > 0.005f) {
                draw_smooth_radial_glow(dl, glow_cx, cy, glow_hw, glow_hh,
                                        178, 72, 54, static_cast<int>(158.0f * body_alpha * g * pulse));
                draw_smooth_radial_glow(dl, glow_cx, cy, glow_hw * 0.72f, glow_hh * 0.56f,
                                        236, 168, 138, static_cast<int>(68.0f * body_alpha * g * pulse));
            }

            int tr = static_cast<int>(184.0f + (255.0f - 184.0f) * g);
            int tg = static_cast<int>(177.0f + (250.0f - 177.0f) * g);
            int tb = static_cast<int>(167.0f + (242.0f - 167.0f) * g);
            int ta = static_cast<int>((218.0f + (255.0f - 218.0f) * g) * body_alpha);
            ImU32 col = IM_COL32(tr, tg, tb, ta);
            ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((205.0f + 38.0f * g) * body_alpha));

            draw_tracked_text_left(dl, serif, row_sz, label_x, cy - row_sz * 0.52f, row_track,
                                   col, shd, 1.8f * scale, row.label);

            char val_str[64] = {};
            float slider_t = 0.0f;
            format_opt_value(row.id, val_str, sizeof(val_str), &slider_t);

            if (row.kind == OPT_KIND_SLIDER) {
                float rail_x0 = val_x + 8.0f * scale;
                float rail_w  = vp_w * (show_ctrl_diag ? 0.105f : 0.125f);
                float rail_x1 = rail_x0 + rail_w;
                float brk_h   = 6.5f * scale;
                float brk_w   = 3.8f * scale;
                float thick   = std::max(1.1f, 1.4f * scale);

                g_opt.slider_rects[v] = {
                    (rail_x0 - vp_x) / vp_w,
                    (cy - row_step * 0.42f - vp_y) / vp_h,
                    (rail_x1 - vp_x) / vp_w,
                    (cy + row_step * 0.42f - vp_y) / vp_h,
                };

                ImU32 brk_col  = IM_COL32(188, 178, 166, static_cast<int>((165.0f + 75.0f * g) * body_alpha));
                ImU32 rail_bg  = IM_COL32(142, 134, 126, static_cast<int>((140.0f + 50.0f * g) * body_alpha));
                ImU32 rail_fg  = IM_COL32(246, 236, 224, static_cast<int>((195.0f + 60.0f * g) * body_alpha));
                ImU32 thumb_c  = IM_COL32(255, 250, 242, static_cast<int>((220.0f + 35.0f * g) * body_alpha));

                dl->AddLine(ImVec2(rail_x0 - brk_w, cy - brk_h), ImVec2(rail_x0 - brk_w, cy + brk_h), brk_col, thick);
                dl->AddLine(ImVec2(rail_x0 - brk_w, cy - brk_h), ImVec2(rail_x0, cy - brk_h), brk_col, thick);
                dl->AddLine(ImVec2(rail_x0 - brk_w, cy + brk_h), ImVec2(rail_x0, cy + brk_h), brk_col, thick);

                dl->AddLine(ImVec2(rail_x1 + brk_w, cy - brk_h), ImVec2(rail_x1 + brk_w, cy + brk_h), brk_col, thick);
                dl->AddLine(ImVec2(rail_x1, cy - brk_h), ImVec2(rail_x1 + brk_w, cy - brk_h), brk_col, thick);
                dl->AddLine(ImVec2(rail_x1, cy + brk_h), ImVec2(rail_x1 + brk_w, cy + brk_h), brk_col, thick);

                float thumb_x = rail_x0 + rail_w * clamp_f(slider_t, 0.0f, 1.0f);
                dl->AddLine(ImVec2(rail_x0, cy), ImVec2(rail_x1, cy), rail_bg, thick);
                if (thumb_x > rail_x0 + 1.0f) {
                    dl->AddLine(ImVec2(rail_x0, cy), ImVec2(thumb_x, cy), rail_fg, thick * 1.45f);
                }

                float thumb_r = (4.5f + 1.1f * g) * scale;
                if (g > 0.05f) {
                    dl->AddCircleFilled(ImVec2(thumb_x, cy), thumb_r * 2.1f,
                                        IM_COL32(236, 152, 118, static_cast<int>(72.0f * body_alpha * g)), 20);
                }
                dl->AddCircleFilled(ImVec2(thumb_x, cy), thumb_r, thumb_c, 20);

                draw_tracked_text_left(dl, serif, row_sz * 0.94f, rail_x1 + 16.0f * scale, cy - row_sz * 0.49f,
                                       row_track, col, shd, 1.6f * scale, val_str);
            } else if (row.kind == OPT_KIND_ENUM) {
                bool is_locked_enum = (row.id == OPT_RENDER_TIER && dx_upscaler_is_scaling_active()) ||
                                      (row.id == OPT_ANTI_ALIASING &&
                                       (g_sh3_config.dx12_upscaler == UPSCALER_DLSS || g_sh3_config.dx12_upscaler == UPSCALER_FSR));
                ImU32 vcol = is_locked_enum
                    ? IM_COL32(168, 158, 148, static_cast<int>((150.0f + 50.0f * g) * body_alpha))
                    : col;
                float vw = measure_tracked_text_utf8(serif, row_sz, row_track, val_str);
                draw_tracked_text_left(dl, serif, row_sz, val_x, cy - row_sz * 0.52f, row_track,
                                       vcol, shd, 1.8f * scale, val_str);

                if (g > 0.04f && !is_locked_enum) {
                    float arr_a = body_alpha * g;
                    ImU32 arr_c = IM_COL32(246, 236, 224, static_cast<int>(235.0f * arr_a));
                    float chev_w = 5.2f * scale;
                    float chev_h = 5.8f * scale;
                    float thick  = std::max(1.35f, 1.65f * scale);

                    float lx = val_x - 18.0f * scale;
                    dl->AddLine(ImVec2(lx + chev_w, cy - chev_h), ImVec2(lx, cy), arr_c, thick);
                    dl->AddLine(ImVec2(lx, cy), ImVec2(lx + chev_w, cy + chev_h), arr_c, thick);

                    float rx = val_x + vw + 18.0f * scale;
                    dl->AddLine(ImVec2(rx - chev_w, cy - chev_h), ImVec2(rx, cy), arr_c, thick);
                    dl->AddLine(ImVec2(rx, cy), ImVec2(rx - chev_w, cy + chev_h), arr_c, thick);

                    g_opt.arrow_l_rects[v] = {
                        (lx - 14.0f * scale - vp_x) / vp_w,
                        (cy - row_step * 0.45f - vp_y) / vp_h,
                        (lx + 16.0f * scale - vp_x) / vp_w,
                        (cy + row_step * 0.45f - vp_y) / vp_h,
                    };
                    g_opt.arrow_r_rects[v] = {
                        (rx - 16.0f * scale - vp_x) / vp_w,
                        (cy - row_step * 0.45f - vp_y) / vp_h,
                        (rx + 18.0f * scale - vp_x) / vp_w,
                        (cy + row_step * 0.45f - vp_y) / vp_h,
                    };
                }
            } else if (row.kind == OPT_KIND_SUBMENU) {
                float vw = measure_tracked_text_utf8(serif, row_sz * 0.94f, row_track, val_str);
                draw_tracked_text_left(dl, serif, row_sz * 0.94f, val_x, cy - row_sz * 0.49f, row_track,
                                       col, shd, 1.8f * scale, val_str);
                float rx = val_x + vw + 16.0f * scale;
                float chev_w = 5.2f * scale;
                float chev_h = 5.8f * scale;
                ImU32 chev_c = IM_COL32(236, 222, 206, static_cast<int>((145.0f + 100.0f * g) * body_alpha));
                dl->AddLine(ImVec2(rx - chev_w, cy - chev_h), ImVec2(rx, cy), chev_c, std::max(1.3f, 1.6f * scale));
                dl->AddLine(ImVec2(rx, cy), ImVec2(rx - chev_w, cy + chev_h), chev_c, std::max(1.3f, 1.6f * scale));
            } else if (row.kind == OPT_KIND_KEY || row.kind == OPT_KIND_PAD_KEY) {
                bool is_cap = (g_opt.capturing_key && g_opt.capturing_id == row.id);
                ImU32 kcol = is_cap
                    ? IM_COL32(252, 198, 134, static_cast<int>((185.0f + 70.0f * sinf(t_sec * 6.0f)) * body_alpha))
                    : col;
                draw_tracked_text_left(dl, serif, row_sz, val_x, cy - row_sz * 0.52f, row_track,
                                       kcol, shd, 1.8f * scale, val_str);
            } else {
                draw_tracked_text_left(dl, serif, row_sz * 0.94f, val_x, cy - row_sz * 0.50f, row_track,
                                       col, shd, 1.8f * scale, val_str);
            }
        }

        if (g_opt.row_count > vis_cap) {
            float track_y0 = start_cy - row_step * 0.42f;
            float track_y1 = start_cy + static_cast<float>(vis_n - 1) * row_step + row_step * 0.42f;
            float track_h  = std::max(24.0f, track_y1 - track_y0);
            float track_w  = std::max(1.5f, 2.2f * scale);
            int max_scroll = std::max(1, g_opt.row_count - vis_cap);
            float vis_frac = clamp_f(static_cast<float>(vis_cap) / static_cast<float>(g_opt.row_count), 0.18f, 0.92f);
            float thumb_h  = std::max(20.0f * scale, track_h * vis_frac);
            float scroll_t = clamp_f(static_cast<float>(g_opt.scroll_top) / static_cast<float>(max_scroll), 0.0f, 1.0f);
            float thumb_y0 = track_y0 + (track_h - thumb_h) * scroll_t;

            dl->AddRectFilled(ImVec2(sb_x, track_y0), ImVec2(sb_x + track_w, track_y1),
                              IM_COL32(150, 138, 128, static_cast<int>(54.0f * body_alpha)), track_w * 0.5f);
            dl->AddRectFilled(ImVec2(sb_x - 0.3f * scale, thumb_y0), ImVec2(sb_x + track_w + 0.3f * scale, thumb_y0 + thumb_h),
                              IM_COL32(226, 178, 152, static_cast<int>(188.0f * body_alpha)),
                              track_w * 0.6f);
        }
    }

    if (show_ctrl_diag) {
        int highlighted_btn = -1;
        int cur_idx = (g_opt.active_row >= 0 && g_opt.active_row < g_opt.row_count) ? g_opt.active_row : -1;
        if (cur_idx >= 0 && g_opt.rows[cur_idx].kind == OPT_KIND_PAD_KEY) {
            uint8_t *pp = pad_bind_ptr_for_id(g_opt.rows[cur_idx].id);
            if (pp && *pp < PAD_BTN_COUNT) {
                highlighted_btn = static_cast<int>(*pp);
            }
        }
        draw_controller_diagram(dl, serif, sans, vp_x, vp_y, vp_w, vp_h, scale, body_alpha, pulse,
                                glow_in, glow_out, diag_is_ps, highlighted_btn);
    }

    {
        int desc_idx = (g_opt.active_row >= 0 && g_opt.active_row < g_opt.row_count)
            ? g_opt.active_row
            : g_opt.sel_row;
        const char *desc = (desc_idx >= 0 && desc_idx < g_opt.row_count) ? g_opt.rows[desc_idx].desc : "";
        if (g_opt.capturing_key) {
            desc = g_opt.capturing_is_pad
                ? "Press any controller button or trigger to bind this action, or press ESC to cancel."
                : "Press any keyboard key or mouse button to bind this action, or press ESC to cancel.";
        }
        if (desc && *desc) {
            float desc_sz = 23.5f * scale;
            float desc_y  = vp_y + vp_h * 0.858f;
            draw_tracked_text_centered(dl, serif, desc_sz, vp_x + vp_w * 0.50f, desc_y, 0.5f * scale,
                                       IM_COL32(204, 196, 186, static_cast<int>(232.0f * ui_fade)),
                                       IM_COL32(0, 0, 0, static_cast<int>(215.0f * ui_fade)),
                                       1.4f * scale, desc);
        }
    }

    {
        float bar_cy     = vp_y + vp_h * 0.942f;
        float right_edge = vp_x + vp_w * 0.952f;
        float gap        = 24.0f * scale;

        if (g_opt.capturing_key) {
            float w_esc = measure_keycap_prompt(sans, serif, scale, "ESC", "Cancel");
            draw_keycap_prompt(dl, sans, serif, right_edge - w_esc, bar_cy, scale, ui_fade, "ESC", "Cancel", nullptr);
        } else {
            int cur_idx = (g_opt.active_row >= 0 && g_opt.active_row < g_opt.row_count) ? g_opt.active_row : g_opt.sel_row;
            OptRowKind rkind = (cur_idx >= 0 && cur_idx < g_opt.row_count) ? g_opt.rows[cur_idx].kind : OPT_KIND_ENUM;
            const char *tab_lbl = g_opt.in_keybinds_screen ? "Scheme" : "Tab";

            float w_tab = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_TABS, tab_lbl);
            float w_esc = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, "Back");
            if (rkind == OPT_KIND_KEY || rkind == OPT_KIND_PAD_KEY) {
                float w_ent = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, "Rebind");
                float w_del = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_RESET, "Default");
                float total = w_ent + gap + w_del + gap + w_tab + gap + w_esc;
                float nx = right_edge - total;
                draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, ui_fade, PROMPT_ROLE_CONFIRM, "Rebind", &nx);
                draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_RESET, "Default", &nx);
                draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_TABS, tab_lbl, &nx);
                draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_CANCEL, "Back", nullptr);
            } else if (rkind == OPT_KIND_SUBMENU || rkind == OPT_KIND_ACTION) {
                float w_sel = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, "Select");
                float total = w_sel + gap + w_tab + gap + w_esc;
                float nx = right_edge - total;
                draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, ui_fade, PROMPT_ROLE_CONFIRM, "Select", &nx);
                draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_TABS, tab_lbl, &nx);
                draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_CANCEL, "Back", nullptr);
            } else {
                float w_adj = measure_arrow_keycap_prompt(sans, serif, scale, "Adjust");
                float total = w_adj + gap + w_tab + gap + w_esc;
                float nx = right_edge - total;
                draw_arrow_keycap_prompt(dl, sans, serif, nx, bar_cy, scale, ui_fade, true, "Adjust", &nx);
                draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_TABS, tab_lbl, &nx);
                draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, ui_fade, PROMPT_ROLE_CANCEL, "Back", nullptr);
            }
        }
    }

    {
        float in_black = 1.0f - ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_opt.open_ms) * 0.001f / 0.26f, 0.0f, 1.0f));
        float out_black = g_opt.closing
            ? ease_in_out_cubic(clamp_f(static_cast<float>(now_ms - g_opt.close_ms) * 0.001f / 0.22f, 0.0f, 1.0f))
            : 0.0f;
        float native_black = 0.0f;
        float native_white = 0.0f;
        uint8_t ftype = MEM8(0x00897E38u);
        float fcurt = MEMF(0x00897E2Cu);
        if (std::isfinite(fcurt)) {
            fcurt = clamp_f(fcurt, 0.0f, 1.0f);
            if (fcurt > 0.004f && ((ftype >= 2u && ftype <= 5u) || (ftype >= 10u && ftype <= 13u))) {
                native_black = fcurt;
            } else if (fcurt > 0.004f && (ftype >= 6u && ftype <= 9u)) {
                native_white = fcurt;
            }
        }
        float total_black = std::max(native_black, std::max(in_black, out_black));
        if (total_black > 0.004f) {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                              IM_COL32(0, 0, 0, static_cast<int>(total_black * 255.0f + 0.5f)));
        } else if (native_white > 0.004f) {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                              IM_COL32(255, 255, 255, static_cast<int>(native_white * 255.0f + 0.5f)));
        }
    }
}

namespace {

static constexpr int kClassicOptMaxRows = 32;
static constexpr int kClassicOptVisRows = 12;

struct ClassicOptState {
    int last_tick_frame = -1000;
    bool page_open = false;
    Uint64 open_ms = 0;

    OptRowDesc rows[kClassicOptMaxRows] = {};
    int row_count = 0;
    int sel = 0;
    int scroll_top = 0;

    NormRect btn_rect = {};
    bool btn_hover = false;

    NormRect row_rects[kClassicOptVisRows] = {};
    NormRect arrow_l_rects[kClassicOptVisRows] = {};
    NormRect arrow_r_rects[kClassicOptVisRows] = {};
    int vis_row_map[kClassicOptVisRows] = {};
    int vis_count = 0;
    int hover_row = -1;
    bool pointer_mode = false;
    float kb_anchor_mx = -1.0f;
    float kb_anchor_my = -1.0f;

    bool prev_tab = false;
    bool prev_up = false;
    bool prev_down = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_confirm = false;
    bool prev_cancel = false;
    bool prev_lmb = false;
    bool prev_rmb = false;
    Uint64 repeat_next_ms = 0;
    Uint64 lr_repeat_next_ms = 0;
};

static ClassicOptState g_copt;

static void build_classic_def_rows(void) {
    int n = 0;
    auto push = [&](OptId id, OptRowKind kind, const char *lbl, const char *desc) {
        if (n < kClassicOptMaxRows) {
            g_copt.rows[n++] = {id, kind, lbl, desc};
        }
    };

    int um = std::clamp(g_sh3_config.dx12_upscaler, 0, 3);
    push(OPT_UI_STYLE,        OPT_KIND_ENUM,   "UI Style",               "Switch between Original 2003 Classic UI and Definitive Edition UI.");
    push(OPT_CAM_MODE,        OPT_KIND_ENUM,   "Camera Mode",            "Choose Original fixed camera angles or Modern Over-the-Shoulder camera.");
    push(OPT_FPS_CAP,         OPT_KIND_ENUM,   "Frame Rate Limit",       "Sets the maximum frame rate target for the game.");
    push(OPT_VSYNC,           OPT_KIND_ENUM,   "VSync",                  "Synchronizes frame presentation with your monitor refresh rate.");
    push(OPT_WIDESCREEN_HOR,  OPT_KIND_ENUM,   "Widescreen (Hor+)",      "Expands the horizontal field of view for widescreen monitors.");
    push(OPT_UI_WIDESCREEN,   OPT_KIND_ENUM,   "Borderless 16:9 Menus",  "Expands menu backdrops edge-to-edge without side black bars.");
    push(OPT_UPSCALER,        OPT_KIND_ENUM,   "Upscaler",               "Selects Off, NVIDIA DLSS, NVIDIA DLAA, or AMD FidelityFX FSR.");
    if (um == UPSCALER_DLSS || um == UPSCALER_FSR) {
        push(OPT_UPSCALE_QUALITY, OPT_KIND_ENUM, "Upscaler Quality",     "Adjusts internal resolution scaling preset for DLSS or FSR.");
    }
    push(OPT_ANTI_ALIASING,   OPT_KIND_ENUM,   "Anti-Aliasing",          "Selects Off, FXAA, 3-pass SMAA, MSAA 2x/4x, DLAA, or FSR Native AA.");
    if (dx_upscaler_fg_any_available()) {
        push(OPT_FRAME_GEN,   OPT_KIND_ENUM,   "Frame Generation",       "Generates intermediate frames via NVIDIA DLSS-G or AMD FSR Frame Gen.");
    }
    if (dx_upscaler_reflex_available()) {
        push(OPT_REFLEX,      OPT_KIND_ENUM,   "NVIDIA Reflex",          "Reduces system render latency on NVIDIA GPUs.");
    }
    if (dx_rt_supported()) {
        push(OPT_RT_SHADOWS,     OPT_KIND_ENUM, "RT Flashlight Shadows", "DXR 1.1 soft ray-traced shadows cast by Heather's flashlight.");
        push(OPT_RT_AO,          OPT_KIND_ENUM, "RT Ambient Occlusion",  "DXR 1.1 ray-traced contact shadows in corners and corridors.");
        push(OPT_RT_REFLECTIONS, OPT_KIND_ENUM, "RT Wet Reflections",    "DXR 1.1 glossy ray-traced reflections on damp floors and puddles.");
        push(OPT_RT_PATHTRACING, OPT_KIND_ENUM, "RT Path Tracing (Exp)", "Experimental multi-bounce DXR 1.1 path-traced indirect lighting.");
    }
    push(OPT_ANISO_16X,       OPT_KIND_ENUM,   "Anisotropic Filtering",  "Sharpens floor and wall textures viewed at oblique angles.");
    push(OPT_POSTPROCESS,     OPT_KIND_ENUM,   "Post-Processing",        "Toggles DirectX 12 adaptive sharpening and subtle color grading.");
    push(OPT_FLASHLIGHT_BOOST, OPT_KIND_SLIDER, "Flashlight Intensity",  "Adjusts the brightness of Heather's pocket flashlight.");
    push(OPT_GAMMA,           OPT_KIND_SLIDER, "Gamma",                  "Adjusts overall display brightness and gamma curve.");
    push(OPT_MASTER_VOL,      OPT_KIND_SLIDER, "Master Volume",          "Adjusts overall master volume for all game audio.");
    push(OPT_AIM_CROSSHAIR,   OPT_KIND_ENUM,   "Aim Crosshair",          "Displays an aiming reticle when using Over-the-Shoulder camera.");
    push(OPT_MOUSE_SENS,      OPT_KIND_SLIDER, "Mouse Sensitivity",      "Adjusts mouse camera look and free-aim sensitivity.");
    push(OPT_PAD_SENS,        OPT_KIND_SLIDER, "Controller Sensitivity", "Adjusts right-stick camera look and aiming sensitivity.");
    push(OPT_INVERT_Y,        OPT_KIND_ENUM,   "Invert Y-Axis",          "Inverts vertical camera look and aiming direction.");
    push(OPT_CLASSIC_BACK,    OPT_KIND_ACTION, "Back to Classic Options", "Return to the Original Silent Hill 3 Options menu.");

    g_copt.row_count = n;
    if (g_copt.sel >= n) g_copt.sel = std::max(0, n - 1);
    if (g_copt.sel < 0) g_copt.sel = 0;
    int max_scroll = std::max(0, n - kClassicOptVisRows);
    if (g_copt.scroll_top > max_scroll) g_copt.scroll_top = max_scroll;
    if (g_copt.scroll_top < 0) g_copt.scroll_top = 0;
}

static void ensure_classic_opt_sel_visible(void) {
    if (g_copt.sel < g_copt.scroll_top) {
        g_copt.scroll_top = g_copt.sel;
    } else if (g_copt.sel >= g_copt.scroll_top + kClassicOptVisRows) {
        g_copt.scroll_top = g_copt.sel - kClassicOptVisRows + 1;
    }
    int max_scroll = std::max(0, g_copt.row_count - kClassicOptVisRows);
    if (g_copt.scroll_top > max_scroll) g_copt.scroll_top = max_scroll;
    if (g_copt.scroll_top < 0) g_copt.scroll_top = 0;
}

}

bool classic_options_overlay_active(void) {
    if (g_sh3_config.modern_mode) return false;
    return (rt_frame - g_copt.last_tick_frame) <= 3;
}

bool classic_definitive_options_active(void) {
    return classic_options_overlay_active() && g_copt.page_open;
}

bool classic_options_tick(void) {
    Uint64 now_ms = SDL_GetTicks();
    flush_pending_render_res_if_ready(now_ms, false);
    bool fresh = (rt_frame - g_copt.last_tick_frame) > 4;
    g_copt.last_tick_frame = rt_frame;

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool has_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);

    bool tab_now = dinput_key_down(SDL_SCANCODE_TAB) || dinput_pad_bind_down(PAD_NORTH);
    uint32_t pad = dinput_pad_menu_mask();
    bool up_now      = dinput_key_down(SDL_SCANCODE_UP)    || dinput_key_down(SDL_SCANCODE_W) || ((pad & 1u) != 0u);
    bool down_now    = dinput_key_down(SDL_SCANCODE_DOWN)  || dinput_key_down(SDL_SCANCODE_S) || ((pad & 2u) != 0u);
    bool left_now    = dinput_key_down(SDL_SCANCODE_LEFT)  || dinput_key_down(SDL_SCANCODE_A) || ((pad & 4u) != 0u);
    bool right_now   = dinput_key_down(SDL_SCANCODE_RIGHT) || dinput_key_down(SDL_SCANCODE_D) || ((pad & 8u) != 0u);
    bool confirm_now = dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_KP_ENTER) ||
                       dinput_key_down(SDL_SCANCODE_SPACE) || ((pad & 16u) != 0u);
    bool cancel_now  = dinput_key_down(SDL_SCANCODE_ESCAPE) || dinput_key_down(SDL_SCANCODE_BACKSPACE) ||
                       dinput_pad_bind_down(PAD_EAST);

    if (fresh) {
        g_copt.page_open = false;
        g_copt.sel = 0;
        g_copt.scroll_top = 0;
        g_copt.hover_row = -1;
        g_copt.btn_hover = false;
        g_copt.pointer_mode = false;
        g_copt.kb_anchor_mx = has_mouse ? mx : -1.0f;
        g_copt.kb_anchor_my = has_mouse ? my : -1.0f;
        g_copt.prev_tab = true;
        g_copt.prev_up = g_copt.prev_down = g_copt.prev_left = g_copt.prev_right = true;
        g_copt.prev_confirm = g_copt.prev_cancel = true;
        g_copt.prev_lmb = has_mouse ? lmb : true;
        g_copt.prev_rmb = has_mouse ? rmb : true;
        return false;
    }

    bool tab_fresh     = tab_now     && !g_copt.prev_tab;
    bool up_fresh      = up_now      && !g_copt.prev_up;
    bool down_fresh    = down_now    && !g_copt.prev_down;
    bool left_fresh    = left_now    && !g_copt.prev_left;
    bool right_fresh   = right_now   && !g_copt.prev_right;
    bool confirm_fresh = confirm_now && !g_copt.prev_confirm;
    bool cancel_fresh  = cancel_now  && !g_copt.prev_cancel;
    bool lmb_click     = has_mouse && lmb && !g_copt.prev_lmb;
    bool rmb_click     = has_mouse && rmb && !g_copt.prev_rmb;

    g_copt.prev_tab     = tab_now;
    g_copt.prev_up      = up_now;
    g_copt.prev_down    = down_now;
    g_copt.prev_left    = left_now;
    g_copt.prev_right   = right_now;
    g_copt.prev_confirm = confirm_now;
    g_copt.prev_cancel  = cancel_now;
    g_copt.prev_lmb     = has_mouse ? lmb : false;
    g_copt.prev_rmb     = has_mouse ? rmb : false;

    if (!g_copt.page_open) {
        g_copt.btn_hover = has_mouse && point_in_rect(mx, my, g_copt.btn_rect);
        bool open_trig = tab_fresh || (lmb_click && g_copt.btn_hover);
        if (open_trig) {
            play_opt_sfx(3u);
            g_copt.page_open = true;
            g_copt.open_ms = now_ms;
            g_copt.sel = 0;
            g_copt.scroll_top = 0;
            g_copt.hover_row = -1;
            g_copt.pointer_mode = false;
            g_copt.kb_anchor_mx = has_mouse ? mx : -1.0f;
            g_copt.kb_anchor_my = has_mouse ? my : -1.0f;
            g_copt.repeat_next_ms = now_ms + 300u;
            g_copt.lr_repeat_next_ms = now_ms + 300u;
            build_classic_def_rows();
            MEM8(0x00BCC17Cu) = 0u;
            return true;
        }
        return false;
    }

    build_classic_def_rows();
    for (uint32_t a = 0x070E641Bu; a <= 0x070E6420u; a++) {
        MEM8(a) = 0u;
    }

    if (ImGui::GetCurrentContext()) {
        float wh = ImGui::GetIO().MouseWheel;
        if (fabsf(wh) > 0.01f) {
            int max_scroll = std::max(0, g_copt.row_count - kClassicOptVisRows);
            g_copt.scroll_top = std::clamp(g_copt.scroll_top + (wh > 0.0f ? -1 : 1), 0, max_scroll);
        }
    }

    bool close_page = (cancel_fresh || tab_fresh || rmb_click) && (now_ms >= g_copt.open_ms + 140u);
    if (close_page) {
        play_opt_sfx(2u);
        flush_pending_render_res_if_ready(now_ms, true);
        sh3_save_config();
        g_copt.page_open = false;
        MEM8(0x00BCC17Cu) = 0u;
        return true;
    }

    int vstep = 0;
    if (up_fresh || down_fresh) {
        vstep = up_fresh ? -1 : 1;
        g_copt.repeat_next_ms = now_ms + 340u;
    } else if ((up_now || down_now) && now_ms >= g_copt.repeat_next_ms) {
        vstep = up_now ? -1 : 1;
        g_copt.repeat_next_ms = now_ms + 135u;
    }
    if (vstep != 0 && g_copt.row_count > 0) {
        g_copt.pointer_mode = false;
        g_copt.kb_anchor_mx = has_mouse ? mx : -1.0f;
        g_copt.kb_anchor_my = has_mouse ? my : -1.0f;
        g_copt.sel = (g_copt.sel + vstep + g_copt.row_count) % g_copt.row_count;
        ensure_classic_opt_sel_visible();
        play_opt_sfx(1u);
    }

    int hstep = 0;
    if (left_fresh || right_fresh) {
        hstep = left_fresh ? -1 : 1;
        g_copt.lr_repeat_next_ms = now_ms + 320u;
    } else if ((left_now || right_now) && now_ms >= g_copt.lr_repeat_next_ms) {
        hstep = left_now ? -1 : 1;
        g_copt.lr_repeat_next_ms = now_ms + 120u;
    }
    if (hstep != 0 && g_copt.sel >= 0 && g_copt.sel < g_copt.row_count) {
        OptId id = g_copt.rows[g_copt.sel].id;
        if (id != OPT_CLASSIC_BACK) {
            step_opt_row(id, hstep);
            if (g_sh3_config.modern_mode) {
                g_copt.page_open = false;
                return true;
            }
            build_classic_def_rows();
            ensure_classic_opt_sel_visible();
        }
    }

    if (confirm_fresh && now_ms >= g_copt.open_ms + 140u && g_copt.sel >= 0 && g_copt.sel < g_copt.row_count) {
        OptId id = g_copt.rows[g_copt.sel].id;
        if (id == OPT_CLASSIC_BACK) {
            play_opt_sfx(2u);
            flush_pending_render_res_if_ready(now_ms, true);
            sh3_save_config();
            g_copt.page_open = false;
            MEM8(0x00BCC17Cu) = 0u;
            return true;
        }
        step_opt_row(id, 1);
        if (g_sh3_config.modern_mode) {
            g_copt.page_open = false;
            return true;
        }
        build_classic_def_rows();
        ensure_classic_opt_sel_visible();
    }

    if (has_mouse) {
        if (g_copt.kb_anchor_mx < 0.0f) {
            g_copt.kb_anchor_mx = mx;
            g_copt.kb_anchor_my = my;
        }
        float dx = mx - g_copt.kb_anchor_mx;
        float dy = my - g_copt.kb_anchor_my;
        if (dx * dx + dy * dy > 0.000018f || lmb_click) {
            g_copt.pointer_mode = true;
            g_copt.kb_anchor_mx = mx;
            g_copt.kb_anchor_my = my;
        }
        if (g_copt.pointer_mode) {
            int hv = -1;
            int hv_vis = -1;
            for (int v = 0; v < g_copt.vis_count; v++) {
                if (point_in_rect(mx, my, g_copt.row_rects[v])) {
                    hv = g_copt.vis_row_map[v];
                    hv_vis = v;
                    break;
                }
            }
            if (hv >= 0 && hv != g_copt.sel) {
                g_copt.sel = hv;
                play_opt_sfx(1u);
            }
            g_copt.hover_row = hv;
            if (lmb_click && hv >= 0 && hv < g_copt.row_count && now_ms >= g_copt.open_ms + 140u) {
                OptId id = g_copt.rows[hv].id;
                if (id == OPT_CLASSIC_BACK) {
                    play_opt_sfx(2u);
                    flush_pending_render_res_if_ready(now_ms, true);
                    sh3_save_config();
                    g_copt.page_open = false;
                    MEM8(0x00BCC17Cu) = 0u;
                    return true;
                }
                int dir = 1;
                if (hv_vis >= 0 && point_in_rect(mx, my, g_copt.arrow_l_rects[hv_vis])) {
                    dir = -1;
                }
                step_opt_row(id, dir);
                if (g_sh3_config.modern_mode) {
                    g_copt.page_open = false;
                    return true;
                }
                build_classic_def_rows();
                ensure_classic_opt_sel_visible();
            }
        }
    }

    return true;
}

void classic_render_options_overlay(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!classic_options_overlay_active()) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    ImFont *serif = d3d12_get_serif_font();
    ImFont *sans = d3d12_get_sans_font();
    if (!serif) serif = ImGui::GetFont();
    if (!sans) sans = serif;
    const float scale = clamp_f(vp_h / 1080.0f, 0.65f, 2.0f);

    if (!g_copt.page_open) {
        const char *lbl = "DEFINITIVE OPTIONS  [TAB]";
        float fsz = 20.0f * scale;
        ImVec2 tsz = serif->CalcTextSizeA(fsz, FLT_MAX, 0.0f, lbl);
        float pad_x = 22.0f * scale;
        float pad_y = 8.0f * scale;
        float bw = tsz.x + pad_x * 2.0f;
        float bh = tsz.y + pad_y * 2.0f;
        float bx = vp_x + (vp_w - bw) * 0.5f;
        float by = vp_y + vp_h * 0.905f - bh * 0.5f;

        g_copt.btn_rect = {
            (bx - vp_x) / vp_w, (by - vp_y) / vp_h,
            (bx + bw - vp_x) / vp_w, (by + bh - vp_y) / vp_h
        };

        ImU32 bg = g_copt.btn_hover ? IM_COL32(62, 22, 16, 228) : IM_COL32(16, 12, 10, 212);
        ImU32 brd = g_copt.btn_hover ? IM_COL32(228, 156, 98, 235) : IM_COL32(148, 104, 72, 165);
        ImU32 txt = g_copt.btn_hover ? IM_COL32(252, 240, 216, 255) : IM_COL32(218, 204, 182, 240);
        dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), bg, 2.0f * scale);
        dl->AddRect(ImVec2(bx, by), ImVec2(bx + bw, by + bh), brd, 2.0f * scale, 0, 1.25f * scale);
        dl->AddText(serif, fsz, ImVec2(bx + pad_x + 1.2f * scale, by + pad_y + 1.2f * scale), IM_COL32(0, 0, 0, 200), lbl);
        dl->AddText(serif, fsz, ImVec2(bx + pad_x, by + pad_y), txt, lbl);
        return;
    }

    build_classic_def_rows();

    dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h), IM_COL32(8, 6, 5, 205));

    float pw = std::min(vp_w * 0.72f, 920.0f * scale);
    float ph = vp_h * 0.80f;
    float px0 = vp_x + (vp_w - pw) * 0.5f;
    float py0 = vp_y + (vp_h - ph) * 0.5f;
    float px1 = px0 + pw;
    float py1 = py0 + ph;

    dl->AddRectFilled(ImVec2(px0, py0), ImVec2(px1, py1), IM_COL32(18, 13, 11, 238), 2.0f * scale);
    dl->AddRect(ImVec2(px0, py0), ImVec2(px1, py1), IM_COL32(142, 92, 62, 180), 2.0f * scale, 0, 1.5f * scale);

    float pad_x = 42.0f * scale;
    const char *title = "DEFINITIVE OPTIONS";
    float title_sz = 32.0f * scale;
    ImVec2 ttl_sz = serif->CalcTextSizeA(title_sz, FLT_MAX, 0.0f, title);
    float ttl_x = px0 + (pw - ttl_sz.x) * 0.5f;
    float ttl_y = py0 + 22.0f * scale;
    dl->AddText(serif, title_sz, ImVec2(ttl_x + 1.5f * scale, ttl_y + 1.5f * scale), IM_COL32(0, 0, 0, 220), title);
    dl->AddText(serif, title_sz, ImVec2(ttl_x, ttl_y), IM_COL32(236, 222, 198, 255), title);

    float rule_y = ttl_y + ttl_sz.y + 12.0f * scale;
    dl->AddLine(ImVec2(px0 + pad_x, rule_y), ImVec2(px1 - pad_x, rule_y), IM_COL32(146, 86, 54, 150), 1.2f * scale);

    float list_y0 = rule_y + 18.0f * scale;
    float footer_h = 84.0f * scale;
    float list_h = (py1 - footer_h) - list_y0;
    float row_h = list_h / static_cast<float>(kClassicOptVisRows);
    float row_fsz = 22.0f * scale;

    int vis_n = std::min(kClassicOptVisRows, g_copt.row_count - g_copt.scroll_top);
    if (vis_n < 0) vis_n = 0;
    g_copt.vis_count = vis_n;

    for (int v = 0; v < vis_n; v++) {
        int idx = g_copt.scroll_top + v;
        g_copt.vis_row_map[v] = idx;
        const OptRowDesc &row = g_copt.rows[idx];
        bool is_sel = (idx == g_copt.sel);

        float ry0 = list_y0 + static_cast<float>(v) * row_h;
        float ry1 = ry0 + row_h - 2.0f * scale;
        float rx0 = px0 + pad_x;
        float rx1 = px1 - pad_x;

        g_copt.row_rects[v] = {
            (rx0 - vp_x) / vp_w, (ry0 - vp_y) / vp_h,
            (rx1 - vp_x) / vp_w, (ry1 - vp_y) / vp_h
        };
        g_copt.arrow_l_rects[v] = {};
        g_copt.arrow_r_rects[v] = {};

        if (is_sel) {
            dl->AddRectFilled(ImVec2(rx0 - 8.0f * scale, ry0), ImVec2(rx1 + 8.0f * scale, ry1),
                              IM_COL32(146, 40, 22, 118), 2.0f * scale);
            dl->AddRectFilled(ImVec2(rx0 - 8.0f * scale, ry0 + 3.0f * scale),
                              ImVec2(rx0 - 4.0f * scale, ry1 - 3.0f * scale),
                              IM_COL32(228, 126, 68, 240));
        }

        ImU32 col_lbl = is_sel ? IM_COL32(252, 242, 224, 255) : IM_COL32(204, 192, 174, 225);
        ImU32 col_val = is_sel ? IM_COL32(255, 224, 168, 255) : IM_COL32(186, 172, 152, 215);
        float ty = ry0 + (row_h - row_fsz) * 0.45f;

        if (row.id == OPT_CLASSIC_BACK) {
            ImVec2 bsz = serif->CalcTextSizeA(row_fsz, FLT_MAX, 0.0f, row.label);
            float bx = rx0 + (rx1 - rx0 - bsz.x) * 0.5f;
            dl->AddText(serif, row_fsz, ImVec2(bx + 1.2f * scale, ty + 1.2f * scale), IM_COL32(0, 0, 0, 200), row.label);
            dl->AddText(serif, row_fsz, ImVec2(bx, ty), col_lbl, row.label);
        } else {
            dl->AddText(serif, row_fsz, ImVec2(rx0 + 6.0f * scale + 1.2f * scale, ty + 1.2f * scale), IM_COL32(0, 0, 0, 200), row.label);
            dl->AddText(serif, row_fsz, ImVec2(rx0 + 6.0f * scale, ty), col_lbl, row.label);

            char vbuf[64] = {};
            format_opt_value(row.id, vbuf, sizeof(vbuf), nullptr);
            char full_v[80] = {};
            snprintf(full_v, sizeof(full_v), "<  %s  >", vbuf);
            ImVec2 vsz = serif->CalcTextSizeA(row_fsz, FLT_MAX, 0.0f, full_v);
            float vx = rx1 - 6.0f * scale - vsz.x;
            dl->AddText(serif, row_fsz, ImVec2(vx + 1.2f * scale, ty + 1.2f * scale), IM_COL32(0, 0, 0, 200), full_v);
            dl->AddText(serif, row_fsz, ImVec2(vx, ty), col_val, full_v);

            float vmid = vx + vsz.x * 0.5f;
            g_copt.arrow_l_rects[v] = {
                (vx - 16.0f * scale - vp_x) / vp_w, (ry0 - vp_y) / vp_h,
                (vmid - vp_x) / vp_w, (ry1 - vp_y) / vp_h
            };
            g_copt.arrow_r_rects[v] = {
                (vmid - vp_x) / vp_w, (ry0 - vp_y) / vp_h,
                (rx1 + 8.0f * scale - vp_x) / vp_w, (ry1 - vp_y) / vp_h
            };
        }
    }

    if (g_copt.scroll_top > 0) {
        const char *up_ind = "...";
        ImVec2 usz = sans->CalcTextSizeA(15.0f * scale, FLT_MAX, 0.0f, up_ind);
        dl->AddText(sans, 15.0f * scale, ImVec2(px0 + (pw - usz.x) * 0.5f, rule_y + 2.0f * scale), IM_COL32(195, 146, 108, 200), up_ind);
    }
    if (g_copt.scroll_top + kClassicOptVisRows < g_copt.row_count) {
        const char *dn_ind = "...";
        ImVec2 dsz = sans->CalcTextSizeA(15.0f * scale, FLT_MAX, 0.0f, dn_ind);
        dl->AddText(sans, 15.0f * scale, ImVec2(px0 + (pw - dsz.x) * 0.5f, py1 - footer_h - 4.0f * scale), IM_COL32(195, 146, 108, 200), dn_ind);
    }

    float frule_y = py1 - footer_h + 10.0f * scale;
    dl->AddLine(ImVec2(px0 + pad_x, frule_y), ImVec2(px1 - pad_x, frule_y), IM_COL32(146, 86, 54, 130), 1.0f * scale);

    if (g_copt.sel >= 0 && g_copt.sel < g_copt.row_count && g_copt.rows[g_copt.sel].desc) {
        const char *desc = g_copt.rows[g_copt.sel].desc;
        float dsz_f = 16.5f * scale;
        ImVec2 dsz = sans->CalcTextSizeA(dsz_f, FLT_MAX, 0.0f, desc);
        float dx = px0 + (pw - dsz.x) * 0.5f;
        dl->AddText(sans, dsz_f, ImVec2(dx, frule_y + 10.0f * scale), IM_COL32(214, 200, 180, 235), desc);
    }

    const char *hint = "[Up/Down] Select    [Left/Right] Change    [Esc / Tab] Back";
    float hsz_f = 14.5f * scale;
    ImVec2 hsz = sans->CalcTextSizeA(hsz_f, FLT_MAX, 0.0f, hint);
    dl->AddText(sans, hsz_f, ImVec2(px0 + (pw - hsz.x) * 0.5f, py1 - 28.0f * scale), IM_COL32(162, 146, 128, 215), hint);
}

namespace {

enum TitleSubMode : int {
    TITLE_SUB_MAIN   = 0,
    TITLE_SUB_ACTION = 1,
    TITLE_SUB_RIDDLE = 2,
};

static constexpr uint32_t TITLE_ID_COMMUNITY = 100u;
static constexpr const char *kSh3DeBuildVersion = "v0.9.261128 Public Beta";
static constexpr const char *kSh3DeDiscordUrl   = "https://discord.gg/M8J6cWfM6p";

struct TitleSnap {
    bool valid = false;
    TitleSubMode mode = TITLE_SUB_MAIN;
    uint32_t item_ids[10] = {};
    char item_labels[10][48] = {};
    int item_count = 0;
    int selected_idx = 0;
    int extreme_lvl = 1;
    int extreme_max = 1;
    bool extreme_unlocked = false;
    char header_title[48] = {};
    char header_sub[96] = {};
};

struct TitleUiState {
    bool active = false;
    bool exiting_fade = false;
    int bg_frame = -1000;
    int menu_frame = -1000;
    TitleSubMode last_mode = TITLE_SUB_MAIN;
    Uint64 open_ms = 0;
    Uint64 sub_change_ms = 0;
    Uint64 last_render_ms = 0;

    bool press_any_pending = true;
    bool skip_next_press_any = false;
    bool reveal_active = false;
    Uint64 reveal_start_ms = 0;
    bool prev_any_down = true;

    bool community_open = false;
    Uint64 community_open_ms = 0;
    float comm_t = 0.0f;
    int community_sel = 0;
    int community_active_idx = 0;
    float community_glow[3] = {};
    float community_url_glow = 0.0f;
    bool community_url_hover = false;
    NormRect community_rects[3] = {};
    NormRect community_url_rect = {};
    char community_status[96] = {};
    Uint64 community_status_ms = 0;

    uint32_t pending_choice = 0u;
    Uint64 choice_fade_ms = 0;

    TitleSnap snap;

    float item_glow[10] = {};
    bool pointer_mode = false;
    float kb_anchor_mx = -1.0f;
    float kb_anchor_my = -1.0f;
    int hover_idx = -1;
    int active_idx = 0;

    bool prev_up = false;
    bool prev_down = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_confirm = false;
    bool prev_cancel = false;
    bool prev_lmb = false;
    bool prev_rmb = false;
    Uint64 repeat_next_ms = 0;
    Uint64 lr_repeat_next_ms = 0;

    NormRect item_rects[10] = {};
    NormRect ext_l_rect = {};
    NormRect ext_r_rect = {};
};

static TitleUiState g_title;

static void title_reset_idle_timer(void) {
    InvGuestGuard guard;
    uint32_t arg = 2u;
    guest_call(0x0060D980u, 1, &arg, 0);
}

static void title_play_sfx(uint32_t sfx_id) {
    InvGuestGuard guard;
    uint32_t a[3] = {sfx_id, 0x3F800000u, 0u};
    guest_call(0x0046CD50u, 3, a, 0);
}

static void title_clear_legacy_mouse_cache(void) {
    for (uint32_t a = 0x070E641Bu; a <= 0x070E6420u; a++) {
        MEM8(a) = 0u;
    }
}

static void title_debounce_inputs(Uint64 now_ms) {
    uint32_t pad = dinput_pad_menu_mask();
    g_title.prev_up      = dinput_key_down(SDL_SCANCODE_UP)    || dinput_key_down(SDL_SCANCODE_W) || ((pad & 1u) != 0u);
    g_title.prev_down    = dinput_key_down(SDL_SCANCODE_DOWN)  || dinput_key_down(SDL_SCANCODE_S) || ((pad & 2u) != 0u);
    g_title.prev_left    = dinput_key_down(SDL_SCANCODE_LEFT)  || dinput_key_down(SDL_SCANCODE_A) || ((pad & 4u) != 0u);
    g_title.prev_right   = dinput_key_down(SDL_SCANCODE_RIGHT) || dinput_key_down(SDL_SCANCODE_D) || ((pad & 8u) != 0u);
    g_title.prev_confirm = true;
    g_title.prev_cancel  = true;
    g_title.prev_lmb     = true;
    g_title.prev_rmb     = true;
    g_title.repeat_next_ms = now_ms + 320u;
    g_title.lr_repeat_next_ms = now_ms + 300u;

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    if (rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb)) {
        g_title.kb_anchor_mx = mx;
        g_title.kb_anchor_my = my;
    } else {
        g_title.kb_anchor_mx = -1.0f;
        g_title.kb_anchor_my = -1.0f;
    }
}

struct TitleInputPoll {
    bool up_trig = false;
    bool down_trig = false;
    bool left_trig = false;
    bool right_trig = false;
    bool confirm_trig = false;
    bool cancel_trig = false;
    bool has_mouse = false;
    float mx = 0.0f, my = 0.0f;
    bool lmb_click = false;
    bool rmb_click = false;
};

static TitleInputPoll title_poll_input(Uint64 now_ms) {
    TitleInputPoll in{};
    if (g_sh3_config.show_overlay) return in;

    uint32_t pad = dinput_pad_menu_mask();
    bool up_now      = dinput_key_down(SDL_SCANCODE_UP)    || dinput_key_down(SDL_SCANCODE_W) || ((pad & 1u) != 0u);
    bool down_now    = dinput_key_down(SDL_SCANCODE_DOWN)  || dinput_key_down(SDL_SCANCODE_S) || ((pad & 2u) != 0u);
    bool left_now    = dinput_key_down(SDL_SCANCODE_LEFT)  || dinput_key_down(SDL_SCANCODE_A) || ((pad & 4u) != 0u);
    bool right_now   = dinput_key_down(SDL_SCANCODE_RIGHT) || dinput_key_down(SDL_SCANCODE_D) || ((pad & 8u) != 0u);
    bool confirm_now = dinput_key_down(SDL_SCANCODE_RETURN)|| dinput_key_down(SDL_SCANCODE_KP_ENTER) ||
                       dinput_key_down(SDL_SCANCODE_SPACE) || ((pad & 16u) != 0u) || dinput_pad_bind_down(PAD_START);
    bool cancel_now  = dinput_key_down(SDL_SCANCODE_ESCAPE)|| dinput_key_down(SDL_SCANCODE_BACKSPACE) || ((pad & 32u) != 0u);

    bool up_fresh = up_now && !g_title.prev_up;
    bool down_fresh = down_now && !g_title.prev_down;
    in.up_trig = up_fresh;
    in.down_trig = down_fresh;
    if ((up_now || down_now) && !(up_fresh || down_fresh) && now_ms >= g_title.repeat_next_ms) {
        in.up_trig = up_now;
        in.down_trig = down_now;
        g_title.repeat_next_ms = now_ms + 135u;
    } else if (up_fresh || down_fresh) {
        g_title.repeat_next_ms = now_ms + 320u;
    }

    bool left_fresh = left_now && !g_title.prev_left;
    bool right_fresh = right_now && !g_title.prev_right;
    in.left_trig = left_fresh;
    in.right_trig = right_fresh;
    if ((left_now || right_now) && !(left_fresh || right_fresh) && now_ms >= g_title.lr_repeat_next_ms) {
        in.left_trig = left_now;
        in.right_trig = right_now;
        g_title.lr_repeat_next_ms = now_ms + 135u;
    } else if (left_fresh || right_fresh) {
        g_title.lr_repeat_next_ms = now_ms + 300u;
    }

    in.confirm_trig = confirm_now && !g_title.prev_confirm;
    in.cancel_trig  = cancel_now  && !g_title.prev_cancel;

    g_title.prev_up      = up_now;
    g_title.prev_down    = down_now;
    g_title.prev_left    = left_now;
    g_title.prev_right   = right_now;
    g_title.prev_confirm = confirm_now;
    g_title.prev_cancel  = cancel_now;

    bool lmb = false, rmb = false;
    in.has_mouse = rt_get_ui_mouse_norm(&in.mx, &in.my, &lmb, &rmb);
    in.lmb_click = in.has_mouse && lmb && !g_title.prev_lmb;
    in.rmb_click = in.has_mouse && rmb && !g_title.prev_rmb;
    g_title.prev_lmb = in.has_mouse ? lmb : false;
    g_title.prev_rmb = in.has_mouse ? rmb : false;

    if (in.has_mouse) {
        if (g_title.kb_anchor_mx < 0.0f) {
            g_title.kb_anchor_mx = in.mx;
            g_title.kb_anchor_my = in.my;
        }
        float dx = in.mx - g_title.kb_anchor_mx;
        float dy = in.my - g_title.kb_anchor_my;
        if (dx * dx + dy * dy > 0.000018f || in.lmb_click) {
            g_title.pointer_mode = true;
            g_title.kb_anchor_mx = in.mx;
            g_title.kb_anchor_my = in.my;
            title_reset_idle_timer();
        }
    }

    if (in.up_trig || in.down_trig || in.left_trig || in.right_trig || in.confirm_trig || in.cancel_trig) {
        g_title.pointer_mode = false;
        if (in.has_mouse) {
            g_title.kb_anchor_mx = in.mx;
            g_title.kb_anchor_my = in.my;
        }
        title_reset_idle_timer();
    }

    return in;
}

static bool title_any_input_down(void) {
    if (!rt_window_focused() || g_sh3_config.show_overlay) return false;
    int nkeys = 0;
    const bool *ks = SDL_GetKeyboardState(&nkeys);
    if (ks) {
        for (int i = 0; i < nkeys; i++) {
            if (!ks[i]) continue;
            if (i >= SDL_SCANCODE_F1 && i <= SDL_SCANCODE_F12) continue;
            if (i == SDL_SCANCODE_CAPSLOCK || i == SDL_SCANCODE_NUMLOCKCLEAR ||
                i == SDL_SCANCODE_SCROLLLOCK || i == SDL_SCANCODE_PRINTSCREEN) continue;
            return true;
        }
    }
    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    if (rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb) && (lmb || rmb)) {
        return true;
    }
    if (dinput_pad_menu_mask() != 0u || dinput_pad_poll_any_pressed() >= 0) {
        return true;
    }
    return false;
}

static bool title_enter_submode(TitleSubMode mode, Uint64 now_ms) {
    bool fresh_screen = !g_title.active || (rt_frame - std::max(g_title.bg_frame, g_title.menu_frame) > 5);
    bool mode_changed = fresh_screen || (g_title.last_mode != mode);
    g_title.active = true;
    g_title.exiting_fade = false;
    g_title.menu_frame = rt_frame;
    if (fresh_screen) {
        g_title.open_ms = now_ms;
        g_title.last_render_ms = now_ms;
        g_title.pointer_mode = false;
        g_title.community_open = false;
        g_title.comm_t = 0.0f;
        g_title.pending_choice = 0u;
        if (mode == TITLE_SUB_MAIN && !g_title.skip_next_press_any) {
            g_title.press_any_pending = true;
            g_title.reveal_active = false;
            g_title.prev_any_down = true;
        } else {
            g_title.press_any_pending = false;
            g_title.reveal_active = false;
        }
        g_title.skip_next_press_any = false;
    }
    if (mode_changed) {
        g_title.last_mode = mode;
        g_title.sub_change_ms = now_ms;
        if (mode != TITLE_SUB_MAIN) {
            g_title.community_open = false;
            g_title.comm_t = 0.0f;
        }
        g_title.hover_idx = -1;
        memset(g_title.item_glow, 0, sizeof(g_title.item_glow));
        title_debounce_inputs(now_ms);
    }
    return mode_changed;
}

}

namespace {

struct BootSplashState {
    bool active = false;
    bool initialized = false;
    int last_tick_frame = -1000;
    int slide = 0;
    Uint64 slide_start_ms = 0u;
    bool fading_out = false;
    Uint64 fadeout_start_ms = 0u;
    bool prev_skip = true;
};

static BootSplashState g_boot;

static uint64_t boot_slide_tex(int slide, uint32_t *out_w, uint32_t *out_h) {
    if (slide == 0) return d3d12_get_boot_konami_tex(out_w, out_h);
    if (slide == 1) return d3d12_get_boot_kcet_tex(out_w, out_h);
    if (slide == 2) return d3d12_get_boot_definitive_tex(out_w, out_h);
    return 0ull;
}

}

bool modern_boot_splash_active(void) {
    if (!g_boot.active) return false;
    if (rt_frame - g_boot.last_tick_frame > 3) {
        g_boot.active = false;
        g_boot.initialized = false;
        return false;
    }
    return true;
}

bool modern_boot_splash_tick(void) {
    uint32_t tw = 0u, th = 0u;
    if (d3d12_get_boot_konami_tex(&tw, &th) == 0ull &&
        d3d12_get_boot_kcet_tex(&tw, &th) == 0ull &&
        d3d12_get_boot_definitive_tex(&tw, &th) == 0ull) {
        g_boot.active = false;
        g_boot.initialized = false;
        return false;
    }

    Uint64 now_ms = SDL_GetTicks();
    bool fresh = !g_boot.initialized || (rt_frame - g_boot.last_tick_frame > 6);
    g_boot.last_tick_frame = rt_frame;
    if (fresh) {
        g_boot.initialized = true;
        g_boot.active = true;
        g_boot.slide = 0;
        while (g_boot.slide < 3 && boot_slide_tex(g_boot.slide, nullptr, nullptr) == 0ull) {
            g_boot.slide++;
        }
        g_boot.slide_start_ms = now_ms;
        g_boot.fading_out = false;
        g_boot.fadeout_start_ms = 0u;
        g_boot.prev_skip = true;
        MEM32(0x00BCBFE0u) = 0u;
        MEM32(0x00BCBFFCu) = 0u;
    }

    uint32_t pad = dinput_pad_menu_mask();
    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);
    bool skip_now = dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_SPACE) ||
                    dinput_key_down(SDL_SCANCODE_ESCAPE) || ((pad & (16u | 32u)) != 0u) ||
                    dinput_pad_bind_down(PAD_START) || lmb;
    bool skip_trig = skip_now && !g_boot.prev_skip;
    g_boot.prev_skip = skip_now;

    const Uint64 fade_in_ms = (g_boot.slide == 2) ? 720u : 600u;
    const Uint64 hold_ms    = (g_boot.slide == 2) ? 2800u : 2300u;
    const Uint64 fade_out_ms = (g_boot.slide == 2) ? 650u : 520u;

    Uint64 elapsed = (now_ms >= g_boot.slide_start_ms) ? (now_ms - g_boot.slide_start_ms) : 0u;
    if (!g_boot.fading_out) {
        if ((skip_trig && elapsed >= 320u) || elapsed >= (fade_in_ms + hold_ms)) {
            g_boot.fading_out = true;
            g_boot.fadeout_start_ms = now_ms;
        }
    } else {
        Uint64 fo = (now_ms >= g_boot.fadeout_start_ms) ? (now_ms - g_boot.fadeout_start_ms) : 0u;
        if (fo >= fade_out_ms) {
            g_boot.slide++;
            while (g_boot.slide < 3 && boot_slide_tex(g_boot.slide, nullptr, nullptr) == 0ull) {
                g_boot.slide++;
            }
            if (g_boot.slide >= 3) {
                g_boot.active = false;
                g_boot.initialized = false;
                MEM32(0x00BCBFE0u) = 0u;
                {
                    InvGuestGuard guard;
                    uint32_t z = 0u;
                    guest_call(0x005D71F0u, 1, &z, 0);
                }
                return true;
            }
            g_boot.slide_start_ms = now_ms;
            g_boot.fading_out = false;
        }
    }

    return true;
}

void modern_render_boot_splash(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_boot_splash_active()) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 64.0f || vp_h < 64.0f) return;

    const ImGuiIO &io = ImGui::GetIO();
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(io.DisplaySize.x, io.DisplaySize.y), IM_COL32(0, 0, 0, 255));

    uint32_t tw = 0u, th = 0u;
    uint64_t tex = boot_slide_tex(g_boot.slide, &tw, &th);
    if (tex == 0ull || tw == 0u || th == 0u) return;

    Uint64 now_ms = SDL_GetTicks();
    const float fade_in_s  = (g_boot.slide == 2) ? 0.72f : 0.60f;
    const float fade_out_s = (g_boot.slide == 2) ? 0.65f : 0.52f;
    float alpha = 1.0f;
    if (g_boot.fading_out) {
        float t = clamp_f(static_cast<float>(now_ms - g_boot.fadeout_start_ms) * 0.001f / fade_out_s, 0.0f, 1.0f);
        alpha = 1.0f - ease_out_cubic(t);
    } else {
        float t = clamp_f(static_cast<float>(now_ms - g_boot.slide_start_ms) * 0.001f / fade_in_s, 0.0f, 1.0f);
        alpha = ease_out_cubic(t);
    }
    if (alpha <= 0.004f) return;

    float src_asp = static_cast<float>(tw) / static_cast<float>(th);
    float dst_asp = vp_w / vp_h;
    float draw_w = vp_w;
    float draw_h = vp_h;
    if (dst_asp > src_asp) {
        draw_h = vp_h;
        draw_w = vp_h * src_asp;
    } else {
        draw_w = vp_w;
        draw_h = vp_w / src_asp;
    }
    float x0 = vp_x + (vp_w - draw_w) * 0.5f;
    float y0 = vp_y + (vp_h - draw_h) * 0.5f;
    int a8 = static_cast<int>(clamp_f(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
    dl->AddImage(static_cast<ImTextureID>(tex),
                 ImVec2(x0, y0), ImVec2(x0 + draw_w, y0 + draw_h),
                 ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                 IM_COL32(255, 255, 255, a8));
}

bool modern_title_active(void) {
    if (!g_sh3_config.modern_mode || !g_title.active) return false;
    if (g_title.exiting_fade) {
        uint32_t st1 = MEM32(0x00BCC660u);
        uint8_t ftype = MEM8(0x00897E38u);
        if (st1 == 1u && ((ftype >= 2u && ftype <= 5u) || (ftype >= 10u && ftype <= 13u))) return true;
        g_title.exiting_fade = false;
        g_title.active = false;
        return false;
    }
    int last = std::max(g_title.bg_frame, g_title.menu_frame);
    if ((rt_frame - last) > 3) {
        g_title.active = false;
        return false;
    }
    return true;
}

void modern_title_mark_bg_frame(void) {
    if (!g_sh3_config.modern_mode) {
        g_title.active = false;
        return;
    }
    Uint64 now_ms = SDL_GetTicks();
    if (!g_title.active || (rt_frame - std::max(g_title.bg_frame, g_title.menu_frame) > 5)) {
        g_title.open_ms = now_ms;
        g_title.last_render_ms = now_ms;
        g_title.community_open = false;
        g_title.comm_t = 0.0f;
        g_title.pending_choice = 0u;
        if (!g_title.skip_next_press_any) {
            g_title.press_any_pending = true;
            g_title.reveal_active = false;
            g_title.prev_any_down = true;
        } else {
            g_title.press_any_pending = false;
            g_title.reveal_active = false;
            g_title.skip_next_press_any = false;
        }
    }
    g_title.active = true;
    g_title.bg_frame = rt_frame;
    if (!g_title.exiting_fade) {
        title_reset_idle_timer();
    }
}

uint32_t modern_title_main_menu_tick(uint32_t is_active) {
    if (is_active == 0u) return 0u;
    apply_saved_native_options_once();
    title_clear_legacy_mouse_cache();
    if (!g_title.exiting_fade) title_reset_idle_timer();

    Uint64 now_ms = SDL_GetTicks();
    bool entered = title_enter_submode(TITLE_SUB_MAIN, now_ms);

    bool has_clear = false;
    bool has_continue = false;
    {
        InvGuestGuard guard;
        has_clear = ((guest_call(0x0060C470u, 0, nullptr, 0) & 0xFFu) != 0u);
        has_continue = (guest_call(0x0058FE70u, 0, nullptr, 0) != 0u);
    }

    TitleSnap &s = g_title.snap;
    s.valid = true;
    s.mode = TITLE_SUB_MAIN;
    s.header_title[0] = '\0';
    s.header_sub[0] = '\0';
    s.extreme_unlocked = false;

    int n = 0;
    auto push = [&](uint32_t id, const char *lbl) {
        s.item_ids[n] = id;
        snprintf(s.item_labels[n], sizeof(s.item_labels[n]), "%s", lbl);
        n++;
    };
    push(3u, "New Game");
    if (has_clear)    push(4u, "Extra New Game");
    if (has_continue) push(1u, "Continue");
    push(5u, "Load");
    push(6u, "Options");
    if (has_clear)    push(7u, "Extra Costume");
    push(TITLE_ID_COMMUNITY, "Community");
    push(9u, "Exit");
    s.item_count = n;

    if (entered) {
        uint8_t cur_id = MEM8(0x00BCBFF8u);
        int matched = 0;
        for (int i = 0; i < n; i++) {
            if (s.item_ids[i] == static_cast<uint32_t>(cur_id)) { matched = i; break; }
        }
        s.selected_idx = matched;
        g_title.active_idx = g_title.pointer_mode ? -1 : matched;
        g_title.item_glow[matched] = g_title.pointer_mode ? 0.0f : 1.0f;
        return 0u;
    }

    if (s.selected_idx < 0 || s.selected_idx >= n) s.selected_idx = 0;

    if (g_title.press_any_pending) {
        bool any_down = title_any_input_down();
        if (!any_down) {
            g_title.prev_any_down = false;
        } else if (!g_title.prev_any_down && now_ms >= g_title.open_ms + 320u) {
            g_title.press_any_pending = false;
            g_title.reveal_active = true;
            g_title.reveal_start_ms = now_ms;
            g_title.sub_change_ms = now_ms;
            g_title.prev_any_down = true;
            title_play_sfx(0x83u);
            title_debounce_inputs(now_ms);
        }
        return 0u;
    }

    if (g_title.reveal_active) {
        Uint64 elapsed = (now_ms >= g_title.reveal_start_ms) ? (now_ms - g_title.reveal_start_ms) : 0u;
        if (elapsed >= 980u) {
            g_title.reveal_active = false;
        } else if (elapsed < 340u) {
            title_debounce_inputs(now_ms);
            return 0u;
        }
    }

    if (g_title.pending_choice != 0u) {
        if (now_ms >= g_title.choice_fade_ms + 230u) {
            uint32_t chosen = g_title.pending_choice;
            g_title.pending_choice = 0u;
            g_title.active = false;
            g_title.exiting_fade = false;
            MEM8(0x00BCBFF8u) = static_cast<uint8_t>(chosen);
            if (chosen == 5u || chosen == 6u || chosen == 7u) {
                g_title.skip_next_press_any = true;
            }
            return chosen;
        }
        return 0u;
    }

    if (g_title.community_open) {
        TitleInputPoll in = title_poll_input(now_ms);
        constexpr int kCommCount = 3;
        if (in.up_trig) {
            g_title.community_sel = (g_title.community_sel - 1 + kCommCount) % kCommCount;
            g_title.community_active_idx = g_title.community_sel;
            title_play_sfx(1u);
        } else if (in.down_trig) {
            g_title.community_sel = (g_title.community_sel + 1) % kCommCount;
            g_title.community_active_idx = g_title.community_sel;
            title_play_sfx(1u);
        }

        bool url_clicked = false;
        bool confirmed = in.confirm_trig;
        bool canceled  = in.cancel_trig || in.rmb_click;

        if (in.has_mouse && g_title.pointer_mode) {
            g_title.community_url_hover = point_in_rect(in.mx, in.my, g_title.community_url_rect);
            if (g_title.community_url_hover && in.lmb_click) {
                url_clicked = true;
            }
            int h = -1;
            for (int i = 0; i < kCommCount; i++) {
                if (point_in_rect(in.mx, in.my, g_title.community_rects[i])) { h = i; break; }
            }
            if (h >= 0) {
                if (h != g_title.community_active_idx) {
                    g_title.community_active_idx = h;
                    g_title.community_sel = h;
                    title_play_sfx(1u);
                }
                if (in.lmb_click) confirmed = true;
            } else {
                g_title.community_active_idx = -1;
            }
        } else if (!g_title.pointer_mode) {
            g_title.community_url_hover = false;
            g_title.community_active_idx = g_title.community_sel;
        }

        if (url_clicked) {
            title_play_sfx(3u);
            if (SDL_OpenURL(kSh3DeDiscordUrl)) {
                snprintf(g_title.community_status, sizeof(g_title.community_status),
                         "Opening Discord invite in your browser...");
            } else {
                snprintf(g_title.community_status, sizeof(g_title.community_status),
                         "Could not open browser - copy %s", kSh3DeDiscordUrl);
            }
            g_title.community_status_ms = now_ms;
            return 0u;
        }

        if (canceled) {
            g_title.community_open = false;
            g_title.sub_change_ms = now_ms;
            title_play_sfx(4u);
            title_debounce_inputs(now_ms);
            return 0u;
        }

        if (confirmed) {
            if (g_title.community_sel == 0) {
                title_play_sfx(3u);
                if (SDL_OpenURL(kSh3DeDiscordUrl)) {
                    snprintf(g_title.community_status, sizeof(g_title.community_status),
                             "Opening Discord invite in your browser...");
                } else {
                    snprintf(g_title.community_status, sizeof(g_title.community_status),
                             "Could not open browser - copy %s", kSh3DeDiscordUrl);
                }
                g_title.community_status_ms = now_ms;
            } else if (g_title.community_sel == 1) {
                title_play_sfx(3u);
                if (SDL_SetClipboardText(kSh3DeDiscordUrl)) {
                    snprintf(g_title.community_status, sizeof(g_title.community_status),
                             "Copied %s to clipboard", kSh3DeDiscordUrl);
                } else {
                    snprintf(g_title.community_status, sizeof(g_title.community_status),
                             "Clipboard unavailable - visit %s", kSh3DeDiscordUrl);
                }
                g_title.community_status_ms = now_ms;
            } else {
                g_title.community_open = false;
                g_title.sub_change_ms = now_ms;
                title_play_sfx(4u);
                title_debounce_inputs(now_ms);
            }
        }
        return 0u;
    }

    TitleInputPoll in = title_poll_input(now_ms);
    if (in.up_trig) {
        s.selected_idx = (s.selected_idx - 1 + n) % n;
        g_title.active_idx = s.selected_idx;
        if (s.item_ids[s.selected_idx] != TITLE_ID_COMMUNITY) {
            MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.item_ids[s.selected_idx]);
        }
        title_play_sfx(1u);
    } else if (in.down_trig) {
        s.selected_idx = (s.selected_idx + 1) % n;
        g_title.active_idx = s.selected_idx;
        if (s.item_ids[s.selected_idx] != TITLE_ID_COMMUNITY) {
            MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.item_ids[s.selected_idx]);
        }
        title_play_sfx(1u);
    }

    bool confirmed = in.confirm_trig;
    if (in.has_mouse && g_title.pointer_mode) {
        int h = -1;
        for (int i = 0; i < n; i++) {
            if (point_in_rect(in.mx, in.my, g_title.item_rects[i])) { h = i; break; }
        }
        g_title.hover_idx = h;
        if (h >= 0) {
            if (h != g_title.active_idx) {
                g_title.active_idx = h;
                s.selected_idx = h;
                if (s.item_ids[h] != TITLE_ID_COMMUNITY) {
                    MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.item_ids[h]);
                }
                title_play_sfx(1u);
            }
            if (in.lmb_click) confirmed = true;
        } else {
            g_title.active_idx = -1;
        }
    } else if (!g_title.pointer_mode) {
        g_title.hover_idx = -1;
        g_title.active_idx = s.selected_idx;
    }

    if (confirmed && s.selected_idx >= 0 && s.selected_idx < n) {
        uint32_t chosen = s.item_ids[s.selected_idx];
        title_reset_idle_timer();
        if (chosen == TITLE_ID_COMMUNITY) {
            g_title.community_open = true;
            g_title.community_open_ms = now_ms;
            g_title.community_sel = 0;
            g_title.community_active_idx = g_title.pointer_mode ? -1 : 0;
            memset(g_title.community_glow, 0, sizeof(g_title.community_glow));
            if (!g_title.pointer_mode) g_title.community_glow[0] = 1.0f;
            g_title.community_url_glow = 0.0f;
            g_title.community_url_hover = false;
            g_title.community_status[0] = '\0';
            title_play_sfx(3u);
            title_debounce_inputs(now_ms);
            return 0u;
        }
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(chosen);
        title_play_sfx(3u);
        if (chosen == 9u) {
            g_title.exiting_fade = true;
            return chosen;
        } else if (chosen == 1u || chosen == 5u || chosen == 6u || chosen == 7u) {
            g_title.pending_choice = chosen;
            g_title.choice_fade_ms = now_ms;
            return 0u;
        }
        return chosen;
    }
    return 0u;
}

uint32_t modern_title_action_level_tick(uint32_t is_active) {
    if (is_active == 0u) return 0u;
    title_clear_legacy_mouse_cache();
    if (!g_title.exiting_fade) title_reset_idle_timer();

    Uint64 now_ms = SDL_GetTicks();
    bool entered = title_enter_submode(TITLE_SUB_ACTION, now_ms);

    bool ext_unlocked = false;
    int ext_max = 1;
    {
        InvGuestGuard guard;
        uint32_t a3 = 3u;
        ext_unlocked = (guest_call(0x0060C340u, 1, &a3, 0) != 0u);
        int cnt_ext = 0;
        for (uint32_t i = 3u; i < 13u; i++) {
            if (guest_call(0x0060C340u, 1, &i, 0) != 0u) cnt_ext++;
        }
        ext_max = std::clamp(cnt_ext, 1, 10);
    }

    TitleSnap &s = g_title.snap;
    s.valid = true;
    s.mode = TITLE_SUB_ACTION;
    snprintf(s.header_title, sizeof(s.header_title), "ACTION LEVEL");
    snprintf(s.header_sub, sizeof(s.header_sub), "Select the combat difficulty level.");
    s.extreme_unlocked = ext_unlocked;
    s.extreme_max = ext_max;

    int n = ext_unlocked ? 4 : 3;
    s.item_count = n;

    if (entered) {
        int cur_sel = std::clamp(static_cast<int>(static_cast<int8_t>(MEM8(0x00BCBFF8u))), 0, n - 1);
        int cur_ext = std::clamp(static_cast<int>(static_cast<int8_t>(MEM8(0x00BCC000u))), 1, ext_max);
        s.selected_idx = cur_sel;
        s.extreme_lvl = cur_ext;
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(cur_sel);
        MEM8(0x00BCC000u) = static_cast<uint8_t>(cur_ext);
        g_title.active_idx = g_title.pointer_mode ? -1 : cur_sel;
        g_title.item_glow[cur_sel] = g_title.pointer_mode ? 0.0f : 1.0f;
    }

    if (s.selected_idx < 0 || s.selected_idx >= n) s.selected_idx = 1;
    s.extreme_lvl = std::clamp(s.extreme_lvl, 1, ext_max);

    s.item_ids[0] = 0u; snprintf(s.item_labels[0], sizeof(s.item_labels[0]), "Easy");
    s.item_ids[1] = 1u; snprintf(s.item_labels[1], sizeof(s.item_labels[1]), "Normal");
    s.item_ids[2] = 2u; snprintf(s.item_labels[2], sizeof(s.item_labels[2]), "Hard");
    if (ext_unlocked) {
        s.item_ids[3] = 3u;
        if (s.extreme_lvl >= 10) snprintf(s.item_labels[3], sizeof(s.item_labels[3]), "Extreme X");
        else                     snprintf(s.item_labels[3], sizeof(s.item_labels[3]), "Extreme %d", s.extreme_lvl);
    }

    if (entered) return 0u;

    TitleInputPoll in = title_poll_input(now_ms);
    if (in.up_trig) {
        s.selected_idx = (s.selected_idx - 1 + n) % n;
        g_title.active_idx = s.selected_idx;
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.selected_idx);
        title_play_sfx(1u);
    } else if (in.down_trig) {
        s.selected_idx = (s.selected_idx + 1) % n;
        g_title.active_idx = s.selected_idx;
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.selected_idx);
        title_play_sfx(1u);
    }

    if (ext_unlocked && s.selected_idx == 3 && ext_max > 1) {
        if (in.left_trig && s.extreme_lvl > 1) {
            s.extreme_lvl--;
            MEM8(0x00BCC000u) = static_cast<uint8_t>(s.extreme_lvl);
            title_play_sfx(1u);
        } else if (in.right_trig && s.extreme_lvl < ext_max) {
            s.extreme_lvl++;
            MEM8(0x00BCC000u) = static_cast<uint8_t>(s.extreme_lvl);
            title_play_sfx(1u);
        }
    }

    bool confirmed = in.confirm_trig;
    bool canceled  = in.cancel_trig || in.rmb_click;

    if (in.has_mouse && g_title.pointer_mode) {
        int h = -1;
        for (int i = 0; i < n; i++) {
            if (point_in_rect(in.mx, in.my, g_title.item_rects[i])) { h = i; break; }
        }
        g_title.hover_idx = h;
        if (h >= 0) {
            if (h != g_title.active_idx) {
                g_title.active_idx = h;
                s.selected_idx = h;
                MEM8(0x00BCBFF8u) = static_cast<uint8_t>(h);
                title_play_sfx(1u);
            }
            if (in.lmb_click) {
                if (h == 3 && ext_unlocked && ext_max > 1 && point_in_rect(in.mx, in.my, g_title.ext_l_rect)) {
                    if (s.extreme_lvl > 1) {
                        s.extreme_lvl--;
                        MEM8(0x00BCC000u) = static_cast<uint8_t>(s.extreme_lvl);
                        title_play_sfx(1u);
                    }
                } else if (h == 3 && ext_unlocked && ext_max > 1 && point_in_rect(in.mx, in.my, g_title.ext_r_rect)) {
                    if (s.extreme_lvl < ext_max) {
                        s.extreme_lvl++;
                        MEM8(0x00BCC000u) = static_cast<uint8_t>(s.extreme_lvl);
                        title_play_sfx(1u);
                    }
                } else {
                    confirmed = true;
                }
            }
        } else {
            g_title.active_idx = -1;
        }
    } else if (!g_title.pointer_mode) {
        g_title.hover_idx = -1;
        g_title.active_idx = s.selected_idx;
    }

    uint32_t action_code = (s.selected_idx == 3 ? static_cast<uint32_t>(s.extreme_lvl - 1) : 0u)
                         + static_cast<uint32_t>(s.selected_idx) + 1u;

    if (confirmed) {
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.selected_idx);
        MEM8(0x00BCC000u) = static_cast<uint8_t>(s.extreme_lvl);
        title_play_sfx(3u);
        title_reset_idle_timer();
        {
            InvGuestGuard guard;
            guest_call(0x0060C360u, 1, &action_code, 0);
        }
        return 1u;
    }
    if (canceled) {
        title_play_sfx(4u);
        title_reset_idle_timer();
        {
            InvGuestGuard guard;
            guest_call(0x0060C360u, 1, &action_code, 0);
        }
        return 2u;
    }
    return 0u;
}

uint32_t modern_title_riddle_level_tick(uint32_t is_active) {
    if (is_active == 0u) return 0u;
    title_clear_legacy_mouse_cache();
    if (!g_title.exiting_fade) title_reset_idle_timer();

    Uint64 now_ms = SDL_GetTicks();
    bool entered = title_enter_submode(TITLE_SUB_RIDDLE, now_ms);

    TitleSnap &s = g_title.snap;
    s.valid = true;
    s.mode = TITLE_SUB_RIDDLE;
    snprintf(s.header_title, sizeof(s.header_title), "RIDDLE LEVEL");
    snprintf(s.header_sub, sizeof(s.header_sub), "Select the puzzle difficulty level.");
    s.extreme_unlocked = false;
    s.item_count = 3;
    s.item_ids[0] = 0u; snprintf(s.item_labels[0], sizeof(s.item_labels[0]), "Easy");
    s.item_ids[1] = 1u; snprintf(s.item_labels[1], sizeof(s.item_labels[1]), "Normal");
    s.item_ids[2] = 2u; snprintf(s.item_labels[2], sizeof(s.item_labels[2]), "Hard");

    if (entered) {
        int cur_sel = std::clamp(static_cast<int>(static_cast<int8_t>(MEM8(0x00BCBFF8u))), 0, 2);
        s.selected_idx = cur_sel;
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(cur_sel);
        g_title.active_idx = g_title.pointer_mode ? -1 : cur_sel;
        g_title.item_glow[cur_sel] = g_title.pointer_mode ? 0.0f : 1.0f;
        return 0u;
    }

    if (s.selected_idx < 0 || s.selected_idx >= 3) s.selected_idx = 1;

    TitleInputPoll in = title_poll_input(now_ms);
    if (in.up_trig) {
        s.selected_idx = (s.selected_idx + 2) % 3;
        g_title.active_idx = s.selected_idx;
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.selected_idx);
        title_play_sfx(1u);
    } else if (in.down_trig) {
        s.selected_idx = (s.selected_idx + 1) % 3;
        g_title.active_idx = s.selected_idx;
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.selected_idx);
        title_play_sfx(1u);
    }

    bool confirmed = in.confirm_trig;
    bool canceled  = in.cancel_trig || in.rmb_click;

    if (in.has_mouse && g_title.pointer_mode) {
        int h = -1;
        for (int i = 0; i < 3; i++) {
            if (point_in_rect(in.mx, in.my, g_title.item_rects[i])) { h = i; break; }
        }
        g_title.hover_idx = h;
        if (h >= 0) {
            if (h != g_title.active_idx) {
                g_title.active_idx = h;
                s.selected_idx = h;
                MEM8(0x00BCBFF8u) = static_cast<uint8_t>(h);
                title_play_sfx(1u);
            }
            if (in.lmb_click) confirmed = true;
        } else {
            g_title.active_idx = -1;
        }
    } else if (!g_title.pointer_mode) {
        g_title.hover_idx = -1;
        g_title.active_idx = s.selected_idx;
    }

    uint32_t riddle_code = static_cast<uint32_t>(s.selected_idx);
    if (confirmed) {
        MEM8(0x00BCBFF8u) = static_cast<uint8_t>(s.selected_idx);
        uint32_t chime_sfx = 0x83u;
        {
            InvGuestGuard guard;
            uint32_t arg_a = 0xAu;
            if (guest_call(0x0060D020u, 1, &arg_a, 0) != 0u) chime_sfx = 0x84u;
        }
        title_play_sfx(chime_sfx);
        title_reset_idle_timer();
        {
            InvGuestGuard guard;
            guest_call(0x0060C3D0u, 1, &riddle_code, 0);
        }
        g_title.exiting_fade = true;
        return 1u;
    }
    if (canceled) {
        title_play_sfx(4u);
        title_reset_idle_timer();
        {
            InvGuestGuard guard;
            guest_call(0x0060C3D0u, 1, &riddle_code, 0);
        }
        return 2u;
    }
    return 0u;
}

void modern_render_title_menu(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_title_active()) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    ImFont *serif = d3d12_get_serif_font();
    ImFont *sans  = d3d12_get_sans_font();
    if (!serif) serif = ImGui::GetFont();
    if (!sans)  sans  = ImGui::GetFont();

    Uint64 now_ms = SDL_GetTicks();
    float dt = (g_title.last_render_ms > 0u && now_ms >= g_title.last_render_ms)
        ? clamp_f(static_cast<float>(now_ms - g_title.last_render_ms) * 0.001f, 0.0005f, 0.05f)
        : (1.0f / 60.0f);
    g_title.last_render_ms = now_ms;

    const float scale = clamp_f(vp_h / 1080.0f, 0.55f, 2.5f);
    const float t_sec = static_cast<float>(now_ms) * 0.001f;
    const float pulse = 0.94f + 0.06f * sinf(t_sec * 2.4f);
    const float glow_in  = 1.0f - expf(-12.5f * dt);
    const float glow_out = 1.0f - expf(-8.5f * dt);

    const float ui_fade = ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_title.open_ms) * 0.001f / 0.50f, 0.0f, 1.0f));
    const float sub_fade = ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_title.sub_change_ms) * 0.001f / 0.24f, 0.0f, 1.0f));
    const TitleSnap &snap = g_title.snap;
    const bool is_main_mode = !snap.valid || (snap.mode == TITLE_SUB_MAIN);
    const bool in_press_any = is_main_mode && g_title.press_any_pending;
    if (is_main_mode && !in_press_any) {
        if (g_title.community_open) {
            g_title.comm_t = clamp_f(g_title.comm_t + dt / 0.28f, 0.0f, 1.0f);
        } else {
            g_title.comm_t = clamp_f(g_title.comm_t - dt / 0.25f, 0.0f, 1.0f);
        }
    } else {
        g_title.comm_t = 0.0f;
    }
    const float comm_blend = ease_in_out_cubic(g_title.comm_t);
    const float comm_vis   = clamp_f((comm_blend - 0.14f) / 0.86f, 0.0f, 1.0f);
    const float main_vis   = 1.0f - clamp_f(comm_blend * 1.45f, 0.0f, 1.0f);
    const bool in_community = is_main_mode && !in_press_any && (g_title.community_open || comm_blend > 0.002f);
    const float rev_sec = g_title.reveal_active
        ? clamp_f(static_cast<float>(now_ms - g_title.reveal_start_ms) * 0.001f, 0.0f, 2.0f)
        : (in_press_any ? 0.0f : 2.0f);
    const float logo_settle = in_press_any ? 0.0f : ease_out_cubic(clamp_f(rev_sec / 0.72f, 0.0f, 1.0f));
    const float menu_alpha = in_press_any ? 0.0f : (ui_fade * (0.15f + 0.85f * sub_fade));

    const ImGuiIO &io = ImGui::GetIO();
    const float disp_w = std::max(io.DisplaySize.x, 1.0f);
    const float disp_h = std::max(io.DisplaySize.y, 1.0f);

    {
        uint32_t bg_w = 0, bg_h = 0;
        uint64_t bg_tex = d3d12_get_title_bg_tex(&bg_w, &bg_h);
        if (bg_tex != 0ull && bg_w > 0u && bg_h > 0u) {
            float src_asp = static_cast<float>(bg_w) / static_cast<float>(bg_h);
            float dst_asp = vp_w / vp_h;
            float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
            if (dst_asp > src_asp) {
                float keep = src_asp / dst_asp;
                v0 = (1.0f - keep) * 0.5f;
                v1 = 1.0f - v0;
            } else if (dst_asp < src_asp) {
                float keep = dst_asp / src_asp;
                u0 = (1.0f - keep) * 0.5f;
                u1 = 1.0f - u0;
            }
            dl->AddImage(static_cast<ImTextureID>(bg_tex),
                         ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                         ImVec2(u0, v0), ImVec2(u1, v1),
                         IM_COL32(255, 255, 255, 255));
        } else {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h), IM_COL32(12, 6, 4, 255));
        }

        ImU32 bot_0 = IM_COL32(4, 2, 2, 0);
        ImU32 bot_1 = IM_COL32(4, 2, 2, 212);
        dl->AddRectFilledMultiColor(ImVec2(vp_x, vp_y + vp_h * 0.83f), ImVec2(vp_x + vp_w, vp_y + vp_h),
                                    bot_0, bot_0, bot_1, bot_1);

        float veil_a = (in_press_any ? (76.0f * ui_fade) : (112.0f * menu_alpha)) * (1.0f - comm_blend);
        if (veil_a > 1.0f) {
            draw_smooth_radial_glow(dl, vp_x + vp_w * 0.50f, vp_y + vp_h * 0.57f,
                                    vp_w * 0.26f, vp_h * 0.28f,
                                    10, 4, 3, static_cast<int>(veil_a));
        }
        if (comm_blend > 0.004f) {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                              IM_COL32(6, 2, 2, static_cast<int>(146.0f * comm_blend * ui_fade)));
            draw_smooth_radial_glow(dl, vp_x + vp_w * 0.50f, vp_y + vp_h * 0.50f,
                                    vp_w * 0.42f, vp_h * 0.40f,
                                    132, 34, 22, static_cast<int>(54.0f * comm_blend * ui_fade));
        }
    }

    {
        uint32_t lw = 0, lh = 0;
        uint64_t ltex = d3d12_get_pause_logo_tex(&lw, &lh);
        if (ltex != 0ull && lw > 0u && lh > 0u) {
            float aspect = static_cast<float>(lw) / static_cast<float>(lh);
            float base_zoom = 1.08f - 0.08f * logo_settle;
            float logo_zoom = base_zoom + (0.80f - base_zoom) * comm_blend;
            float draw_w = vp_w * 0.365f * logo_zoom;
            float draw_h = draw_w / aspect;
            float max_h  = vp_h * 0.172f * logo_zoom;
            if (draw_h > max_h) {
                draw_h = max_h;
                draw_w = draw_h * aspect;
            }
            float float_y = (1.0f - logo_settle) * sinf(t_sec * 1.15f) * (3.2f * scale);
            float lcx = vp_x + vp_w * 0.50f;
            float settled_y = 0.305f + (0.212f - 0.305f) * logo_settle;
            float base_y_frac = settled_y + (0.136f - settled_y) * comm_blend;
            float lcy = vp_y + vp_h * base_y_frac + float_y;
            float lx0 = floorf(lcx - draw_w * 0.5f + 0.5f);
            float ly0 = floorf(lcy - draw_h * 0.5f + 0.5f);
            float lx1 = lx0 + draw_w;
            float ly1 = ly0 + draw_h;

            float aura_a = ui_fade * (36.0f + 26.0f * (1.0f - logo_settle)) * pulse;
            draw_smooth_radial_glow(dl, lcx, lcy, draw_w * 0.72f, draw_h * 1.05f,
                                    178, 52, 28, static_cast<int>(aura_a));

            ImU32 shd_col = IM_COL32(0, 0, 0, static_cast<int>(188.0f * ui_fade));
            float sox = 3.0f * scale;
            float soy = 4.0f * scale;
            dl->AddImage(static_cast<ImTextureID>(ltex),
                         ImVec2(lx0 + sox, ly0 + soy), ImVec2(lx1 + sox, ly1 + soy),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), shd_col);
            dl->AddImage(static_cast<ImTextureID>(ltex),
                         ImVec2(lx0 - sox * 0.5f, ly0 + soy * 0.6f), ImVec2(lx1 - sox * 0.5f, ly1 + soy * 0.6f),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                         IM_COL32(0, 0, 0, static_cast<int>(112.0f * ui_fade)));
            dl->AddImage(static_cast<ImTextureID>(ltex),
                         ImVec2(lx0, ly0), ImVec2(lx1, ly1),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                         IM_COL32(255, 255, 255, static_cast<int>(255.0f * ui_fade)));
        }
    }

    if (is_main_mode && !in_community && (in_press_any || (g_title.reveal_active && rev_sec < 0.78f))) {
        const float cx = vp_x + vp_w * 0.50f;
        const float prompt_cy = vp_y + vp_h * 0.612f;
        const bool is_pad = (rt_get_active_prompt_style() != PROMPT_KEYBOARD);
        const char *enter_txt = is_pad ? "PRESS ANY BUTTON TO ENTER" : "PRESS ANY KEY TO ENTER";

        if (in_press_any) {
            float breath = 0.54f + 0.46f * (0.5f + 0.5f * sinf(t_sec * 2.25f));
            float pa = ui_fade * breath;
            float fsz = 25.0f * scale;
            float track = 4.4f * scale;
            float tw = measure_tracked_text(serif, fsz, track, enter_txt);

            draw_smooth_radial_glow(dl, cx, prompt_cy, tw * 0.72f + 110.0f * scale, 38.0f * scale,
                                    198, 52, 32, static_cast<int>(126.0f * pa));
            draw_smooth_radial_glow(dl, cx, prompt_cy, tw * 0.46f + 46.0f * scale, 16.0f * scale,
                                    250, 146, 86, static_cast<int>(58.0f * pa));

            draw_tracked_text_centered(dl, serif, fsz, cx, prompt_cy - fsz * 0.52f, track,
                                       IM_COL32(246, 238, 226, static_cast<int>(248.0f * pa)),
                                       IM_COL32(0, 0, 0, static_cast<int>(224.0f * ui_fade)),
                                       2.0f * scale, enter_txt);
        } else {
            float et = clamp_f(rev_sec / 0.46f, 0.0f, 1.0f);
            float ease_e = ease_out_cubic(et);
            float text_a = (1.0f - et) * (1.0f - et) * ui_fade;

            float flare_t = clamp_f(rev_sec / 0.72f, 0.0f, 1.0f);
            float flare_env = (flare_t < 0.22f)
                ? (flare_t / 0.22f)
                : ((1.0f - (flare_t - 0.22f) / 0.78f) * (1.0f - (flare_t - 0.22f) / 0.78f));
            float flare_w = (190.0f + 520.0f * ease_out_cubic(flare_t)) * scale;
            float flare_h = (22.0f + 38.0f * (1.0f - flare_t * 0.55f)) * scale;
            draw_smooth_radial_glow(dl, cx, prompt_cy, flare_w, flare_h * 1.45f,
                                    214, 56, 34, static_cast<int>(215.0f * flare_env));
            draw_smooth_radial_glow(dl, cx, prompt_cy, flare_w * 0.68f, flare_h * 0.52f,
                                    255, 224, 188, static_cast<int>(165.0f * flare_env));

            if (text_a > 0.008f) {
                float fsz = (25.0f + 3.2f * ease_e) * scale;
                float track = (4.4f + 13.5f * ease_e) * scale;
                float lift = -8.0f * ease_e * scale;
                draw_tracked_text_centered(dl, serif, fsz, cx, prompt_cy - fsz * 0.52f + lift, track,
                                           IM_COL32(255, 246, 232, static_cast<int>(255.0f * text_a)),
                                           IM_COL32(0, 0, 0, static_cast<int>(210.0f * text_a)),
                                           2.0f * scale, enter_txt);
            }
        }
    }

    if (is_main_mode && !in_press_any && comm_vis > 0.005f) {
        const float cx = vp_x + vp_w * 0.50f;
        const float ca = ui_fade * comm_vis;
        const float slide_y = (1.0f - comm_vis) * 16.0f * scale;
        ImU32 shd_hi = IM_COL32(0, 0, 0, static_cast<int>(224.0f * ca));
        ImU32 shd_md = IM_COL32(0, 0, 0, static_cast<int>(200.0f * ca));
        ImU32 col_lbl = IM_COL32(224, 172, 138, static_cast<int>(206.0f * ca));
        ImU32 col_body = IM_COL32(228, 218, 206, static_cast<int>(228.0f * ca));
        ImU32 col_soft = IM_COL32(194, 182, 170, static_cast<int>(202.0f * ca));

        float hdr_y = vp_y + vp_h * 0.246f + slide_y;
        draw_smooth_radial_glow(dl, cx, hdr_y + 14.0f * scale, 195.0f * scale, 26.0f * scale,
                                196, 52, 32, static_cast<int>(92.0f * ca * pulse));
        draw_tracked_text_centered(dl, serif, 26.0f * scale, cx, hdr_y, 5.2f * scale,
                                   IM_COL32(246, 216, 184, static_cast<int>(245.0f * ca)),
                                   shd_hi, 1.8f * scale, "COMMUNITY");

        draw_tracked_text_centered(dl, serif, 19.5f * scale, cx, vp_y + vp_h * 0.292f + slide_y, 0.5f * scale,
                                   col_soft, shd_md, 1.4f * scale,
                                   "Join the Silent Hill 3: Definitive Edition community for updates, bug reports, and discussion.");

        draw_tracked_text_centered(dl, sans, 13.0f * scale, cx, vp_y + vp_h * 0.346f + slide_y, 2.8f * scale,
                                   col_lbl, shd_md, 1.1f * scale, "CREATOR & DEVELOPER");
        float creator_y = vp_y + vp_h * 0.370f + slide_y;
        draw_smooth_radial_glow(dl, cx, creator_y + 15.0f * scale, 185.0f * scale, 24.0f * scale,
                                182, 48, 30, static_cast<int>(64.0f * ca));
        draw_tracked_text_centered(dl, serif, 30.0f * scale, cx, creator_y, 1.4f * scale,
                                   IM_COL32(252, 244, 234, static_cast<int>(250.0f * ca)),
                                   shd_hi, 1.8f * scale, "heather.masonn");
        draw_tracked_text_centered(dl, serif, 18.0f * scale, cx, vp_y + vp_h * 0.412f + slide_y, 0.7f * scale,
                                   col_soft, shd_md, 1.3f * scale, "Also known as  detachedstar  /  nyeowie");

        draw_tracked_text_centered(dl, sans, 13.0f * scale, cx, vp_y + vp_h * 0.462f + slide_y, 2.8f * scale,
                                   col_lbl, shd_md, 1.1f * scale, "CURRENT BUILD");
        char build_desc[128];
        snprintf(build_desc, sizeof(build_desc),
                 "Silent Hill 3: Definitive Edition  -  %s  (DirectX 12)", kSh3DeBuildVersion);
        draw_tracked_text_centered(dl, serif, 19.5f * scale, cx, vp_y + vp_h * 0.486f + slide_y, 0.6f * scale,
                                   col_body, shd_md, 1.4f * scale, build_desc);

        draw_tracked_text_centered(dl, sans, 13.0f * scale, cx, vp_y + vp_h * 0.538f + slide_y, 2.8f * scale,
                                   col_lbl, shd_md, 1.1f * scale, "OFFICIAL DISCORD SERVER");
        {
            float utarget = (g_title.community_open && g_title.community_url_hover) ? 1.0f : 0.0f;
            float urate = (utarget > g_title.community_url_glow) ? glow_in : glow_out;
            g_title.community_url_glow += (utarget - g_title.community_url_glow) * urate;
            float ug = clamp_f(g_title.community_url_glow, 0.0f, 1.0f);

            float url_sz = 23.0f * scale;
            float url_y = vp_y + vp_h * 0.562f + slide_y;
            ImVec2 usz = sans->CalcTextSizeA(url_sz, FLT_MAX, 0.0f, kSh3DeDiscordUrl);
            float url_cy = url_y + usz.y * 0.5f;
            float uhw = usz.x * 0.5f + 26.0f * scale;
            g_title.community_url_rect = {
                (cx - uhw) / disp_w, (url_cy - 20.0f * scale) / disp_h,
                (cx + uhw) / disp_w, (url_cy + 20.0f * scale) / disp_h,
            };

            draw_smooth_radial_glow(dl, cx, url_cy, usz.x * 0.66f + 74.0f * scale, 26.0f * scale,
                                    206, 54, 34, static_cast<int>((58.0f + 110.0f * ug) * ca * pulse));
            if (ug > 0.02f) {
                draw_smooth_radial_glow(dl, cx, url_cy, usz.x * 0.44f + 36.0f * scale, 14.0f * scale,
                                        252, 168, 108, static_cast<int>(82.0f * ca * ug));
            }
            ImU32 url_col = IM_COL32(252, static_cast<int>(232.0f + 20.0f * ug),
                                     static_cast<int>(204.0f + 36.0f * ug),
                                     static_cast<int>((232.0f + 23.0f * ug) * ca));
            dl->AddText(sans, url_sz, ImVec2(cx - usz.x * 0.5f + 1.5f * scale, url_y + 1.6f * scale), shd_hi, kSh3DeDiscordUrl);
            dl->AddText(sans, url_sz, ImVec2(cx - usz.x * 0.5f,                url_y),                url_col, kSh3DeDiscordUrl);
        }

        static const char *kCommActions[3] = {
            "Open Discord Invite",
            "Copy Discord Link",
            "Back",
        };
        const float citem_sz = 32.0f * scale;
        const float citem_track = 1.0f * scale;
        const float citem_step = vp_h * 0.056f;
        const float cfirst_cy = vp_y + vp_h * 0.658f + slide_y;

        for (int i = 0; i < 3; i++) {
            bool is_act = g_title.community_open && (i == g_title.community_active_idx);
            float target = is_act ? 1.0f : 0.0f;
            float rate = (target > g_title.community_glow[i]) ? glow_in : glow_out;
            g_title.community_glow[i] += (target - g_title.community_glow[i]) * rate;
            if (g_title.community_glow[i] < 0.003f && target == 0.0f) g_title.community_glow[i] = 0.0f;
            float g = clamp_f(g_title.community_glow[i], 0.0f, 1.0f);

            const char *lbl = kCommActions[i];
            float tw = measure_tracked_text(serif, citem_sz, citem_track, lbl);
            float cy = cfirst_cy + static_cast<float>(i) * citem_step;
            float hit_hw = std::max(tw * 0.5f + 44.0f * scale, 136.0f * scale);
            g_title.community_rects[i] = {
                (cx - hit_hw) / disp_w, (cy - citem_step * 0.46f) / disp_h,
                (cx + hit_hw) / disp_w, (cy + citem_step * 0.46f) / disp_h,
            };

            if (g > 0.005f) {
                float gw = std::max(tw * 0.64f + 86.0f * scale, 165.0f * scale);
                float gh = 34.0f * scale;
                draw_smooth_radial_glow(dl, cx, cy, gw, gh,
                                        206, 52, 32, static_cast<int>(184.0f * ca * g * pulse));
                draw_smooth_radial_glow(dl, cx, cy, gw * 0.64f, gh * 0.54f,
                                        250, 128, 72, static_cast<int>(94.0f * ca * g * pulse));
            }

            int tr = static_cast<int>(190.0f + (255.0f - 190.0f) * g);
            int tg = static_cast<int>(180.0f + (250.0f - 180.0f) * g);
            int tb = static_cast<int>(170.0f + (244.0f - 170.0f) * g);
            int ta = static_cast<int>((198.0f + (255.0f - 198.0f) * g) * ca);
            draw_tracked_text_centered(dl, serif, citem_sz, cx, cy - citem_sz * 0.52f, citem_track,
                                       IM_COL32(tr, tg, tb, ta),
                                       IM_COL32(0, 0, 0, static_cast<int>((208.0f + 38.0f * g) * ca)),
                                       1.9f * scale, lbl);
        }

        if (g_title.community_status[0] && now_ms >= g_title.community_status_ms) {
            float age = static_cast<float>(now_ms - g_title.community_status_ms) * 0.001f;
            if (age < 3.6f) {
                float sa = (age < 0.16f) ? (age / 0.16f) : ((age > 2.7f) ? clamp_f(1.0f - (age - 2.7f) / 0.9f, 0.0f, 1.0f) : 1.0f);
                sa *= ca;
                float sy = vp_y + vp_h * 0.830f;
                ImVec2 ssz = sans->CalcTextSizeA(16.0f * scale, FLT_MAX, 0.0f, g_title.community_status);
                draw_smooth_radial_glow(dl, cx, sy + ssz.y * 0.5f, ssz.x * 0.62f + 54.0f * scale, 18.0f * scale,
                                        196, 56, 36, static_cast<int>(76.0f * sa));
                dl->AddText(sans, 16.0f * scale,
                            ImVec2(cx - ssz.x * 0.5f + 1.2f * scale, sy + 1.4f * scale),
                            IM_COL32(0, 0, 0, static_cast<int>(210.0f * sa)), g_title.community_status);
                dl->AddText(sans, 16.0f * scale,
                            ImVec2(cx - ssz.x * 0.5f, sy),
                            IM_COL32(248, 224, 198, static_cast<int>(240.0f * sa)), g_title.community_status);
            }
        }
    }

    const float stack_alpha = menu_alpha * (is_main_mode ? main_vis : 1.0f);
    if (!in_press_any && snap.valid && snap.item_count > 0 && stack_alpha > 0.005f) {
        const float cx = vp_x + vp_w * 0.50f;
        const bool is_sub = (snap.mode != TITLE_SUB_MAIN);
        const float sub_dy = is_sub ? ((1.0f - sub_fade) * 10.0f * scale) : (comm_blend * 10.0f * scale);

        if (is_sub && snap.header_title[0]) {
            float hdr_sz = 23.0f * scale;
            draw_tracked_text_centered(dl, serif, hdr_sz, cx, vp_y + vp_h * 0.365f + sub_dy, 4.2f * scale,
                                       IM_COL32(236, 194, 158, static_cast<int>(232.0f * stack_alpha)),
                                       IM_COL32(0, 0, 0, static_cast<int>(215.0f * stack_alpha)),
                                       1.6f * scale, snap.header_title);
            if (snap.header_sub[0]) {
                draw_tracked_text_centered(dl, serif, 20.0f * scale, cx, vp_y + vp_h * 0.405f + sub_dy, 0.6f * scale,
                                           IM_COL32(196, 184, 172, static_cast<int>(195.0f * stack_alpha)),
                                           IM_COL32(0, 0, 0, static_cast<int>(200.0f * stack_alpha)),
                                           1.3f * scale, snap.header_sub);
            }
        }

        const float item_sz = (is_sub || snap.item_count <= 6) ? (38.0f * scale) : (34.0f * scale);
        const float item_track = 1.0f * scale;
        const float item_step = is_sub
            ? (vp_h * 0.068f)
            : ((snap.item_count >= 7) ? (vp_h * 0.055f) : ((snap.item_count == 6) ? (vp_h * 0.061f) : (vp_h * 0.068f)));
        const float first_cy = is_sub
            ? (vp_y + vp_h * 0.495f + sub_dy)
            : ((snap.item_count >= 7) ? (vp_y + vp_h * 0.398f + sub_dy) : ((snap.item_count == 6) ? (vp_y + vp_h * 0.415f + sub_dy) : (vp_y + vp_h * 0.438f + sub_dy)));

        g_title.ext_l_rect = {0, 0, 0, 0};
        g_title.ext_r_rect = {0, 0, 0, 0};

        for (int i = 0; i < snap.item_count && i < 10; i++) {
            float item_reveal = 1.0f;
            float item_dy = 0.0f;
            if (!is_sub && g_title.reveal_active) {
                float delay = 0.22f + static_cast<float>(i) * 0.065f;
                float u = clamp_f((rev_sec - delay) / 0.34f, 0.0f, 1.0f);
                item_reveal = ease_out_cubic(u);
                item_dy = (1.0f - item_reveal) * 14.0f * scale;
            }
            float ia = stack_alpha * item_reveal;
            if (ia <= 0.005f) continue;

            bool is_act = (i == g_title.active_idx);
            float target = is_act ? 1.0f : 0.0f;
            float rate = (target > g_title.item_glow[i]) ? glow_in : glow_out;
            g_title.item_glow[i] += (target - g_title.item_glow[i]) * rate;
            if (g_title.item_glow[i] < 0.003f && target == 0.0f) g_title.item_glow[i] = 0.0f;
            float g = clamp_f(g_title.item_glow[i], 0.0f, 1.0f);

            const char *lbl = snap.item_labels[i];
            float tw = measure_tracked_text(serif, item_sz, item_track, lbl);
            float cy = first_cy + static_cast<float>(i) * item_step + item_dy;
            float hit_hw = std::max(tw * 0.5f + 46.0f * scale, 128.0f * scale);
            g_title.item_rects[i] = {
                (cx - hit_hw) / disp_w, (cy - item_step * 0.46f) / disp_h,
                (cx + hit_hw) / disp_w, (cy + item_step * 0.46f) / disp_h,
            };

            if (g > 0.005f) {
                float gw = std::max(tw * 0.64f + 92.0f * scale, 165.0f * scale);
                float gh = 38.0f * scale;
                draw_smooth_radial_glow(dl, cx, cy, gw, gh,
                                        206, 52, 32, static_cast<int>(184.0f * ia * g * pulse));
                draw_smooth_radial_glow(dl, cx, cy, gw * 0.64f, gh * 0.56f,
                                        250, 128, 72, static_cast<int>(94.0f * ia * g * pulse));
            }

            int tr = static_cast<int>(186.0f + (255.0f - 186.0f) * g);
            int tg = static_cast<int>(177.0f + (250.0f - 177.0f) * g);
            int tb = static_cast<int>(166.0f + (244.0f - 166.0f) * g);
            int ta = static_cast<int>((196.0f + (255.0f - 196.0f) * g) * ia);
            ImU32 col = IM_COL32(tr, tg, tb, ta);
            ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((208.0f + 38.0f * g) * ia));

            draw_tracked_text_centered(dl, serif, item_sz, cx, cy - item_sz * 0.52f, item_track,
                                       col, shd, 2.0f * scale, lbl);

            if (snap.mode == TITLE_SUB_ACTION && i == 3 && snap.extreme_unlocked && snap.extreme_max > 1 && g > 0.04f) {
                ImU32 arr_c = IM_COL32(246, 232, 218, static_cast<int>(232.0f * ia * g));
                float chev_w = 5.6f * scale;
                float chev_h = 6.2f * scale;
                float thick  = std::max(1.4f, 1.7f * scale);
                float lx = cx - tw * 0.5f - 24.0f * scale;
                float rx = cx + tw * 0.5f + 24.0f * scale;
                if (snap.extreme_lvl > 1) {
                    dl->AddLine(ImVec2(lx + chev_w, cy - chev_h), ImVec2(lx, cy), arr_c, thick);
                    dl->AddLine(ImVec2(lx, cy), ImVec2(lx + chev_w, cy + chev_h), arr_c, thick);
                    g_title.ext_l_rect = {
                        (lx - 18.0f * scale) / disp_w, (cy - item_step * 0.44f) / disp_h,
                        (lx + 18.0f * scale) / disp_w, (cy + item_step * 0.44f) / disp_h,
                    };
                }
                if (snap.extreme_lvl < snap.extreme_max) {
                    dl->AddLine(ImVec2(rx - chev_w, cy - chev_h), ImVec2(rx, cy), arr_c, thick);
                    dl->AddLine(ImVec2(rx, cy), ImVec2(rx - chev_w, cy + chev_h), arr_c, thick);
                    g_title.ext_r_rect = {
                        (rx - 18.0f * scale) / disp_w, (cy - item_step * 0.44f) / disp_h,
                        (rx + 18.0f * scale) / disp_w, (cy + item_step * 0.44f) / disp_h,
                    };
                }
            }
        }
    }

    float prompt_bar_alpha = in_press_any
        ? 0.0f
        : (g_title.reveal_active ? ui_fade * ease_out_cubic(clamp_f((rev_sec - 0.38f) / 0.38f, 0.0f, 1.0f)) : ui_fade);
    if (prompt_bar_alpha > 0.01f) {
        float bar_cy = vp_y + vp_h * 0.944f;
        float gap = 30.0f * scale;
        const bool is_sub = in_community || (snap.valid && (snap.mode != TITLE_SUB_MAIN));
        const bool show_ext_lr = !in_community && snap.valid && snap.mode == TITLE_SUB_ACTION &&
                                 snap.extreme_unlocked && snap.extreme_max > 1 && snap.selected_idx == 3;

        float w_nav = measure_arrow_keycap_prompt(sans, serif, scale, "Navigate");
        float w_sel = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, "Select");
        float w_bak = is_sub ? measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, "Back") : 0.0f;
        float w_lvl = show_ext_lr ? measure_arrow_keycap_prompt(sans, serif, scale, "Level") : 0.0f;

        float total = w_nav + gap + w_sel;
        if (is_sub) total += w_bak + gap;
        if (show_ext_lr) total += w_lvl + gap;

        float nx = vp_x + (vp_w - total) * 0.5f;
        if (is_sub) {
            draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, prompt_bar_alpha, PROMPT_ROLE_CANCEL, "Back", &nx);
            nx += gap;
        }
        draw_arrow_keycap_prompt(dl, sans, serif, nx, bar_cy, scale, prompt_bar_alpha, false, "Navigate", &nx);
        nx += gap;
        if (show_ext_lr) {
            draw_arrow_keycap_prompt(dl, sans, serif, nx, bar_cy, scale, prompt_bar_alpha, true, "Level", &nx);
            nx += gap;
        }
        draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, prompt_bar_alpha, PROMPT_ROLE_CONFIRM, "Select", nullptr);
    }

    if (ui_fade > 0.01f) {
        char kBuildLine[128];
        snprintf(kBuildLine, sizeof(kBuildLine),
                 "Silent Hill 3: Definitive Edition  |  %s  (DX12)", kSh3DeBuildVersion);
        static const char *kCreditLine = "Made by heather.masonn  (detachedstar / nyeowie)";
        static const char *kCopyLine   = "\xC2\xA9 1999-2003, 2026 Konami Computer Entertainment Tokyo";
        const float rx = vp_x + vp_w * 0.968f;
        const float sz_ver = 14.0f * scale;
        const float sz_crd = 16.0f * scale;
        const float sz_cpy = 13.5f * scale;
        ImVec2 vsz = sans->CalcTextSizeA(sz_ver, FLT_MAX, 0.0f, kBuildLine);
        ImVec2 csz = serif->CalcTextSizeA(sz_crd, FLT_MAX, 0.0f, kCreditLine);
        ImVec2 ksz = serif->CalcTextSizeA(sz_cpy, FLT_MAX, 0.0f, kCopyLine);
        const float y_cpy = vp_y + vp_h * 0.962f - ksz.y;
        const float y_crd = y_cpy - csz.y - 3.5f * scale;
        const float y_ver = y_crd - vsz.y - 3.0f * scale;

        ImU32 shd_v = IM_COL32(0, 0, 0, static_cast<int>(210.0f * ui_fade));
        ImU32 col_v = IM_COL32(224, 212, 196, static_cast<int>(196.0f * ui_fade));
        ImU32 col_c = IM_COL32(232, 202, 178, static_cast<int>(190.0f * ui_fade));
        ImU32 col_k = IM_COL32(198, 186, 174, static_cast<int>(164.0f * ui_fade));

        dl->AddText(sans,  sz_ver, ImVec2(rx - vsz.x + 1.2f * scale, y_ver + 1.4f * scale), shd_v, kBuildLine);
        dl->AddText(sans,  sz_ver, ImVec2(rx - vsz.x,                y_ver),                col_v, kBuildLine);
        dl->AddText(serif, sz_crd, ImVec2(rx - csz.x + 1.2f * scale, y_crd + 1.4f * scale), shd_v, kCreditLine);
        dl->AddText(serif, sz_crd, ImVec2(rx - csz.x,                y_crd),                col_c, kCreditLine);
        dl->AddText(serif, sz_cpy, ImVec2(rx - ksz.x + 1.1f * scale, y_cpy + 1.3f * scale), shd_v, kCopyLine);
        dl->AddText(serif, sz_cpy, ImVec2(rx - ksz.x,                y_cpy),                col_k, kCopyLine);
    }

    {
        float in_black = 1.0f - ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_title.open_ms) * 0.001f / 0.30f, 0.0f, 1.0f));
        float out_black = (g_title.pending_choice != 0u)
            ? ease_in_out_cubic(clamp_f(static_cast<float>(now_ms - g_title.choice_fade_ms) * 0.001f / 0.23f, 0.0f, 1.0f))
            : 0.0f;
        float native_black = 0.0f;
        float native_white = 0.0f;
        uint8_t ftype = MEM8(0x00897E38u);
        float fcurt = MEMF(0x00897E2Cu);
        if (std::isfinite(fcurt)) {
            fcurt = clamp_f(fcurt, 0.0f, 1.0f);
            if (fcurt > 0.004f && (ftype == 2u || ftype == 3u || ftype == 4u || ftype == 5u ||
                                   ftype == 10u || ftype == 11u || ftype == 12u || ftype == 13u)) {
                native_black = fcurt;
            } else if (fcurt > 0.004f && (ftype == 6u || ftype == 7u || ftype == 8u || ftype == 9u)) {
                native_white = fcurt;
            }
        }
        float total_black = std::max(native_black, std::max(in_black, out_black));
        if (total_black > 0.004f) {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                              IM_COL32(0, 0, 0, static_cast<int>(total_black * 255.0f + 0.5f)));
        } else if (native_white > 0.004f) {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                              IM_COL32(255, 255, 255, static_cast<int>(native_white * 255.0f + 0.5f)));
        }
    }
}

namespace {

static constexpr int kSlMaxSlots     = 40;
static constexpr int kSlVisibleRows  = 7;

enum SlSlotKind : int {
    SL_SLOT_EMPTY   = 0,
    SL_SLOT_VALID   = 1,
    SL_SLOT_DAMAGED = 2,
};

struct SlSlotInfo {
    SlSlotKind kind = SL_SLOT_EMPTY;
    uint16_t raw_code = 0;
    uint32_t raw_playtime = 0;
    uint8_t raw_action = 0;
    uint8_t raw_riddle = 0;
    uint32_t raw_saves = 0;
    uint32_t raw_tbl = 0;
    bool cached = false;

    char location[96] = "Empty";
    char playtime[32] = "";
    char diff_str[64] = "";
    uint32_t saves = 0;
};

struct SaveLoadUiState {
    bool active = false;
    int last_draw_frame = -1000;
    int last_list_frame = -1000;
    int last_confirm_frame = -1000;
    int last_status_wait_frame = -1000;
    Uint64 open_ms = 0;
    Uint64 last_render_ms = 0;
    Uint64 modal_open_ms = 0;
    bool closing = false;
    Uint64 close_ms = 0;
    uint32_t pending_cancel_ret = 0u;

    bool save_mode = false;
    bool load_mode = false;
    bool delete_allowed = false;
    bool show_list = false;
    bool list_focused = false;
    bool show_detail = false;
    bool show_yesno = false;
    bool show_status = false;
    bool slots_scanned = false;

    int cur_slot = 1;
    int scroll_top = 1;
    float scroll_vis = 1.0f;
    float row_glow[kSlVisibleRows] = {};
    float yn_glow[2] = {};
    float modal_fade = 0.0f;
    float status_fade = 0.0f;

    int yn_choice = 0;
    int yn_hover = -1;

    SlSlotInfo slots[kSlMaxSlots];

    char confirm_lines[3][160] = {};
    int confirm_line_count = 0;
    char yes_label[32] = "Yes";
    char no_label[32] = "No";

    char status_lines[4][160] = {};
    int status_line_count = 0;

    bool pointer_mode = false;
    float kb_anchor_mx = -1.0f;
    float kb_anchor_my = -1.0f;
    int hover_vis_row = -1;
    bool sb_dragging = false;
    float pending_wheel = 0.0f;

    bool prev_up = false;
    bool prev_down = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_pgup = false;
    bool prev_pgdn = false;
    bool prev_confirm = false;
    bool prev_delete = false;
    bool prev_cancel = false;
    bool prev_lmb = false;
    bool prev_rmb = false;
    Uint64 repeat_next_ms = 0;
    Uint64 last_step_ms = 0;
    bool repeat_held = false;
    Uint64 status_enter_ms = 0;

    NormRect row_rects[kSlVisibleRows] = {};
    NormRect sb_rect = {};
    NormRect yn_rects[2] = {};
    NormRect prompt_act_rect = {};
    NormRect prompt_del_rect = {};
    NormRect prompt_bak_rect = {};
};

static SaveLoadUiState g_sl;

static uint32_t sl_ctx_va(void) {
    uint32_t va = MEM32(0x00BC8F94u);
    return valid_guest_ptr(va) ? va : 0u;
}

static bool decode_sh3_mes_string(uint32_t tbl_va, uint32_t msg_id, char *out_buf, size_t out_cap, bool single_line = false) {
    if (!out_buf || out_cap == 0) return false;
    out_buf[0] = '\0';
    if (!valid_guest_ptr(tbl_va) || msg_id >= 0x8000u) return false;

    uint16_t count = MEM16(tbl_va);
    if (msg_id >= count) return false;
    uint16_t off = MEM16(tbl_va + 2u + msg_id * 2u);
    uint32_t p = tbl_va + static_cast<uint32_t>(off) * 2u;
    if (!valid_guest_ptr(p)) return false;

    bool byte_mode = false;
    uint32_t saved_p = 0u;
    bool saved_byte_mode = false;
    bool in_macro = false;

    size_t pos = 0;
    for (int guard = 0; guard < 1024 && pos + 4 < out_cap; guard++) {
        if (!valid_guest_ptr(p)) break;
        uint16_t g = 0u;
        if (byte_mode) {
            uint8_t b = MEM8(p++);
            if (b == 0xE0u) {
                uint8_t lo = MEM8(p++);
                uint8_t hi = MEM8(p++);
                g = static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
            } else if (b > 0xE0u) {
                uint8_t lo = MEM8(p++);
                g = static_cast<uint16_t>((static_cast<uint16_t>(b) << 8) | lo);
            } else {
                g = b;
            }
        } else {
            g = MEM16(p);
            p += 2u;
        }

        if (g == 0xFFFFu) {
            if (in_macro) {
                p = saved_p;
                byte_mode = saved_byte_mode;
                in_macro = false;
                continue;
            }
            break;
        }
        if (g == 0x8000u) {
            byte_mode = true;
            continue;
        }
        if (g >= 0xFFE0u && g <= 0xFFE9u && !in_macro) {
            saved_p = p;
            saved_byte_mode = byte_mode;
            in_macro = true;
            p = 0x070C9CBEu + static_cast<uint32_t>(g - 0xFFE0u) * 128u;
            byte_mode = false;
            continue;
        }
        if (g == 0xFFFDu) {
            if (single_line) {
                if (pos > 0 && out_buf[pos - 1] != ' ') out_buf[pos++] = ' ';
            } else {
                out_buf[pos++] = '\n';
            }
            continue;
        }
        if (g == 0xFFFEu || g == 0x0000u) {
            if (!single_line || (pos > 0 && out_buf[pos - 1] != ' ')) out_buf[pos++] = ' ';
            continue;
        }
        if (g >= 0x8000u) {
            continue;
        }
        if (g < 0x00E0u) {
            uint8_t ch = static_cast<uint8_t>(g + 0x20u);
            if (ch < 0x80u) {
                if (single_line && ch == ' ' && (pos == 0 || out_buf[pos - 1] == ' ')) continue;
                out_buf[pos++] = static_cast<char>(ch);
            } else {
                out_buf[pos++] = static_cast<char>(0xC0u | (ch >> 6));
                out_buf[pos++] = static_cast<char>(0x80u | (ch & 0x3Fu));
            }
        }
    }
    while (pos > 0 && (out_buf[pos - 1] == ' ' || out_buf[pos - 1] == '\n' || out_buf[pos - 1] == '\r')) {
        pos--;
    }
    out_buf[pos] = '\0';
    return pos > 0;
}

static bool copy_guest_ascii(uint32_t va, char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0) return false;
    out_buf[0] = '\0';
    if (!valid_guest_ptr(va)) return false;
    size_t pos = 0;
    for (size_t i = 0; i + 1 < out_cap && i < 255u; i++) {
        uint8_t c = MEM8(va + static_cast<uint32_t>(i));
        if (c == 0u) break;
        if (c >= 0x20u && c < 0x7Fu) {
            out_buf[pos++] = static_cast<char>(c);
        } else if (c == '\n') {
            out_buf[pos++] = '\n';
        }
    }
    while (pos > 0 && (out_buf[pos - 1] == ' ' || out_buf[pos - 1] == '\n' || out_buf[pos - 1] == '\r')) {
        pos--;
    }
    out_buf[pos] = '\0';
    return pos > 0;
}

static uint16_t sl_lookup_diff_msg(uint32_t table_va, int count, uint8_t key) {
    for (int i = 0; i < count; i++) {
        uint16_t k = MEM16(table_va + static_cast<uint32_t>(i) * 8u);
        if (k == static_cast<uint16_t>(key)) {
            return MEM16(table_va + static_cast<uint32_t>(i) * 8u + 2u);
        }
    }
    return 0xFFFFu;
}

static void sl_decode_slot(uint32_t mgr, uint32_t tbl_va, int slot_1based) {
    if (slot_1based < 1 || slot_1based > kSlMaxSlots) return;
    SlSlotInfo &dst = g_sl.slots[slot_1based - 1];
    uint32_t entry = mgr + 0x70u + static_cast<uint32_t>(slot_1based) * 0x34u;
    if (!valid_guest_ptr(entry)) return;

    uint16_t code     = MEM16(entry + 0x26u);
    uint32_t playtime = MEM32(entry + 0x1Cu);
    uint8_t  action   = MEM8(entry + 0x24u);
    uint8_t  riddle   = MEM8(entry + 0x25u);
    uint32_t saves    = MEM32(entry + 0x28u);

    if (dst.cached && dst.raw_code == code && dst.raw_playtime == playtime &&
        dst.raw_action == action && dst.raw_riddle == riddle &&
        dst.raw_saves == saves && dst.raw_tbl == tbl_va) {
        return;
    }

    dst.raw_code     = code;
    dst.raw_playtime = playtime;
    dst.raw_action   = action;
    dst.raw_riddle   = riddle;
    dst.raw_saves    = saves;
    dst.raw_tbl      = tbl_va;
    dst.cached       = true;

    uint8_t hi = static_cast<uint8_t>((code >> 8) & 0xFFu);
    uint8_t lo = static_cast<uint8_t>(code & 0xFFu);
    bool is_valid = (hi != 0u && static_cast<int32_t>(code & 0xFF00u) < 0x1500) ||
                    (hi == 0u && lo >= 0x0Au && lo < 0x29u);

    if (is_valid) {
        dst.kind = SL_SLOT_VALID;
        int32_t loc_msg = -1;
        {
            InvGuestGuard guard;
            if (hi != 0u) {
                uint32_t a[2] = {static_cast<uint32_t>(hi), static_cast<uint32_t>(lo)};
                loc_msg = static_cast<int32_t>(guest_call(0x0058FEE0u, 2, a, 0));
            } else {
                uint32_t a1 = static_cast<uint32_t>(lo - 0x0Au);
                loc_msg = static_cast<int32_t>(guest_call(0x0058FCA0u, 1, &a1, 0));
            }
        }
        bool got_loc = false;
        if (loc_msg >= 0) {
            got_loc = decode_sh3_mes_string(tbl_va, static_cast<uint32_t>(loc_msg), dst.location, sizeof(dst.location), true);
        }
        if (!got_loc && hi != 0u) {
            uint32_t stage_ptr = 0u;
            {
                InvGuestGuard guard;
                uint32_t a[2] = {static_cast<uint32_t>(hi), static_cast<uint32_t>(lo)};
                stage_ptr = guest_call(0x00464970u, 2, a, 0);
            }
            got_loc = copy_guest_ascii(stage_ptr, dst.location, sizeof(dst.location));
        }
        if (!got_loc) {
            snprintf(dst.location, sizeof(dst.location), "Save Data %02d", slot_1based);
        }

        uint32_t hrs  = playtime / 3600u;
        uint32_t mins = (playtime % 3600u) / 60u;
        uint32_t secs = playtime % 60u;
        if (hrs > 0u) {
            snprintf(dst.playtime, sizeof(dst.playtime), "%u:%02u:%02u", hrs, mins, secs);
        } else {
            snprintf(dst.playtime, sizeof(dst.playtime), "%02u:%02u", mins, secs);
        }

        char act_str[32] = {};
        uint16_t act_msg = sl_lookup_diff_msg(0x007107D8u, 14, action);
        if (act_msg == 0x0049u) {
            if (action == 0x0Du) snprintf(act_str, sizeof(act_str), "Extreme X");
            else snprintf(act_str, sizeof(act_str), "Extreme %u", static_cast<unsigned>(action >= 4u ? (action - 3u) : 1u));
        } else if (act_msg != 0x0018u && act_msg != 0xFFFFu) {
            decode_sh3_mes_string(tbl_va, act_msg, act_str, sizeof(act_str), true);
        }
        if (!act_str[0]) {
            if (action == 0u) snprintf(act_str, sizeof(act_str), "Beginner");
            else if (action == 1u) snprintf(act_str, sizeof(act_str), "Easy");
            else if (action == 2u) snprintf(act_str, sizeof(act_str), "Normal");
            else if (action == 3u) snprintf(act_str, sizeof(act_str), "Hard");
            else if (action == 0x0Du) snprintf(act_str, sizeof(act_str), "Extreme X");
            else snprintf(act_str, sizeof(act_str), "Extreme %u", static_cast<unsigned>(action >= 4u ? (action - 3u) : 1u));
        }

        char rid_str[32] = {};
        uint16_t rid_msg = sl_lookup_diff_msg(0x00710848u, 4, riddle);
        if (rid_msg != 0x0018u && rid_msg != 0xFFFFu) {
            decode_sh3_mes_string(tbl_va, rid_msg, rid_str, sizeof(rid_str), true);
        }
        if (!rid_str[0]) {
            if (riddle == 0u) snprintf(rid_str, sizeof(rid_str), "Easy");
            else if (riddle == 1u) snprintf(rid_str, sizeof(rid_str), "Normal");
            else snprintf(rid_str, sizeof(rid_str), "Hard");
        }
        snprintf(dst.diff_str, sizeof(dst.diff_str), "%s / %s", act_str, rid_str);
        dst.saves = saves;
    } else if (code == 7u) {
        dst.kind = SL_SLOT_DAMAGED;
        uint16_t dmg_msg = MEM16(0x007106AEu);
        if (!decode_sh3_mes_string(tbl_va, dmg_msg, dst.location, sizeof(dst.location), true)) {
            snprintf(dst.location, sizeof(dst.location), "Damaged Data");
        }
        dst.playtime[0] = '\0';
        dst.diff_str[0] = '\0';
        dst.saves = 0u;
    } else {
        dst.kind = SL_SLOT_EMPTY;
        snprintf(dst.location, sizeof(dst.location), "Empty");
        dst.playtime[0] = '\0';
        dst.diff_str[0] = '\0';
        dst.saves = 0u;
    }
}

static void sl_set_guest_slot(uint32_t mgr, int slot_1based) {
    slot_1based = std::clamp(slot_1based, 1, kSlMaxSlots);
    g_sl.cur_slot = slot_1based;
    if (slot_1based < g_sl.scroll_top) {
        g_sl.scroll_top = slot_1based;
    } else if (slot_1based > g_sl.scroll_top + kSlVisibleRows - 1) {
        g_sl.scroll_top = slot_1based - (kSlVisibleRows - 1);
    }
    g_sl.scroll_top = std::clamp(g_sl.scroll_top, 1, kSlMaxSlots - kSlVisibleRows + 1);
    if (valid_guest_ptr(mgr)) {
        MEM32(mgr + 0u) = static_cast<uint32_t>(slot_1based >> 3);
        MEM32(mgr + 4u) = static_cast<uint32_t>(slot_1based & 7);
        MEM32(mgr + 8u) = static_cast<uint32_t>(g_sl.scroll_top);
    }
}

static void sl_debounce_inputs(Uint64 now_ms) {
    uint32_t pad = dinput_pad_menu_mask();
    g_sl.prev_up      = dinput_key_down(SDL_SCANCODE_UP)    || dinput_key_down(SDL_SCANCODE_W) || ((pad & 1u) != 0u);
    g_sl.prev_down    = dinput_key_down(SDL_SCANCODE_DOWN)  || dinput_key_down(SDL_SCANCODE_S) || ((pad & 2u) != 0u);
    g_sl.prev_left    = dinput_key_down(SDL_SCANCODE_LEFT)  || dinput_key_down(SDL_SCANCODE_A) || ((pad & 4u) != 0u);
    g_sl.prev_right   = dinput_key_down(SDL_SCANCODE_RIGHT) || dinput_key_down(SDL_SCANCODE_D) || ((pad & 8u) != 0u);
    g_sl.prev_pgup    = dinput_key_down(SDL_SCANCODE_PAGEUP)   || ((pad & 64u) != 0u);
    g_sl.prev_pgdn    = dinput_key_down(SDL_SCANCODE_PAGEDOWN) || ((pad & 128u) != 0u);
    g_sl.prev_confirm = true;
    g_sl.prev_delete  = true;
    g_sl.prev_cancel  = true;
    g_sl.prev_lmb     = true;
    g_sl.prev_rmb     = true;
    g_sl.repeat_next_ms = now_ms + 380u;
    g_sl.last_step_ms = now_ms;
    g_sl.repeat_held = false;
    g_sl.pending_wheel = 0.0f;
    g_sl.sb_dragging = false;

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    if (rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb)) {
        g_sl.kb_anchor_mx = mx;
        g_sl.kb_anchor_my = my;
    } else {
        g_sl.kb_anchor_mx = -1.0f;
        g_sl.kb_anchor_my = -1.0f;
    }
}

static void sl_play_sfx(uint32_t sfx_id) {
    InvGuestGuard guard;
    play_menu_sfx(sfx_id);
}

static uint32_t sl_compute_cancel_ret(uint32_t ctx) {
    if (MEM8(ctx + 0x7BFu) != 0u) {
        if (MEM8(ctx + 0x7C1u) == 0u) return 0x0Au;
        int a = (MEM8(ctx + 0x7C2u) == 0u && MEM8(ctx + 0x7C8u) == 0u) ? 2 : 0;
        a += (MEM8(ctx + 0x7C3u) == 0u) ? 1 : 0;
        if (a == 1) return 0x0Bu;
        if (a == 2 || a == 3) return (MEM8(ctx + 0x7C8u) != 0u) ? 0x0Au : 3u;
        return 0x0Au;
    }
    return (MEM8(ctx + 0x7BAu) != 0u) ? 3u : 0x0Au;
}

static void sl_ellipsize_text(ImFont *font, float font_sz, float track, float max_w,
                              const char *src, char *out, size_t cap) {
    if (!src || !out || cap == 0) return;
    snprintf(out, cap, "%s", src);
    if (max_w <= 20.0f || measure_tracked_text_utf8(font, font_sz, track, out) <= max_w) return;
    size_t len = strlen(out);
    while (len > 3) {
        len--;
        while (len > 3 && (static_cast<uint8_t>(out[len]) & 0xC0u) == 0x80u) len--;
        out[len] = '\0';
        char cand[112];
        snprintf(cand, sizeof(cand), "%s...", out);
        if (measure_tracked_text_utf8(font, font_sz, track, cand) <= max_w) {
            snprintf(out, cap, "%s", cand);
            return;
        }
    }
}

}

bool modern_saveload_active(void) {
    if (!g_sh3_config.modern_mode || !g_sl.active) return false;
    if (rt_frame - g_sl.last_draw_frame > 3) {
        g_sl.active = false;
        return false;
    }
    if (sl_ctx_va() == 0u) {
        g_sl.active = false;
        return false;
    }
    return true;
}

void modern_saveload_on_draw(uint32_t draw_enable, uint32_t show_list, uint32_t list_focused,
                             uint32_t show_detail, uint32_t show_yesno, uint32_t show_status) {
    uint32_t ctx = sl_ctx_va();
    if (!ctx || draw_enable == 0u) {
        g_sl.active = false;
        g_sl.closing = false;
        g_sl.pending_cancel_ret = 0u;
        return;
    }

    Uint64 now_ms = SDL_GetTicks();
    bool fresh_open = !g_sl.active || (rt_frame - g_sl.last_draw_frame > 4);
    g_sl.active = true;
    g_sl.last_draw_frame = rt_frame;

    g_sl.load_mode      = (MEM8(ctx + 0x7B8u) != 0u);
    g_sl.save_mode      = (MEM8(ctx + 0x7B9u) != 0u);
    g_sl.delete_allowed = (MEM8(ctx + 0x7BBu) != 0u && MEM8(ctx + 0x7C4u) != 0u);
    g_sl.show_list      = (show_list != 0u);
    g_sl.list_focused   = (list_focused != 0u);
    g_sl.show_detail    = (show_detail != 0u);
    g_sl.show_yesno     = (show_yesno != 0u);
    g_sl.show_status    = (show_status != 0u);

    for (uint32_t i = 0; i < 2u; i++) {
        uint32_t str_va = ctx + 0x824u + i * 16u;
        if (MEM8(str_va) != 0u) {
            InvGuestGuard guard;
            uint32_t conv = guest_call(0x005FF8A0u, 1, &str_va, 0);
            uint32_t ma[2] = {i, conv};
            guest_call(0x005FC230u, 2, ma, 0);
        }
    }

    uint32_t mgr = MEM32(ctx + 0x7F0u);
    uint32_t tbl = MEM32(ctx + 0x808u);
    if (fresh_open) {
        g_sl.open_ms = now_ms;
        g_sl.last_render_ms = now_ms;
        g_sl.closing = false;
        g_sl.pending_cancel_ret = 0u;
        g_sl.pointer_mode = false;
        g_sl.hover_vis_row = -1;
        g_sl.yn_hover = -1;
        g_sl.modal_fade = 0.0f;
        g_sl.status_fade = 0.0f;
        memset(g_sl.row_glow, 0, sizeof(g_sl.row_glow));
        memset(g_sl.yn_glow, 0, sizeof(g_sl.yn_glow));
        for (int i = 0; i < kSlMaxSlots; i++) g_sl.slots[i].cached = false;
        sl_debounce_inputs(now_ms);
    }

    if (valid_guest_ptr(mgr)) {
        g_sl.slots_scanned = (MEM8(mgr + 0x0Cu) != 0u);
        int g_slot = static_cast<int>(MEM32(mgr + 4u) + MEM32(mgr + 0u) * 8u);
        if (g_slot < 1 || g_slot > kSlMaxSlots) g_slot = 1;
        g_sl.cur_slot = g_slot;
        if (fresh_open) {
            g_sl.scroll_top = std::clamp(g_slot, 1, kSlMaxSlots - kSlVisibleRows + 1);
            if (g_slot <= kSlVisibleRows) g_sl.scroll_top = 1;
            g_sl.scroll_vis = static_cast<float>(g_sl.scroll_top);
            MEM32(mgr + 8u) = static_cast<uint32_t>(g_sl.scroll_top);
        } else {
            if (g_sl.cur_slot < g_sl.scroll_top) g_sl.scroll_top = g_sl.cur_slot;
            if (g_sl.cur_slot > g_sl.scroll_top + kSlVisibleRows - 1) {
                g_sl.scroll_top = g_sl.cur_slot - (kSlVisibleRows - 1);
            }
            g_sl.scroll_top = std::clamp(g_sl.scroll_top, 1, kSlMaxSlots - kSlVisibleRows + 1);
        }
        for (int s = 1; s <= kSlMaxSlots; s++) {
            sl_decode_slot(mgr, tbl, s);
        }
    }

    if (g_sl.show_yesno) {
        g_sl.yn_choice = (MEM8(ctx + 0x7BCu) != 0u) ? 1 : 0;
        g_sl.confirm_line_count = 0;
        for (uint32_t i = 0; i < 3u; i++) {
            int16_t mid = static_cast<int16_t>(MEM16(ctx + 0x84Cu + i * 2u));
            if (mid >= 0 && decode_sh3_mes_string(tbl, static_cast<uint32_t>(mid),
                                                  g_sl.confirm_lines[g_sl.confirm_line_count],
                                                  sizeof(g_sl.confirm_lines[0]), false)) {
                g_sl.confirm_line_count++;
            }
        }
        if (g_sl.confirm_line_count == 0) {
            uint32_t p1 = MEM32(ctx + 0x81Cu);
            uint32_t p2 = MEM32(ctx + 0x820u);
            if (copy_guest_ascii(p1, g_sl.confirm_lines[g_sl.confirm_line_count], sizeof(g_sl.confirm_lines[0]))) {
                g_sl.confirm_line_count++;
            }
            if (copy_guest_ascii(p2, g_sl.confirm_lines[g_sl.confirm_line_count], sizeof(g_sl.confirm_lines[0]))) {
                g_sl.confirm_line_count++;
            }
        }
        if (g_sl.confirm_line_count == 0) {
            snprintf(g_sl.confirm_lines[0], sizeof(g_sl.confirm_lines[0]), "Are you sure?");
            g_sl.confirm_line_count = 1;
        }
        if (!decode_sh3_mes_string(tbl, 0x13u, g_sl.yes_label, sizeof(g_sl.yes_label), true)) {
            snprintf(g_sl.yes_label, sizeof(g_sl.yes_label), "Yes");
        }
        if (!decode_sh3_mes_string(tbl, 0x14u, g_sl.no_label, sizeof(g_sl.no_label), true)) {
            snprintf(g_sl.no_label, sizeof(g_sl.no_label), "No");
        }
    }

    if (g_sl.show_status) {
        g_sl.status_line_count = 0;
        for (uint32_t i = 0; i < 4u; i++) {
            int16_t mid = static_cast<int16_t>(MEM16(ctx + 0x844u + i * 2u));
            if (mid >= 0 && decode_sh3_mes_string(tbl, static_cast<uint32_t>(mid),
                                                  g_sl.status_lines[g_sl.status_line_count],
                                                  sizeof(g_sl.status_lines[0]), false)) {
                g_sl.status_line_count++;
            }
        }
        if (g_sl.status_line_count == 0) {
            uint32_t p0 = MEM32(ctx + 0x818u);
            if (copy_guest_ascii(p0, g_sl.status_lines[0], sizeof(g_sl.status_lines[0]))) {
                g_sl.status_line_count = 1;
            }
        }
    }
}

uint32_t modern_saveload_list_input_tick(void) {
    uint32_t ctx = sl_ctx_va();
    if (!ctx) return 0u;
    uint32_t mgr = MEM32(ctx + 0x7F0u);
    if (!valid_guest_ptr(mgr)) return 0u;
    if (g_sh3_config.show_overlay) return 0u;

    Uint64 now_ms = SDL_GetTicks();
    if (g_sl.closing) {
        if (now_ms >= g_sl.close_ms + 220u) {
            uint32_t ret = g_sl.pending_cancel_ret;
            g_sl.closing = false;
            g_sl.pending_cancel_ret = 0u;
            return ret;
        }
        return 0u;
    }
    bool entered = (rt_frame - g_sl.last_list_frame > 3);
    g_sl.last_list_frame = rt_frame;
    if (entered) {
        sl_debounce_inputs(now_ms);
        return 0u;
    }

    uint32_t pad = dinput_pad_menu_mask();
    bool up_now      = dinput_key_down(SDL_SCANCODE_UP)    || dinput_key_down(SDL_SCANCODE_W) || ((pad & 1u) != 0u);
    bool down_now    = dinput_key_down(SDL_SCANCODE_DOWN)  || dinput_key_down(SDL_SCANCODE_S) || ((pad & 2u) != 0u);
    bool pgup_now    = dinput_key_down(SDL_SCANCODE_PAGEUP)   || ((pad & 64u) != 0u);
    bool pgdn_now    = dinput_key_down(SDL_SCANCODE_PAGEDOWN) || ((pad & 128u) != 0u);
    bool confirm_now = dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_KP_ENTER) ||
                       dinput_key_down(SDL_SCANCODE_SPACE)  || ((pad & 16u) != 0u);
    bool delete_now  = dinput_key_down(SDL_SCANCODE_DELETE) || ((pad & 256u) != 0u);
    bool cancel_now  = dinput_key_down(SDL_SCANCODE_ESCAPE) || dinput_key_down(SDL_SCANCODE_BACKSPACE) || ((pad & 32u) != 0u);

    bool up_fresh   = up_now && !g_sl.prev_up;
    bool down_fresh = down_now && !g_sl.prev_down;
    bool up_trig    = false;
    bool down_trig  = false;
    bool is_repeat  = false;
    if ((up_fresh || down_fresh) && now_ms >= g_sl.last_step_ms + 140u) {
        up_trig   = up_fresh;
        down_trig = down_fresh;
        g_sl.last_step_ms = now_ms;
        g_sl.repeat_next_ms = now_ms + 380u;
    } else if ((up_now || down_now) && !(up_fresh || down_fresh) &&
               now_ms >= g_sl.repeat_next_ms && now_ms >= g_sl.last_step_ms + 140u) {
        up_trig   = up_now;
        down_trig = down_now;
        is_repeat = true;
        g_sl.last_step_ms = now_ms;
        g_sl.repeat_next_ms = now_ms + 165u;
    }

    bool pgup_trig    = pgup_now    && !g_sl.prev_pgup;
    bool pgdn_trig    = pgdn_now    && !g_sl.prev_pgdn;
    bool confirm_trig = confirm_now && !g_sl.prev_confirm;
    bool delete_trig  = delete_now  && !g_sl.prev_delete;
    bool cancel_trig  = cancel_now  && !g_sl.prev_cancel;

    g_sl.prev_up      = up_now;
    g_sl.prev_down    = down_now;
    g_sl.prev_pgup    = pgup_now;
    g_sl.prev_pgdn    = pgdn_now;
    g_sl.prev_confirm = confirm_now;
    g_sl.prev_delete  = delete_now;
    g_sl.prev_cancel  = cancel_now;

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool has_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);
    bool lmb_click = has_mouse && lmb && !g_sl.prev_lmb;
    bool rmb_click = has_mouse && rmb && !g_sl.prev_rmb;
    g_sl.prev_lmb = has_mouse ? lmb : false;
    g_sl.prev_rmb = has_mouse ? rmb : false;

    if (has_mouse) {
        if (g_sl.kb_anchor_mx < 0.0f) {
            g_sl.kb_anchor_mx = mx;
            g_sl.kb_anchor_my = my;
        }
        float dx = mx - g_sl.kb_anchor_mx;
        float dy = my - g_sl.kb_anchor_my;
        if (dx * dx + dy * dy > 0.000018f || lmb_click) {
            g_sl.pointer_mode = true;
            g_sl.kb_anchor_mx = mx;
            g_sl.kb_anchor_my = my;
        }
    }

    int old_slot = g_sl.cur_slot;
    int new_slot = old_slot;

    if (up_trig || down_trig || pgup_trig || pgdn_trig || confirm_trig || delete_trig || cancel_trig) {
        g_sl.pointer_mode = false;
        g_sl.sb_dragging = false;
        if (has_mouse) {
            g_sl.kb_anchor_mx = mx;
            g_sl.kb_anchor_my = my;
        }
    }

    if (up_trig) {
        new_slot = (old_slot > 1) ? (old_slot - 1) : (is_repeat ? 1 : kSlMaxSlots);
    } else if (down_trig) {
        new_slot = (old_slot < kSlMaxSlots) ? (old_slot + 1) : (is_repeat ? kSlMaxSlots : 1);
    } else if (pgup_trig) {
        new_slot = std::max(1, old_slot - kSlVisibleRows);
    } else if (pgdn_trig) {
        new_slot = std::min(kSlMaxSlots, old_slot + kSlVisibleRows);
    }

    if (fabsf(g_sl.pending_wheel) >= 0.1f) {
        int dir = (g_sl.pending_wheel > 0.0f) ? -1 : 1;
        g_sl.pending_wheel = 0.0f;
        int max_top = kSlMaxSlots - kSlVisibleRows + 1;
        int nt = std::clamp(g_sl.scroll_top + dir, 1, max_top);
        if (nt != g_sl.scroll_top) {
            g_sl.scroll_top = nt;
            new_slot = std::clamp(new_slot, g_sl.scroll_top, g_sl.scroll_top + kSlVisibleRows - 1);
            if (new_slot == old_slot) new_slot = std::clamp(old_slot + dir, 1, kSlMaxSlots);
            sl_set_guest_slot(mgr, new_slot);
            return (dir > 0) ? 6u : 7u;
        }
    }

    if (has_mouse && lmb_click && point_in_rect(mx, my, g_sl.sb_rect)) {
        g_sl.sb_dragging = true;
    }
    if (!lmb) g_sl.sb_dragging = false;
    if (g_sl.sb_dragging && has_mouse) {
        float h = std::max(g_sl.sb_rect.y1 - g_sl.sb_rect.y0, 0.001f);
        float t = clamp_f((my - g_sl.sb_rect.y0) / h, 0.0f, 1.0f);
        int max_top = kSlMaxSlots - kSlVisibleRows + 1;
        int nt = 1 + static_cast<int>(std::lround(t * static_cast<float>(max_top - 1)));
        nt = std::clamp(nt, 1, max_top);
        if (nt != g_sl.scroll_top) {
            int dir = (nt > g_sl.scroll_top) ? 1 : -1;
            g_sl.scroll_top = nt;
            new_slot = std::clamp(g_sl.cur_slot, g_sl.scroll_top, g_sl.scroll_top + kSlVisibleRows - 1);
            sl_set_guest_slot(mgr, new_slot);
            return (dir > 0) ? 6u : 7u;
        }
        return 0u;
    }

    bool mouse_confirm = false;
    bool mouse_delete  = false;
    bool mouse_cancel  = rmb_click;
    if (has_mouse) {
        if (lmb_click) {
            if (point_in_rect(mx, my, g_sl.prompt_act_rect)) {
                mouse_confirm = true;
            } else if (g_sl.delete_allowed && point_in_rect(mx, my, g_sl.prompt_del_rect)) {
                mouse_delete = true;
            } else if (point_in_rect(mx, my, g_sl.prompt_bak_rect)) {
                mouse_cancel = true;
            }
        }
        if (g_sl.pointer_mode) {
            int hv = -1;
            for (int v = 0; v < kSlVisibleRows; v++) {
                if (point_in_rect(mx, my, g_sl.row_rects[v])) { hv = v; break; }
            }
            g_sl.hover_vis_row = hv;
            if (hv >= 0) {
                int cand = std::clamp(g_sl.scroll_top + hv, 1, kSlMaxSlots);
                if (cand != old_slot) new_slot = cand;
                if (lmb_click) mouse_confirm = true;
            }
        } else {
            g_sl.hover_vis_row = -1;
        }
    }

    if (new_slot != old_slot) {
        sl_set_guest_slot(mgr, new_slot);
        if (mouse_confirm) return 1u;
        return (new_slot > old_slot) ? 6u : 7u;
    }

    if (confirm_trig || mouse_confirm) {
        return 1u;
    }
    if ((delete_trig || mouse_delete) && g_sl.delete_allowed) {
        return 2u;
    }
    if (cancel_trig || mouse_cancel) {
        g_sl.closing = true;
        g_sl.close_ms = now_ms;
        g_sl.pending_cancel_ret = sl_compute_cancel_ret(ctx);
        return 0u;
    }
    return 0u;
}

uint32_t modern_saveload_confirm_input_tick(void) {
    uint32_t ctx = sl_ctx_va();
    if (!ctx) return 0u;
    if (g_sh3_config.show_overlay) return 0u;

    Uint64 now_ms = SDL_GetTicks();
    bool entered = (rt_frame - g_sl.last_confirm_frame > 3);
    g_sl.last_confirm_frame = rt_frame;
    if (entered) {
        uint8_t def = (MEM8(ctx + 0x7BDu) != 0u) ? 1u : 0u;
        MEM8(ctx + 0x7BCu) = def;
        g_sl.yn_choice = static_cast<int>(def);
        g_sl.yn_hover = -1;
        g_sl.modal_open_ms = now_ms;
        g_sl.yn_glow[0] = (def == 1u) ? 1.0f : 0.0f;
        g_sl.yn_glow[1] = (def == 0u) ? 1.0f : 0.0f;
        sl_debounce_inputs(now_ms);
        return 0u;
    }

    uint32_t pad = dinput_pad_menu_mask();
    bool left_now    = dinput_key_down(SDL_SCANCODE_LEFT)   || dinput_key_down(SDL_SCANCODE_A) || ((pad & 4u) != 0u);
    bool right_now   = dinput_key_down(SDL_SCANCODE_RIGHT)  || dinput_key_down(SDL_SCANCODE_D) || ((pad & 8u) != 0u);
    bool confirm_now = dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_KP_ENTER) ||
                       dinput_key_down(SDL_SCANCODE_SPACE)  || ((pad & 16u) != 0u);
    bool cancel_now  = dinput_key_down(SDL_SCANCODE_ESCAPE) || dinput_key_down(SDL_SCANCODE_BACKSPACE) || ((pad & 32u) != 0u);

    bool left_trig    = left_now    && !g_sl.prev_left;
    bool right_trig   = right_now   && !g_sl.prev_right;
    bool confirm_trig = confirm_now && !g_sl.prev_confirm;
    bool cancel_trig  = cancel_now  && !g_sl.prev_cancel;

    g_sl.prev_left    = left_now;
    g_sl.prev_right   = right_now;
    g_sl.prev_confirm = confirm_now;
    g_sl.prev_cancel  = cancel_now;

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool has_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);
    bool lmb_click = has_mouse && lmb && !g_sl.prev_lmb;
    bool rmb_click = has_mouse && rmb && !g_sl.prev_rmb;
    g_sl.prev_lmb = has_mouse ? lmb : false;
    g_sl.prev_rmb = has_mouse ? rmb : false;

    int cur = (MEM8(ctx + 0x7BCu) != 0u) ? 1 : 0;
    if (left_trig && cur == 0 && now_ms >= g_sl.last_step_ms + 140u) {
        cur = 1;
        MEM8(ctx + 0x7BCu) = 1u;
        g_sl.yn_choice = 1;
        g_sl.last_step_ms = now_ms;
        sl_play_sfx(5u);
    } else if (right_trig && cur == 1 && now_ms >= g_sl.last_step_ms + 140u) {
        cur = 0;
        MEM8(ctx + 0x7BCu) = 0u;
        g_sl.yn_choice = 0;
        g_sl.last_step_ms = now_ms;
        sl_play_sfx(4u);
    }

    bool mouse_confirm = false;
    if (has_mouse) {
        int hv = -1;
        if (point_in_rect(mx, my, g_sl.yn_rects[0])) hv = 0;
        else if (point_in_rect(mx, my, g_sl.yn_rects[1])) hv = 1;
        g_sl.yn_hover = hv;
        if (hv >= 0) {
            int want = (hv == 0) ? 1 : 0;
            if (want != cur) {
                cur = want;
                MEM8(ctx + 0x7BCu) = static_cast<uint8_t>(cur);
                g_sl.yn_choice = cur;
                sl_play_sfx((cur == 1) ? 5u : 4u);
            }
            if (lmb_click) mouse_confirm = true;
        }
    }

    if (confirm_trig || mouse_confirm) {
        sl_play_sfx((cur == 1) ? 0x0Au : 0x0Bu);
        return (cur == 1) ? 5u : 6u;
    }
    if (cancel_trig || rmb_click) {
        MEM8(ctx + 0x7BCu) = 0u;
        g_sl.yn_choice = 0;
        sl_play_sfx(0x0Bu);
        return 6u;
    }
    return 0u;
}

uint32_t modern_saveload_status_dismiss_tick(void) {
    if (g_sh3_config.show_overlay) return 0u;
    Uint64 now_ms = SDL_GetTicks();
    bool entered = (rt_frame - g_sl.last_status_wait_frame > 3);
    g_sl.last_status_wait_frame = rt_frame;
    if (entered) {
        g_sl.status_enter_ms = now_ms;
        sl_debounce_inputs(now_ms);
        return 0u;
    }

    uint32_t pad = dinput_pad_menu_mask();
    bool confirm_now = dinput_key_down(SDL_SCANCODE_RETURN) || dinput_key_down(SDL_SCANCODE_KP_ENTER) ||
                       dinput_key_down(SDL_SCANCODE_SPACE)  || ((pad & 16u) != 0u);
    bool cancel_now  = dinput_key_down(SDL_SCANCODE_ESCAPE) || dinput_key_down(SDL_SCANCODE_BACKSPACE) || ((pad & 32u) != 0u);
    bool confirm_trig = confirm_now && !g_sl.prev_confirm;
    bool cancel_trig  = cancel_now  && !g_sl.prev_cancel;
    g_sl.prev_confirm = confirm_now;
    g_sl.prev_cancel  = cancel_now;

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool has_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);
    bool lmb_click = has_mouse && lmb && !g_sl.prev_lmb;
    bool rmb_click = has_mouse && rmb && !g_sl.prev_rmb;
    g_sl.prev_lmb = has_mouse ? lmb : false;
    g_sl.prev_rmb = has_mouse ? rmb : false;

    if (now_ms >= g_sl.status_enter_ms + 160u && (confirm_trig || cancel_trig || lmb_click || rmb_click)) {
        sl_play_sfx(0x0Au);
        return 1u;
    }
    return 0u;
}

void modern_render_saveload_menu(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_saveload_active()) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    const ImGuiIO &io = ImGui::GetIO();
    if (!g_sh3_config.show_overlay && !g_sl.show_yesno && !g_sl.show_status && fabsf(io.MouseWheel) > 0.01f) {
        g_sl.pending_wheel += io.MouseWheel;
    }

    ImFont *serif = d3d12_get_serif_font();
    ImFont *sans  = d3d12_get_sans_font();
    if (!serif) serif = ImGui::GetFont();
    if (!sans)  sans  = ImGui::GetFont();

    Uint64 now_ms = SDL_GetTicks();
    float dt = (g_sl.last_render_ms > 0u && now_ms >= g_sl.last_render_ms)
        ? clamp_f(static_cast<float>(now_ms - g_sl.last_render_ms) * 0.001f, 0.0005f, 0.05f)
        : (1.0f / 60.0f);
    g_sl.last_render_ms = now_ms;

    const float scale    = clamp_f(vp_h / 1080.0f, 0.55f, 2.5f);
    const float t_sec    = static_cast<float>(now_ms) * 0.001f;
    const float pulse    = 0.94f + 0.06f * sinf(t_sec * 2.2f);
    const float ui_fade  = ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_sl.open_ms) * 0.001f / 0.34f, 0.0f, 1.0f));
    const float glow_in  = 1.0f - expf(-13.0f * dt);
    const float glow_out = 1.0f - expf(-9.5f * dt);
    const float scroll_k = 1.0f - expf(-16.0f * dt);
    g_sl.scroll_vis += (static_cast<float>(g_sl.scroll_top) - g_sl.scroll_vis) * scroll_k;

    const float modal_target  = g_sl.show_yesno ? 1.0f : 0.0f;
    const float status_target = (!g_sl.show_yesno && g_sl.show_status) ? 1.0f : 0.0f;
    g_sl.modal_fade  += (modal_target  - g_sl.modal_fade)  * (1.0f - expf(-16.0f * dt));
    g_sl.status_fade += (status_target - g_sl.status_fade) * (1.0f - expf(-16.0f * dt));
    const float overlay_dim = clamp_f(std::max(g_sl.modal_fade, g_sl.status_fade), 0.0f, 1.0f);

    const float disp_w = std::max(io.DisplaySize.x, 1.0f);
    const float disp_h = std::max(io.DisplaySize.y, 1.0f);

    {
        uint32_t bg_w = 0, bg_h = 0;
        uint64_t bg_tex = d3d12_get_save_bg_tex(&bg_w, &bg_h);
        if (bg_tex != 0ull && bg_w > 0u && bg_h > 0u) {
            float src_asp = static_cast<float>(bg_w) / static_cast<float>(bg_h);
            float dst_asp = vp_w / vp_h;
            float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
            if (dst_asp > src_asp) {
                float keep = src_asp / dst_asp;
                v0 = (1.0f - keep) * 0.5f;
                v1 = 1.0f - v0;
            } else if (dst_asp < src_asp) {
                float keep = dst_asp / src_asp;
                u0 = (1.0f - keep) * 0.5f;
                u1 = 1.0f - u0;
            }
            dl->AddImage(static_cast<ImTextureID>(bg_tex),
                         ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                         ImVec2(u0, v0), ImVec2(u1, v1),
                         IM_COL32(236, 224, 214, 255));
        } else {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h), IM_COL32(14, 7, 5, 255));
        }

        dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h), IM_COL32(10, 5, 4, 88));

        ImU32 edge_hi = IM_COL32(4, 2, 2, 198);
        ImU32 edge_md = IM_COL32(6, 3, 2, 128);
        ImU32 edge_0  = IM_COL32(6, 3, 2, 0);

        dl->AddRectFilledMultiColor(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h * 0.22f),
                                    edge_md, edge_md, edge_0, edge_0);
        dl->AddRectFilledMultiColor(ImVec2(vp_x, vp_y + vp_h * 0.78f), ImVec2(vp_x + vp_w, vp_y + vp_h),
                                    edge_0, edge_0, edge_hi, edge_hi);
        dl->AddRectFilledMultiColor(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w * 0.22f, vp_y + vp_h),
                                    edge_hi, edge_0, edge_0, edge_hi);
        dl->AddRectFilledMultiColor(ImVec2(vp_x + vp_w * 0.84f, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                                    edge_0, edge_hi, edge_hi, edge_0);

        draw_smooth_radial_glow(dl, vp_x + vp_w * 0.37f, vp_y + vp_h * 0.50f,
                                vp_w * 0.33f, vp_h * 0.42f,
                                8, 4, 4, static_cast<int>(136.0f * ui_fade));
    }

    {
        uint32_t pw = 0, ph = 0;
        uint64_t ptex = d3d12_get_save_portrait_tex(&pw, &ph);
        const float pcx  = vp_x + vp_w * 0.782f;
        const float pcy  = vp_y + vp_h * 0.468f;
        const float diam = vp_h * 0.890f;
        const float half = diam * 0.5f;

        if (ptex != 0ull && pw > 0u && ph > 0u) {
            draw_smooth_radial_glow(dl, pcx, pcy, half * 1.12f, half * 1.12f,
                                    135, 16, 14, static_cast<int>(58.0f * ui_fade * pulse));
            dl->AddImage(static_cast<ImTextureID>(ptex),
                         ImVec2(pcx - half, pcy - half), ImVec2(pcx + half, pcy + half),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                         IM_COL32(255, 255, 255, static_cast<int>(252.0f * ui_fade)));
        }

        draw_smooth_radial_glow(dl, vp_x + vp_w * 0.782f, vp_y + vp_h * 0.735f,
                                vp_w * 0.235f, vp_h * 0.245f,
                                6, 3, 3, static_cast<int>(192.0f * ui_fade));
    }

    {
        const char *hdr = g_sl.save_mode ? "SAVE GAME" : "LOAD GAME";
        float hdr_sz    = 41.0f * scale;
        float hdr_track = 2.6f * scale;
        float hdr_x     = vp_x + vp_w * 0.176f;
        float hdr_y     = vp_y + vp_h * 0.138f;
        float hdr_w     = measure_tracked_text_utf8(serif, hdr_sz, hdr_track, hdr);

        draw_smooth_radial_glow(dl, hdr_x + hdr_w * 0.48f, hdr_y + hdr_sz * 0.52f,
                                hdr_w * 0.72f + 46.0f * scale, 34.0f * scale,
                                186, 114, 82, static_cast<int>(64.0f * ui_fade * pulse));

        draw_tracked_text_left(dl, serif, hdr_sz, hdr_x, hdr_y, hdr_track,
                               IM_COL32(246, 238, 224, static_cast<int>(250.0f * ui_fade)),
                               IM_COL32(0, 0, 0, static_cast<int>(220.0f * ui_fade)),
                               2.0f * scale, hdr);
    }

    {
        const float num_x        = vp_x + vp_w * 0.176f;
        const float loc_x        = vp_x + vp_w * 0.219f;
        const float time_right_x = vp_x + vp_w * 0.562f;
        const float sb_x         = vp_x + vp_w * 0.592f;
        const float row_x0       = vp_x + vp_w * 0.156f;
        const float row_x1       = vp_x + vp_w * 0.576f;
        const float first_cy     = vp_y + vp_h * 0.300f;
        const float row_step     = vp_h * 0.074f;
        const float row_sz       = 32.5f * scale;
        const float row_track    = 0.8f * scale;
        const float glow_cx      = (row_x0 + row_x1) * 0.50f;
        const float glow_hw      = (row_x1 - row_x0) * 0.64f;
        const float glow_hh      = 29.0f * scale;

        const float list_dim = 1.0f - 0.45f * overlay_dim;

        for (int v = 0; v < kSlVisibleRows; v++) {
            int slot_idx = g_sl.scroll_top + v;
            if (slot_idx < 1 || slot_idx > kSlMaxSlots) continue;
            const SlSlotInfo &sl = g_sl.slots[slot_idx - 1];

            bool is_sel = (slot_idx == g_sl.cur_slot);
            float target = is_sel ? 1.0f : 0.0f;
            float rate = (target > g_sl.row_glow[v]) ? glow_in : glow_out;
            g_sl.row_glow[v] += (target - g_sl.row_glow[v]) * rate;
            if (g_sl.row_glow[v] < 0.003f && target == 0.0f) g_sl.row_glow[v] = 0.0f;
            float g = clamp_f(g_sl.row_glow[v], 0.0f, 1.0f);

            float cy = first_cy + static_cast<float>(v) * row_step;
            g_sl.row_rects[v] = {
                row_x0 / disp_w,
                (cy - row_step * 0.47f) / disp_h,
                row_x1 / disp_w,
                (cy + row_step * 0.47f) / disp_h,
            };

            float row_fade = 1.0f;
            if (v == 5) row_fade = 0.78f + 0.22f * g;
            else if (v == 6) row_fade = 0.54f + 0.46f * g;
            float a_mul = ui_fade * row_fade * list_dim;

            if (g > 0.005f) {
                float streak_a = ui_fade * list_dim * g * pulse;
                draw_smooth_radial_glow(dl, glow_cx, cy, glow_hw, glow_hh,
                                        178, 66, 48, static_cast<int>(158.0f * streak_a));
                draw_smooth_radial_glow(dl, glow_cx, cy, glow_hw * 0.86f, glow_hh * 0.46f,
                                        242, 186, 158, static_cast<int>(82.0f * streak_a));
                draw_smooth_radial_glow(dl, glow_cx, cy, glow_hw * 1.02f, 4.5f * scale,
                                        255, 226, 206, static_cast<int>(76.0f * streak_a));
            }

            float br, bg_c, bb, ba;
            if (sl.kind == SL_SLOT_VALID) {
                br = 204.0f + (255.0f - 204.0f) * g;
                bg_c = 196.0f + (251.0f - 196.0f) * g;
                bb = 186.0f + (244.0f - 186.0f) * g;
                ba = 218.0f + (255.0f - 218.0f) * g;
            } else if (sl.kind == SL_SLOT_DAMAGED) {
                br = 204.0f + (248.0f - 204.0f) * g;
                bg_c = 104.0f + (152.0f - 104.0f) * g;
                bb = 94.0f  + (138.0f - 94.0f)  * g;
                ba = 205.0f + (255.0f - 205.0f) * g;
            } else {
                br = 152.0f + (236.0f - 152.0f) * g;
                bg_c = 144.0f + (226.0f - 144.0f) * g;
                bb = 136.0f + (214.0f - 136.0f) * g;
                ba = 182.0f + (246.0f - 182.0f) * g;
            }
            ImU32 col = IM_COL32(static_cast<int>(br), static_cast<int>(bg_c), static_cast<int>(bb),
                                 static_cast<int>(ba * a_mul));
            ImU32 shd = IM_COL32(0, 0, 0, static_cast<int>((196.0f + 46.0f * g) * a_mul));

            char num_buf[8];
            snprintf(num_buf, sizeof(num_buf), "%02d", slot_idx);
            draw_tracked_text_left(dl, serif, row_sz, num_x, cy - row_sz * 0.52f, row_track,
                                   col, shd, 1.8f * scale, num_buf);

            float time_w = 0.0f;
            if (sl.kind == SL_SLOT_VALID && sl.playtime[0]) {
                time_w = measure_tracked_text_utf8(serif, row_sz, row_track, sl.playtime);
                draw_tracked_text_left(dl, serif, row_sz, time_right_x - time_w, cy - row_sz * 0.52f, row_track,
                                       col, shd, 1.8f * scale, sl.playtime);
            }

            float max_loc_w = (time_w > 0.0f)
                ? (time_right_x - time_w - loc_x - 20.0f * scale)
                : (time_right_x - loc_x);
            char loc_disp[112];
            sl_ellipsize_text(serif, row_sz, row_track, max_loc_w, sl.location, loc_disp, sizeof(loc_disp));
            draw_tracked_text_left(dl, serif, row_sz, loc_x, cy - row_sz * 0.52f, row_track,
                                   col, shd, 1.8f * scale, loc_disp);
        }

        const float sb_y0 = first_cy - row_step * 0.56f;
        const float sb_y1 = first_cy + static_cast<float>(kSlVisibleRows - 1) * row_step + row_step * 0.56f;
        const float sb_h  = sb_y1 - sb_y0;
        const float sb_a  = ui_fade * list_dim;
        g_sl.sb_rect = {
            (sb_x - 18.0f * scale) / disp_w,
            sb_y0 / disp_h,
            (sb_x + 18.0f * scale) / disp_w,
            sb_y1 / disp_h,
        };

        dl->AddLine(ImVec2(sb_x, sb_y0), ImVec2(sb_x, sb_y1),
                    IM_COL32(210, 198, 186, static_cast<int>(64.0f * sb_a)), std::max(1.2f, 1.5f * scale));

        float max_top = static_cast<float>(kSlMaxSlots - kSlVisibleRows);
        float thumb_frac = static_cast<float>(kSlVisibleRows) / static_cast<float>(kSlMaxSlots);
        float thumb_h = std::max(sb_h * thumb_frac, 44.0f * scale);
        float frac = clamp_f((g_sl.scroll_vis - 1.0f) / std::max(max_top, 1.0f), 0.0f, 1.0f);
        float ty0 = sb_y0 + frac * (sb_h - thumb_h);
        float ty1 = ty0 + thumb_h;
        float tw  = (g_sl.sb_dragging ? 2.4f : 1.75f) * scale;
        int thumb_alpha = static_cast<int>((g_sl.sb_dragging ? 245.0f : 196.0f) * sb_a);
        dl->AddRectFilled(ImVec2(sb_x - tw, ty0), ImVec2(sb_x + tw, ty1),
                          IM_COL32(236, 226, 212, thumb_alpha), tw);
    }

    {
        int sel = std::clamp(g_sl.cur_slot, 1, kSlMaxSlots);
        const SlSlotInfo &sl = g_sl.slots[sel - 1];
        const float det_x0    = vp_x + vp_w * 0.638f;
        const float det_x1    = vp_x + vp_w * 0.918f;
        const float det_w     = det_x1 - det_x0;
        const float title_y   = vp_y + vp_h * 0.592f;
        const float row0_y    = vp_y + vp_h * 0.668f;
        const float row_gap   = vp_h * 0.049f;
        const float det_a     = ui_fade * (1.0f - 0.50f * overlay_dim);

        ImU32 col_title = IM_COL32(246, 238, 224, static_cast<int>(248.0f * det_a));
        ImU32 col_lbl   = IM_COL32(210, 200, 188, static_cast<int>(222.0f * det_a));
        ImU32 col_val   = IM_COL32(242, 234, 220, static_cast<int>(242.0f * det_a));
        ImU32 col_shd   = IM_COL32(0, 0, 0, static_cast<int>(225.0f * det_a));

        if (sl.kind == SL_SLOT_VALID) {
            float tsz = 33.5f * scale;
            float ttr = 0.7f * scale;
            float tw = measure_tracked_text_utf8(serif, tsz, ttr, sl.location);
            if (tw > det_w && tw > 1.0f) {
                tsz *= clamp_f(det_w / tw, 0.70f, 1.0f);
            }
            draw_tracked_text_left(dl, serif, tsz, det_x0, title_y, ttr, col_title, col_shd, 2.0f * scale, sl.location);

            const float dsz = 25.0f * scale;
            const float dtr = 0.5f * scale;
            char saves_buf[24];
            snprintf(saves_buf, sizeof(saves_buf), "%u", sl.saves);

            const char *labels[3] = {"Play Time", "Action / Riddle", "Saves"};
            const char *vals[3]   = {sl.playtime, sl.diff_str, saves_buf};
            for (int r = 0; r < 3; r++) {
                float ry = row0_y + static_cast<float>(r) * row_gap;
                draw_tracked_text_left(dl, serif, dsz, det_x0, ry, dtr, col_lbl, col_shd, 1.6f * scale, labels[r]);
                float vw = measure_tracked_text_utf8(serif, dsz, dtr, vals[r]);
                draw_tracked_text_left(dl, serif, dsz, det_x1 - vw, ry, dtr, col_val, col_shd, 1.6f * scale, vals[r]);
            }
        } else if (sl.kind == SL_SLOT_DAMAGED) {
            draw_tracked_text_left(dl, serif, 32.0f * scale, det_x0, title_y, 0.7f * scale,
                                   IM_COL32(236, 128, 112, static_cast<int>(244.0f * det_a)),
                                   col_shd, 2.0f * scale, sl.location);
            const char *sub = g_sl.save_mode
                ? "This file is damaged and may be overwritten or deleted."
                : "This save file is damaged and cannot be loaded.";
            dl->AddText(serif, 22.0f * scale, ImVec2(det_x0 + 1.5f * scale, row0_y + 1.5f * scale), col_shd, sub, nullptr, det_w);
            dl->AddText(serif, 22.0f * scale, ImVec2(det_x0, row0_y), col_lbl, sub, nullptr, det_w);
        } else {
            char empty_hdr[32];
            snprintf(empty_hdr, sizeof(empty_hdr), "Slot %02d  —  Empty", sel);
            draw_tracked_text_left(dl, serif, 31.0f * scale, det_x0, title_y, 0.7f * scale,
                                   IM_COL32(204, 194, 182, static_cast<int>(224.0f * det_a)),
                                   col_shd, 2.0f * scale, empty_hdr);
            const char *sub = g_sl.save_mode
                ? "Select this empty slot to save your progress."
                : "No save data recorded in this slot.";
            dl->AddText(serif, 22.0f * scale, ImVec2(det_x0 + 1.5f * scale, row0_y + 1.5f * scale), col_shd, sub, nullptr, det_w);
            dl->AddText(serif, 22.0f * scale, ImVec2(det_x0, row0_y),
                        IM_COL32(182, 172, 160, static_cast<int>(205.0f * det_a)), sub, nullptr, det_w);
        }
    }

    g_sl.prompt_act_rect = {0, 0, 0, 0};
    g_sl.prompt_del_rect = {0, 0, 0, 0};
    g_sl.prompt_bak_rect = {0, 0, 0, 0};
    if (ui_fade > 0.01f && overlay_dim < 0.85f) {
        const float bar_cy     = vp_y + vp_h * 0.942f;
        const float right_edge = vp_x + vp_w * 0.946f;
        const float gap        = 28.0f * scale;
        const float p_alpha    = ui_fade * (1.0f - overlay_dim);

        int sel = std::clamp(g_sl.cur_slot, 1, kSlMaxSlots);
        const SlSlotInfo &sl = g_sl.slots[sel - 1];
        const char *act_lbl = g_sl.save_mode ? "Save" : "Load";
        const bool can_act  = g_sl.save_mode || (sl.kind == SL_SLOT_VALID);
        const bool show_del = g_sl.delete_allowed && (sl.kind != SL_SLOT_EMPTY);

        float w_act = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, act_lbl);
        float w_del = show_del ? measure_role_prompt(sans, serif, scale, PROMPT_ROLE_RESET, "Delete") : 0.0f;
        float w_bak = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, "Back");

        float total = w_act + gap + w_bak + (show_del ? (w_del + gap) : 0.0f);
        float nx = right_edge - total;
        float hit_hy = 18.0f * scale;

        float x0 = nx;
        draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, can_act ? p_alpha : (p_alpha * 0.45f),
                         PROMPT_ROLE_CONFIRM, act_lbl, &nx);
        g_sl.prompt_act_rect = {(x0 - 8.0f * scale) / disp_w, (bar_cy - hit_hy) / disp_h,
                                (nx + 8.0f * scale) / disp_w, (bar_cy + hit_hy) / disp_h};
        nx += gap;

        if (show_del) {
            x0 = nx;
            draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, p_alpha, PROMPT_ROLE_RESET, "Delete", &nx);
            g_sl.prompt_del_rect = {(x0 - 8.0f * scale) / disp_w, (bar_cy - hit_hy) / disp_h,
                                    (nx + 8.0f * scale) / disp_w, (bar_cy + hit_hy) / disp_h};
            nx += gap;
        }

        x0 = nx;
        draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, p_alpha, PROMPT_ROLE_CANCEL, "Back", &nx);
        g_sl.prompt_bak_rect = {(x0 - 8.0f * scale) / disp_w, (bar_cy - hit_hy) / disp_h,
                                (nx + 8.0f * scale) / disp_w, (bar_cy + hit_hy) / disp_h};
    }

    g_sl.yn_rects[0] = {0, 0, 0, 0};
    g_sl.yn_rects[1] = {0, 0, 0, 0};
    if (g_sl.modal_fade > 0.01f) {
        const float mf = clamp_f(g_sl.modal_fade, 0.0f, 1.0f);
        const float mcx = vp_x + vp_w * 0.50f;
        const float mcy = vp_y + vp_h * 0.49f;

        dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                          IM_COL32(4, 2, 2, static_cast<int>(168.0f * mf)));
        draw_smooth_radial_glow(dl, mcx, mcy, vp_w * 0.34f, vp_h * 0.26f,
                                10, 4, 4, static_cast<int>(220.0f * mf));
        draw_smooth_radial_glow(dl, mcx, mcy, vp_w * 0.24f, vp_h * 0.14f,
                                128, 32, 24, static_cast<int>(54.0f * mf * pulse));

        const float q_sz    = 31.0f * scale;
        const float q_track = 0.8f * scale;
        const float q_step  = 42.0f * scale;
        int n_lines = std::clamp(g_sl.confirm_line_count, 1, 3);
        float block_y0 = mcy - 54.0f * scale - static_cast<float>(n_lines - 1) * q_step * 0.5f;
        for (int i = 0; i < n_lines; i++) {
            draw_tracked_text_centered(dl, serif, q_sz, mcx, block_y0 + static_cast<float>(i) * q_step, q_track,
                                       IM_COL32(246, 238, 224, static_cast<int>(252.0f * mf)),
                                       IM_COL32(0, 0, 0, static_cast<int>(230.0f * mf)),
                                       2.0f * scale, g_sl.confirm_lines[i]);
        }

        const float btn_cy  = mcy + 62.0f * scale;
        const float btn_dx  = 118.0f * scale;
        const float btn_sz  = 35.0f * scale;
        const char *blbls[2] = {g_sl.yes_label, g_sl.no_label};

        for (int b = 0; b < 2; b++) {
            bool is_act = (b == 0) ? (g_sl.yn_choice == 1) : (g_sl.yn_choice == 0);
            float tgt = is_act ? 1.0f : 0.0f;
            float rate = (tgt > g_sl.yn_glow[b]) ? glow_in : glow_out;
            g_sl.yn_glow[b] += (tgt - g_sl.yn_glow[b]) * rate;
            float g = clamp_f(g_sl.yn_glow[b], 0.0f, 1.0f);

            float bx = (b == 0) ? (mcx - btn_dx) : (mcx + btn_dx);
            float bw = measure_tracked_text_utf8(serif, btn_sz, 1.2f * scale, blbls[b]);
            float hw = std::max(bw * 0.5f + 44.0f * scale, 82.0f * scale);
            float hh = 32.0f * scale;
            g_sl.yn_rects[b] = {(bx - hw) / disp_w, (btn_cy - hh) / disp_h,
                                (bx + hw) / disp_w, (btn_cy + hh) / disp_h};

            if (g > 0.005f) {
                draw_smooth_radial_glow(dl, bx, btn_cy, hw * 1.32f, 36.0f * scale,
                                        196, 54, 36, static_cast<int>(184.0f * mf * g * pulse));
                draw_smooth_radial_glow(dl, bx, btn_cy, hw * 0.85f, 18.0f * scale,
                                        248, 168, 126, static_cast<int>(82.0f * mf * g * pulse));
            }
            int tr = static_cast<int>(172.0f + (255.0f - 172.0f) * g);
            int tg = static_cast<int>(164.0f + (250.0f - 164.0f) * g);
            int tb = static_cast<int>(154.0f + (242.0f - 154.0f) * g);
            draw_tracked_text_centered(dl, serif, btn_sz, bx, btn_cy - btn_sz * 0.52f, 1.2f * scale,
                                       IM_COL32(tr, tg, tb, static_cast<int>((196.0f + 59.0f * g) * mf)),
                                       IM_COL32(0, 0, 0, static_cast<int>(230.0f * mf)),
                                       2.0f * scale, blbls[b]);
        }

        const float bar_cy     = vp_y + vp_h * 0.942f;
        const float right_edge = vp_x + vp_w * 0.946f;
        const float gap        = 28.0f * scale;
        float w_c = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, "Confirm");
        float w_b = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CANCEL, "Cancel");
        float nx  = right_edge - (w_c + gap + w_b);
        draw_role_prompt(dl, sans, serif, nx, bar_cy, scale, mf, PROMPT_ROLE_CONFIRM, "Confirm", &nx);
        draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, mf, PROMPT_ROLE_CANCEL, "Cancel", nullptr);
    }

    if (g_sl.status_fade > 0.01f && g_sl.status_line_count > 0) {
        const float sf  = clamp_f(g_sl.status_fade, 0.0f, 1.0f);
        const float mcx = vp_x + vp_w * 0.50f;
        const float mcy = vp_y + vp_h * 0.50f;
        const bool waiting_dismiss = (rt_frame - g_sl.last_status_wait_frame <= 2);

        dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                          IM_COL32(4, 2, 2, static_cast<int>(158.0f * sf)));
        draw_smooth_radial_glow(dl, mcx, mcy, vp_w * 0.34f, vp_h * 0.22f,
                                10, 4, 4, static_cast<int>(215.0f * sf));
        draw_smooth_radial_glow(dl, mcx, mcy, vp_w * 0.22f, vp_h * 0.11f,
                                168, 48, 32, static_cast<int>((waiting_dismiss ? 66.0f : 92.0f) * sf * pulse));

        const float s_sz   = 32.0f * scale;
        const float s_step = 42.0f * scale;
        int n_lines = std::clamp(g_sl.status_line_count, 1, 4);
        float y0 = mcy - static_cast<float>(n_lines) * s_step * 0.5f;
        for (int i = 0; i < n_lines; i++) {
            draw_tracked_text_centered(dl, serif, s_sz, mcx, y0 + static_cast<float>(i) * s_step, 0.9f * scale,
                                       IM_COL32(248, 240, 226, static_cast<int>(252.0f * sf)),
                                       IM_COL32(0, 0, 0, static_cast<int>(232.0f * sf)),
                                       2.0f * scale, g_sl.status_lines[i]);
        }

        if (waiting_dismiss) {
            const float bar_cy     = vp_y + vp_h * 0.942f;
            const float right_edge = vp_x + vp_w * 0.946f;
            float w_c = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, "Continue");
            draw_role_prompt(dl, sans, serif, right_edge - w_c, bar_cy, scale, sf, PROMPT_ROLE_CONFIRM, "Continue", nullptr);
        }
    }

    {
        float in_black = 1.0f - ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_sl.open_ms) * 0.001f / 0.28f, 0.0f, 1.0f));
        float out_black = g_sl.closing
            ? ease_in_out_cubic(clamp_f(static_cast<float>(now_ms - g_sl.close_ms) * 0.001f / 0.22f, 0.0f, 1.0f))
            : 0.0f;
        float native_black = 0.0f;
        float native_white = 0.0f;
        uint8_t ftype = MEM8(0x00897E38u);
        float fcurt = MEMF(0x00897E2Cu);
        if (std::isfinite(fcurt)) {
            fcurt = clamp_f(fcurt, 0.0f, 1.0f);
            if (fcurt > 0.004f && (ftype == 2u || ftype == 3u || ftype == 4u || ftype == 5u ||
                                   ftype == 10u || ftype == 11u || ftype == 12u || ftype == 13u)) {
                native_black = fcurt;
            } else if (fcurt > 0.004f && (ftype == 6u || ftype == 7u || ftype == 8u || ftype == 9u)) {
                native_white = fcurt;
            }
        }
        float total_black = std::max(native_black, std::max(in_black, out_black));
        if (total_black > 0.004f) {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                              IM_COL32(0, 0, 0, static_cast<int>(total_black * 255.0f + 0.5f)));
        } else if (native_white > 0.004f) {
            dl->AddRectFilled(ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                              IM_COL32(255, 255, 255, static_cast<int>(native_white * 255.0f + 0.5f)));
        }
    }
}

namespace {

static constexpr int kSubMaxLines   = 8;
static constexpr int kSubMaxSpans   = 8;
static constexpr int kSubMaxChoices = 6;

struct SubSpan {
    char text[192] = {};
    uint8_t color_idx = 0u;
};

struct SubLine {
    SubSpan spans[kSubMaxSpans] = {};
    int span_count = 0;
};

struct SubUiState {
    bool valid_decoded = false;
    bool parsed_for_ptr = false;
    bool has_macro = false;
    bool is_choice = false;
    bool is_yesno = false;
    bool vertical_center = false;
    uint32_t last_page_ptr = 0u;
    uint16_t last_mode = 0u;
    uint64_t last_content_hash = 0ull;

    SubLine lines[kSubMaxLines] = {};
    int line_count = 0;

    char choice_labels[kSubMaxChoices][160] = {};
    int choice_count = 0;
    int sel_choice = 0;
    float choice_glow[kSubMaxChoices] = {};
    NormRect choice_rects[kSubMaxChoices] = {};

    int last_draw_frame = -1000;
    Uint64 page_open_ms = 0u;
    Uint64 last_render_ms = 0u;
    float live_alpha = 1.0f;

    bool prev_up = false;
    bool prev_down = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_confirm = false;
    bool prev_cancel = false;
    bool prev_lmb = false;
    Uint64 last_choice_step_ms = 0u;
    Uint64 repeat_next_ms = 0u;
    bool pointer_mode = false;
    float kb_anchor_mx = -1.0f;
    float kb_anchor_my = -1.0f;
    int hover_choice = -1;
};

static SubUiState g_sub;

static bool sub_fullscreen_menu_covering(void) {
    return modern_pause_menu_active() ||
           (modern_inventory_active() && !g_inv.is_examine) ||
           modern_options_active() || modern_title_active() ||
           modern_saveload_active() || modern_boot_splash_active();
}

static void sub_play_sfx(uint32_t sfx_id) {
    InvGuestGuard guard;
    uint32_t a[3] = {sfx_id, 0x3F800000u, 0u};
    guest_call(0x0046CD50u, 3, a, 0);
}

static void sub_call_void(uint32_t fn_va) {
    InvGuestGuard guard;
    guest_call(fn_va, 0, nullptr, 0);
}

static ImU32 sub_color_for_idx(uint8_t idx, float alpha) {
    int a = static_cast<int>(clamp_f(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
    switch (idx) {
    case 0:  return IM_COL32(246, 241, 232, a);
    case 1:  return IM_COL32(204, 212, 236, a);
    case 2:  return IM_COL32(236, 108, 98,  a);
    case 3:  return IM_COL32(150, 224, 156, a);
    case 4:  return IM_COL32(242, 212, 134, a);
    case 5:  return IM_COL32(152, 224, 234, a);
    case 6:  return IM_COL32(224, 152, 224, a);
    case 7:  return IM_COL32(162, 184, 238, a);
    case 8:  return IM_COL32(218, 98,  88,  a);
    case 9:  return IM_COL32(174, 166, 158, a);
    case 10: return IM_COL32(255, 252, 246, a);
    case 11: return IM_COL32(244, 92,  82,  a);
    case 12: return IM_COL32(204, 174, 232, a);
    case 13: return IM_COL32(160, 232, 172, a);
    case 14: return IM_COL32(248, 232, 140, a);
    case 15: return IM_COL32(144, 224, 236, a);
    default: return IM_COL32(246, 241, 232, a);
    }
}

static const char *sub_utf8_next(const char *p) {
    uint8_t c = static_cast<uint8_t>(*p);
    if ((c & 0x80u) == 0u) return p + 1;
    if ((c & 0xE0u) == 0xC0u && p[1]) return p + 2;
    if ((c & 0xF0u) == 0xE0u && p[1] && p[2]) return p + 3;
    if ((c & 0xF8u) == 0xF0u && p[1] && p[2] && p[3]) return p + 4;
    return p + 1;
}

static float sub_measure_utf8(ImFont *font, float sz, float track, const char *text) {
    if (!font || !text || !*text) return 0.0f;
    float w = 0.0f;
    int n = 0;
    for (const char *p = text; *p; ) {
        const char *nx = sub_utf8_next(p);
        ImVec2 csz = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, p, nx);
        w += csz.x;
        n++;
        p = nx;
    }
    if (n > 1) w += track * static_cast<float>(n - 1);
    return w;
}

static float sub_measure_line(ImFont *font, float sz, float track, const SubLine &ln) {
    float total = 0.0f;
    int glyphs = 0;
    for (int s = 0; s < ln.span_count; s++) {
        const char *p = ln.spans[s].text;
        while (*p) {
            const char *nx = sub_utf8_next(p);
            ImVec2 csz = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, p, nx);
            total += csz.x;
            glyphs++;
            p = nx;
        }
    }
    if (glyphs > 1) total += track * static_cast<float>(glyphs - 1);
    return total;
}

static void sub_draw_line_centered(ImDrawList *dl, ImFont *font, float sz,
                                   float cx, float top_y, float track,
                                   float alpha, float shd_off, const SubLine &ln) {
    if (!font || ln.span_count <= 0) return;
    float total_w = sub_measure_line(font, sz, track, ln);
    float x = floorf(cx - total_w * 0.5f + 0.5f);
    float y = floorf(top_y + 0.5f);
    ImU32 shd_main = IM_COL32(0, 0, 0, static_cast<int>(232.0f * alpha));
    ImU32 shd_soft = IM_COL32(0, 0, 0, static_cast<int>(138.0f * alpha));

    for (int s = 0; s < ln.span_count; s++) {
        ImU32 col = sub_color_for_idx(ln.spans[s].color_idx, alpha);
        const char *p = ln.spans[s].text;
        while (*p) {
            const char *nx = sub_utf8_next(p);
            ImVec2 csz = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, p, nx);
            dl->AddText(font, sz, ImVec2(x + shd_off, y + shd_off * 1.18f), shd_main, p, nx);
            dl->AddText(font, sz, ImVec2(x - shd_off * 0.45f, y + shd_off * 0.55f), shd_soft, p, nx);
            dl->AddText(font, sz, ImVec2(x, y), col, p, nx);
            x += csz.x + track;
            p = nx;
        }
    }
}

static void sub_draw_utf8_centered(ImDrawList *dl, ImFont *font, float sz,
                                   float cx, float top_y, float track,
                                   ImU32 col, ImU32 shd_main, float shd_off,
                                   const char *text) {
    if (!font || !text || !*text) return;
    float total_w = sub_measure_utf8(font, sz, track, text);
    float x = floorf(cx - total_w * 0.5f + 0.5f);
    float y = floorf(top_y + 0.5f);
    ImU32 shd_soft = (shd_main & 0x00FFFFFFu) | (((shd_main >> 24) / 2u) << 24);
    for (const char *p = text; *p; ) {
        const char *nx = sub_utf8_next(p);
        ImVec2 csz = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, p, nx);
        if ((shd_main >> 24) != 0u) {
            dl->AddText(font, sz, ImVec2(x + shd_off, y + shd_off * 1.18f), shd_main, p, nx);
            dl->AddText(font, sz, ImVec2(x - shd_off * 0.45f, y + shd_off * 0.55f), shd_soft, p, nx);
        }
        dl->AddText(font, sz, ImVec2(x, y), col, p, nx);
        x += csz.x + track;
        p = nx;
    }
}

static void sub_trim_cstr(char *s) {
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    size_t lead = 0;
    while (s[lead] == ' ' || s[lead] == '\t') lead++;
    if (lead > 0) memmove(s, s + lead, len - lead + 1);
}

static bool sub_line_has_nonspace(const SubLine &ln) {
    for (int s = 0; s < ln.span_count; s++) {
        for (const char *p = ln.spans[s].text; *p; p++) {
            if (*p != ' ' && *p != '\t') return true;
        }
    }
    return false;
}

static void sub_append_char_to_line(SubLine &ln, uint8_t color_idx, char c) {
    if (ln.span_count <= 0 || ln.spans[ln.span_count - 1].color_idx != color_idx) {
        if (ln.span_count >= kSubMaxSpans) return;
        SubSpan &sp = ln.spans[ln.span_count++];
        sp.text[0] = '\0';
        sp.color_idx = color_idx;
    }
    SubSpan &sp = ln.spans[ln.span_count - 1];
    size_t len = strlen(sp.text);
    if (len + 2 < sizeof(sp.text)) {
        sp.text[len] = c;
        sp.text[len + 1] = '\0';
    }
}

static void sub_append_utf8_latin1(SubLine &ln, uint8_t color_idx, uint8_t ch) {
    if (ch < 0x80u) {
        sub_append_char_to_line(ln, color_idx, static_cast<char>(ch));
    } else {
        sub_append_char_to_line(ln, color_idx, static_cast<char>(0xC0u | (ch >> 6)));
        sub_append_char_to_line(ln, color_idx, static_cast<char>(0x80u | (ch & 0x3Fu)));
    }
}

static void sub_append_utf8_to_buf(char *buf, size_t cap, uint8_t ch) {
    size_t len = strlen(buf);
    if (ch < 0x80u) {
        if (len + 2 < cap) {
            buf[len] = static_cast<char>(ch);
            buf[len + 1] = '\0';
        }
    } else {
        if (len + 3 < cap) {
            buf[len]     = static_cast<char>(0xC0u | (ch >> 6));
            buf[len + 1] = static_cast<char>(0x80u | (ch & 0x3Fu));
            buf[len + 2] = '\0';
        }
    }
}

static uint64_t sub_hash_page_prefix(uint32_t p) {
    if (!valid_guest_ptr(p)) return 0ull;
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0u; i < 64u; i++) {
        uint32_t addr = p + i * 2u;
        if (!valid_guest_ptr(addr)) break;
        uint16_t w = MEM16(addr);
        h = (h ^ static_cast<uint64_t>(w)) * 1099511628211ULL;
        if (w == 0xFFFFu) break;
    }
    return h ? h : 1ull;
}

static bool sub_parse_current_page(bool force) {
    uint32_t p = MEM32(0x070CA1C0u);
    uint16_t mode = MEM16(0x070C9390u);
    uint16_t raw_choices = MEM16(0x070C9CB8u);
    Uint64 now_ms = SDL_GetTicks();
    uint64_t content_hash = sub_hash_page_prefix(p);

    bool ptr_changed = force || (p != g_sub.last_page_ptr) || (mode != g_sub.last_mode) ||
                       (content_hash != g_sub.last_content_hash) ||
                       (!g_sub.valid_decoded) || (rt_frame - g_sub.last_draw_frame > 6);
    if (!ptr_changed && g_sub.parsed_for_ptr && !g_sub.has_macro) {
        return g_sub.valid_decoded;
    }

    bool visual_change = (p != g_sub.last_page_ptr) || (content_hash != g_sub.last_content_hash) ||
                         (rt_frame - g_sub.last_draw_frame > 6);

    g_sub.last_page_ptr = p;
    g_sub.last_mode = mode;
    g_sub.last_content_hash = content_hash;
    g_sub.parsed_for_ptr = true;
    g_sub.has_macro = false;
    g_sub.valid_decoded = false;
    g_sub.line_count = 0;
    g_sub.choice_count = 0;
    g_sub.is_choice = (mode == 4u);
    g_sub.is_yesno = false;
    g_sub.vertical_center = ((MEM32(0x070C9378u) & 0x400u) != 0u) ||
                            (MEM32(0x070CA834u) != 0u) ||
                            (MEM32(0x00BCC660u) <= 1u);
    for (int i = 0; i < kSubMaxLines; i++) g_sub.lines[i].span_count = 0;
    for (int i = 0; i < kSubMaxChoices; i++) g_sub.choice_labels[i][0] = '\0';

    if (visual_change) {
        g_sub.page_open_ms = now_ms;
        g_sub.hover_choice = -1;
        g_sub.pointer_mode = false;
        memset(g_sub.choice_glow, 0, sizeof(g_sub.choice_glow));
        int sel = std::clamp<int>(static_cast<int>(MEM16(0x070C9CBAu)), 0, kSubMaxChoices - 1);
        g_sub.choice_glow[sel] = 1.0f;
    }

    if (!valid_guest_ptr(p) || mode == 5u) return false;

    bool byte_mode = false;
    uint32_t saved_p = 0u;
    bool saved_byte_mode = false;
    bool in_macro = false;
    uint8_t cur_color = 0u;

    int cur_line = 0;
    int choice_idx = -1;
    bool saw_yesno_tag = false;
    bool saw_unsupported_glyph = false;

    for (int guard = 0; guard < 1536; guard++) {
        if (!valid_guest_ptr(p)) break;
        uint16_t g = 0u;
        if (byte_mode) {
            uint8_t b = MEM8(p++);
            if (b == 0xE0u) {
                uint8_t lo = MEM8(p++);
                uint8_t hi = MEM8(p++);
                g = static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
            } else if (b > 0xE0u) {
                uint8_t lo = MEM8(p++);
                g = static_cast<uint16_t>((static_cast<uint16_t>(b) << 8) | lo);
            } else {
                g = b;
            }
        } else {
            g = MEM16(p);
            p += 2u;
        }

        if (g == 0xFFFFu) {
            if (in_macro) {
                p = saved_p;
                byte_mode = saved_byte_mode;
                in_macro = false;
                continue;
            }
            break;
        }
        if (g == 0x8000u) {
            byte_mode = true;
            continue;
        }
        if (g >= 0xFFE0u && g <= 0xFFE9u && !in_macro) {
            g_sub.has_macro = true;
            saved_p = p;
            saved_byte_mode = byte_mode;
            in_macro = true;
            p = 0x070C9CBEu + static_cast<uint32_t>(g - 0xFFE0u) * 128u;
            byte_mode = false;
            continue;
        }
        if (g >= 0xFF00u && g < 0xFF64u) {
            cur_color = static_cast<uint8_t>(g - 0xFF00u);
            continue;
        }
        if (g == 0xFFF6u || g == 0xFFF5u) {
            saw_yesno_tag = true;
            continue;
        }
        if (g == 0xFFF9u) {
            if (choice_idx < 0) choice_idx = 0;
            else choice_idx++;
            continue;
        }
        if (g == 0xFFFDu) {
            if (choice_idx >= 0) {
                if (choice_idx < kSubMaxChoices) {
                    size_t cl = strlen(g_sub.choice_labels[choice_idx]);
                    if (cl > 0 && g_sub.choice_labels[choice_idx][cl - 1] != ' ') {
                        sub_append_utf8_to_buf(g_sub.choice_labels[choice_idx], sizeof(g_sub.choice_labels[0]), ' ');
                    }
                }
            } else if (cur_line + 1 < kSubMaxLines) {
                cur_line++;
            }
            continue;
        }
        if (g == 0xFFFEu || g == 0x0000u) {
            if (choice_idx >= 0) {
                if (choice_idx < kSubMaxChoices) {
                    sub_append_utf8_to_buf(g_sub.choice_labels[choice_idx], sizeof(g_sub.choice_labels[0]), ' ');
                }
            } else if (cur_line < kSubMaxLines) {
                sub_append_char_to_line(g_sub.lines[cur_line], cur_color, ' ');
            }
            continue;
        }
        if (g >= 0x7FFFu) {
            continue;
        }
        if (g >= 0x00E0u) {
            uint8_t cur_lang = MEM8(0x070E66B1u) & 7u;
            if (cur_lang == 0u || cur_lang == 6u || cur_lang == 7u) {
                saw_unsupported_glyph = true;
                break;
            }
            continue;
        }
        uint8_t ch = static_cast<uint8_t>(g + 0x20u);
        if (choice_idx >= 0) {
            if (choice_idx < kSubMaxChoices) {
                sub_append_utf8_to_buf(g_sub.choice_labels[choice_idx], sizeof(g_sub.choice_labels[0]), ch);
            }
        } else if (cur_line < kSubMaxLines) {
            sub_append_utf8_latin1(g_sub.lines[cur_line], cur_color, ch);
        }
    }

    if (saw_unsupported_glyph) return false;

    int raw_lines = std::min(cur_line + 1, kSubMaxLines);
    int out_lines = 0;
    for (int i = 0; i < raw_lines; i++) {
        SubLine &ln = g_sub.lines[i];
        if (!sub_line_has_nonspace(ln)) continue;
        if (ln.span_count > 0) {
            char *first = ln.spans[0].text;
            size_t lead = 0;
            while (first[lead] == ' ') lead++;
            if (lead > 0) memmove(first, first + lead, strlen(first + lead) + 1);
            char *last = ln.spans[ln.span_count - 1].text;
            size_t len = strlen(last);
            while (len > 0 && last[len - 1] == ' ') last[--len] = '\0';
        }
        if (out_lines != i) g_sub.lines[out_lines] = ln;
        out_lines++;
    }
    g_sub.line_count = out_lines;

    if (mode == 4u) {
        if (raw_choices == 0xFFFFu || saw_yesno_tag) {
            g_sub.is_choice = true;
            g_sub.is_yesno = true;
            g_sub.choice_count = 2;
            uint32_t sys_tbl = 0u;
            {
                InvGuestGuard guard;
                sys_tbl = guest_call(0x004968F0u, 0, nullptr, 0);
            }
            if (!decode_sh3_mes_string(sys_tbl, 0x13u, g_sub.choice_labels[0], sizeof(g_sub.choice_labels[0]), true)) {
                snprintf(g_sub.choice_labels[0], sizeof(g_sub.choice_labels[0]), "Yes");
            }
            if (!decode_sh3_mes_string(sys_tbl, 0x14u, g_sub.choice_labels[1], sizeof(g_sub.choice_labels[1]), true)) {
                snprintf(g_sub.choice_labels[1], sizeof(g_sub.choice_labels[1]), "No");
            }
            sub_trim_cstr(g_sub.choice_labels[0]);
            sub_trim_cstr(g_sub.choice_labels[1]);
            if (!g_sub.choice_labels[0][0] || strlen(g_sub.choice_labels[0]) > 20u) {
                snprintf(g_sub.choice_labels[0], sizeof(g_sub.choice_labels[0]), "Yes");
            }
            if (!g_sub.choice_labels[1][0] || strlen(g_sub.choice_labels[1]) > 20u) {
                snprintf(g_sub.choice_labels[1], sizeof(g_sub.choice_labels[1]), "No");
            }
        } else if (raw_choices > 0u && raw_choices <= static_cast<uint16_t>(kSubMaxChoices)) {
            g_sub.is_choice = true;
            g_sub.is_yesno = false;
            g_sub.choice_count = static_cast<int>(raw_choices);
            for (int c = 0; c < g_sub.choice_count; c++) {
                sub_trim_cstr(g_sub.choice_labels[c]);
                if (!g_sub.choice_labels[c][0]) {
                    return false;
                }
            }
        } else {
            return false;
        }
    }

    if (g_sub.line_count <= 0 && (!g_sub.is_choice || g_sub.choice_count <= 0)) {
        return false;
    }

    g_sub.valid_decoded = true;
    return true;
}

static uint8_t g_stage_mes_buf[0xA000u];
static uint32_t g_stage_mes_id = 0u;
static uint32_t g_stage_mes_lang = 0u;
static uint64_t g_stage_mes_hdr_hash = 0ull;
static bool g_stage_mes_valid = false;

static uint64_t stage_mes_buf_hash(void) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = reinterpret_cast<const uint8_t *>(GPTR(0x00B577F0u));
    for (uint32_t i = 0u; i < 256u; i++) {
        h = (h ^ static_cast<uint64_t>(p[i])) * 1099511628211ULL;
    }
    return h ? h : 1ull;
}

static bool stage_mes_guest_io_idle(void) {
    uint32_t lh = MEM32(0x00B617F0u);
    if (lh < 2u) return true;
    InvGuestGuard guard;
    uint32_t pa[2] = {lh, 0u};
    return guest_call(0x005FF1C0u, 2, pa, 0) != 0u;
}

static void stage_mes_commit_snapshot(uint32_t id, uint32_t lang) {
    if (!g_xbox_mem_offset || id < 8u || id > 46u) return;
    uint16_t cnt = MEM16(0x00B577F0u);
    if (cnt == 0u || cnt >= 4096u) return;
    memcpy(g_stage_mes_buf, GPTR(0x00B577F0u), sizeof(g_stage_mes_buf));
    g_stage_mes_id = id;
    g_stage_mes_lang = lang;
    g_stage_mes_hdr_hash = stage_mes_buf_hash();
    g_stage_mes_valid = true;
}

}

void modern_stage_mes_guard_tick(bool force_restore) {
    if (!g_xbox_mem_offset) return;

    uint32_t top_state = MEM32(0x00BCC660u);
    if (top_state <= 1u || modern_title_active()) {
        g_stage_mes_valid = false;
        g_stage_mes_hdr_hash = 0ull;
        return;
    }

    uint32_t stage_idx = 0u;
    {
        InvGuestGuard guard;
        stage_idx = guest_call(0x0060C590u, 0, nullptr, 0) & 0xFFu;
    }
    if (stage_idx > 47u) return;
    int16_t exp_i16 = static_cast<int16_t>(MEM16(0x006BDCD0u + stage_idx * 2u));
    if (exp_i16 < 8 || exp_i16 > 46) return;

    uint32_t exp_id = static_cast<uint32_t>(exp_i16);
    uint32_t want_lang = static_cast<uint32_t>(MEM8(0x070E66B1u) & 7u);
    uint32_t cur_id = MEM32(0x00B577E8u);
    uint32_t cur_lang = MEM32(0x00B617F8u);

    if (cur_id == exp_id && cur_lang == want_lang) {
        if (stage_mes_guest_io_idle()) {
            uint64_t hh = stage_mes_buf_hash();
            if (!g_stage_mes_valid || g_stage_mes_id != cur_id ||
                g_stage_mes_lang != cur_lang || g_stage_mes_hdr_hash != hh) {
                stage_mes_commit_snapshot(cur_id, cur_lang);
            }
        } else if (force_restore) {
            uint32_t lh = MEM32(0x00B617F0u);
            if (lh >= 2u) {
                InvGuestGuard guard;
                uint32_t wa[2] = {lh, 0u};
                guest_call(0x005FF210u, 2, wa, 0);
            }
            stage_mes_commit_snapshot(cur_id, cur_lang);
        }
        return;
    }

    if (!force_restore) {
        if (top_state != 5u) return;
        if (modern_options_active() || modern_saveload_active() ||
            modern_title_active() || modern_boot_splash_active()) return;
        if (!g_sh3_config.modern_mode && MEM8(0x00BCC218u) != 0u) return;
    }

    if (!stage_mes_guest_io_idle()) {
        uint32_t lh = MEM32(0x00B617F0u);
        if (lh >= 2u) {
            InvGuestGuard guard;
            uint32_t wa[2] = {lh, 0u};
            guest_call(0x005FF210u, 2, wa, 0);
        }
    }

    if (g_stage_mes_valid && g_stage_mes_id == exp_id && g_stage_mes_lang == want_lang) {
        memcpy(GPTR(0x00B577F0u), g_stage_mes_buf, sizeof(g_stage_mes_buf));
        MEM32(0x00B577E8u) = exp_id;
        MEM32(0x00B617F8u) = want_lang;
        g_sub.parsed_for_ptr = false;
        g_sub.valid_decoded = false;
        g_sub.last_content_hash = 0ull;
        return;
    }

    uint32_t name_va = MEM32(0x006BDBF0u + exp_id * 4u);
    uint32_t lang_va = MEM32(0x006BDCACu + want_lang * 4u);
    if (!valid_guest_ptr(name_va) || !valid_guest_ptr(lang_va)) return;

    snprintf(reinterpret_cast<char *>(GPTR(0x00B6B808u)), 128, "data/msg/%s_%s_msg.mes",
             reinterpret_cast<const char *>(GPTR(name_va)),
             reinterpret_cast<const char *>(GPTR(lang_va)));
    uint32_t handle = 0u;
    {
        InvGuestGuard guard;
        uint32_t fm = (want_lang == 6u) ? 0u : ((want_lang == 7u) ? 2u : 1u);
        guest_call(0x005FD9D0u, 1, &fm, 0);
        uint32_t la[3] = {0x00B6B808u, 0u, 0x00B577F0u};
        handle = guest_call(0x005FF280u, 3, la, 0);
        if (handle >= 2u) {
            uint32_t wa[2] = {handle, 0u};
            guest_call(0x005FF210u, 2, wa, 0);
        }
    }
    if (handle != 0u) {
        MEM32(0x00B617F0u) = handle;
        MEM32(0x00B577E8u) = exp_id;
        MEM32(0x00B617F8u) = want_lang;
        stage_mes_commit_snapshot(exp_id, want_lang);
        g_sub.parsed_for_ptr = false;
        g_sub.valid_decoded = false;
        g_sub.last_content_hash = 0ull;
    }
}

bool modern_choice_prompt_active(void) {
    if (!g_sh3_config.modern_mode || !g_xbox_mem_offset) return false;
    if (sub_fullscreen_menu_covering()) return false;
    if (MEM32(0x070C9350u) == 0u) return false;
    if ((MEM8(0x070C9378u) & 8u) != 0u) return false;
    return (MEM16(0x070C9390u) == 4u);
}

bool modern_subtitle_active(void) {
    if (!g_sh3_config.modern_mode || !g_xbox_mem_offset) return false;
    if (sub_fullscreen_menu_covering()) return false;
    if (!g_sub.valid_decoded) return false;
    if (rt_frame - g_sub.last_draw_frame > 2) return false;
    if (MEM32(0x070C9350u) == 0u) return false;
    if ((MEM8(0x070C9378u) & 8u) != 0u) return false;
    if (MEM16(0x070C9C98u) == 0u && MEM16(0x070C9C9Au) == 0u) return false;
    uint16_t mode = MEM16(0x070C9390u);
    return (mode != 5u);
}

void modern_subtitle_on_page_loaded(void) {
    if (!g_sh3_config.modern_mode) {
        g_sub.valid_decoded = false;
        g_sub.parsed_for_ptr = false;
        g_sub.last_content_hash = 0ull;
        return;
    }
    sub_parse_current_page(true);
}

bool modern_subtitle_should_suppress_vanilla(void) {
    if (!g_sh3_config.modern_mode || !g_xbox_mem_offset) return false;
    if (sub_fullscreen_menu_covering()) return true;
    if (MEM32(0x070C9350u) == 0u) return false;
    if ((MEM8(0x070C9378u) & 8u) != 0u) return false;
    if (MEM16(0x070C9C98u) == 0u && MEM16(0x070C9C9Au) == 0u) return false;

    uint16_t mode = MEM16(0x070C9390u);
    uint32_t ptr  = MEM32(0x070CA1C0u);
    if (mode == 5u || !valid_guest_ptr(ptr)) {
        return false;
    }

    uint64_t chash = sub_hash_page_prefix(ptr);
    if (!g_sub.parsed_for_ptr || ptr != g_sub.last_page_ptr ||
        mode != g_sub.last_mode || chash != g_sub.last_content_hash) {
        sub_parse_current_page(false);
    }
    return g_sub.valid_decoded;
}

void modern_subtitle_mark_draw_frame(void) {
    if (sub_fullscreen_menu_covering()) return;
    g_sub.last_draw_frame = rt_frame;
    uint32_t raw_a = MEM32(0x070C9374u);
    g_sub.live_alpha = clamp_f(static_cast<float>(raw_a) / 128.0f, 0.0f, 1.0f);
    if (g_sub.is_choice && g_sub.choice_count > 0) {
        g_sub.sel_choice = std::clamp<int>(static_cast<int>(MEM16(0x070C9CBAu)), 0, g_sub.choice_count - 1);
    }
}

void modern_subtitle_input_tick(bool allow_actions) {
    if (!g_sh3_config.modern_mode || !g_xbox_mem_offset) return;

    Uint64 now_ms = SDL_GetTicks();
    uint32_t pad = dinput_pad_menu_mask();
    bool up_now      = (pad & 1u) != 0u;
    bool down_now    = (pad & 2u) != 0u;
    bool left_now    = (pad & 4u) != 0u;
    bool right_now   = (pad & 8u) != 0u;
    bool confirm_now = ((pad & 16u) != 0u) || dinput_pad_bind_down(g_sh3_config.pad_interact);
    bool cancel_now  = dinput_pad_bind_down(PAD_EAST);

    float mx = 0.0f, my = 0.0f;
    bool lmb = false, rmb = false;
    bool has_mouse = rt_get_ui_mouse_norm(&mx, &my, &lmb, &rmb);

    bool up_fresh      = up_now      && !g_sub.prev_up;
    bool down_fresh    = down_now    && !g_sub.prev_down;
    bool left_fresh    = left_now    && !g_sub.prev_left;
    bool right_fresh   = right_now   && !g_sub.prev_right;
    bool confirm_fresh = confirm_now && !g_sub.prev_confirm;
    bool cancel_fresh  = cancel_now  && !g_sub.prev_cancel;
    bool lmb_click     = has_mouse && lmb && !g_sub.prev_lmb;

    g_sub.prev_up      = up_now;
    g_sub.prev_down    = down_now;
    g_sub.prev_left    = left_now;
    g_sub.prev_right   = right_now;
    g_sub.prev_confirm = confirm_now;
    g_sub.prev_cancel  = cancel_now;
    g_sub.prev_lmb     = has_mouse ? lmb : false;

    if (!allow_actions || g_sh3_config.show_overlay || sub_fullscreen_menu_covering()) return;
    if (MEM32(0x070C9350u) == 0u || (MEM8(0x070C9378u) & 8u) != 0u) return;

    uint16_t mode = MEM16(0x070C9390u);
    if (mode == 5u) return;

    if (mode == 4u) {
        bool is_yn = (MEM16(0x070C9CB8u) == 0xFFFFu);
        int count  = is_yn ? 2 : std::clamp<int>(static_cast<int>(MEM16(0x070C9CB8u)), 1, kSubMaxChoices);
        int cur    = std::clamp<int>(static_cast<int>(MEM16(0x070C9CBAu)), 0, count - 1);

        if (is_yn) {
            bool l_trig = left_fresh  && (now_ms >= g_sub.last_choice_step_ms + 140u);
            bool r_trig = right_fresh && (now_ms >= g_sub.last_choice_step_ms + 140u);
            if (l_trig && cur != 0) {
                g_sub.last_choice_step_ms = now_ms;
                g_sub.pointer_mode = false;
                sub_call_void(0x005FA330u);
            } else if (r_trig && cur != 1) {
                g_sub.last_choice_step_ms = now_ms;
                g_sub.pointer_mode = false;
                sub_call_void(0x005FA390u);
            }
        } else {
            bool u_trig = false, d_trig = false;
            if ((up_fresh || down_fresh) && now_ms >= g_sub.last_choice_step_ms + 140u) {
                u_trig = up_fresh;
                d_trig = down_fresh;
                g_sub.last_choice_step_ms = now_ms;
                g_sub.repeat_next_ms = now_ms + 360u;
            } else if ((up_now || down_now) && !(up_fresh || down_fresh) &&
                       now_ms >= g_sub.repeat_next_ms && now_ms >= g_sub.last_choice_step_ms + 140u) {
                u_trig = up_now;
                d_trig = down_now;
                g_sub.last_choice_step_ms = now_ms;
                g_sub.repeat_next_ms = now_ms + 175u;
            }
            if (u_trig) {
                g_sub.pointer_mode = false;
                sub_call_void(0x005FA330u);
            } else if (d_trig) {
                g_sub.pointer_mode = false;
                sub_call_void(0x005FA390u);
            }
        }

        if (has_mouse && g_sub.valid_decoded && g_sub.is_choice && g_sub.choice_count == count) {
            if (g_sub.kb_anchor_mx < 0.0f) {
                g_sub.kb_anchor_mx = mx;
                g_sub.kb_anchor_my = my;
            }
            float dx = mx - g_sub.kb_anchor_mx;
            float dy = my - g_sub.kb_anchor_my;
            if (dx * dx + dy * dy > 0.000018f || lmb_click) {
                g_sub.pointer_mode = true;
                g_sub.kb_anchor_mx = mx;
                g_sub.kb_anchor_my = my;
            }
            if (g_sub.pointer_mode) {
                int hv = -1;
                for (int c = 0; c < count; c++) {
                    if (point_in_rect(mx, my, g_sub.choice_rects[c])) { hv = c; break; }
                }
                g_sub.hover_choice = hv;
                if (hv >= 0) {
                    if (hv != cur) {
                        MEM16(0x070C9CBAu) = static_cast<uint16_t>(hv);
                        g_sub.sel_choice = hv;
                        sub_play_sfx(1u);
                        cur = hv;
                    }
                    if (lmb_click && now_ms >= g_sub.page_open_ms + 140u) {
                        sub_call_void(0x005FA2C0u);
                        return;
                    }
                }
            }
        }

        if (confirm_fresh && now_ms >= g_sub.page_open_ms + 140u) {
            sub_call_void(0x005FA2C0u);
            return;
        }
        if (cancel_fresh && is_yn && now_ms >= g_sub.page_open_ms + 140u) {
            if (cur == 0) {
                sub_call_void(0x005FA390u);
            } else {
                sub_call_void(0x005FA2C0u);
            }
            return;
        }
        return;
    }

    bool skippable = ((MEM8(0x070C9390u) & 7u) != 2u) && ((MEM8(0x070C9378u) & 0x10u) == 0u);
    if (!skippable) return;

    if (confirm_fresh && now_ms >= g_sub.page_open_ms + 110u) {
        sub_call_void(0x005FA2C0u);
    } else if (cancel_fresh && now_ms >= g_sub.page_open_ms + 110u) {
        sub_call_void(0x005FA310u);
    }
}

void modern_render_subtitles(float vp_x, float vp_y, float vp_w, float vp_h) {
    if (!modern_subtitle_active()) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    ImFont *serif = d3d12_get_serif_font();
    ImFont *sans  = d3d12_get_sans_font();
    if (!serif) serif = ImGui::GetFont();
    if (!sans)  sans  = ImGui::GetFont();

    Uint64 now_ms = SDL_GetTicks();
    float dt = (g_sub.last_render_ms > 0u && now_ms >= g_sub.last_render_ms)
        ? clamp_f(static_cast<float>(now_ms - g_sub.last_render_ms) * 0.001f, 0.0005f, 0.05f)
        : (1.0f / 60.0f);
    g_sub.last_render_ms = now_ms;

    const float scale = clamp_f(vp_h / 1080.0f, 0.55f, 2.2f);
    const float t_sec = static_cast<float>(now_ms) * 0.001f;
    const float pulse = 0.92f + 0.08f * sinf(t_sec * 2.8f);
    const float glow_in  = 1.0f - expf(-12.0f * dt);
    const float glow_out = 1.0f - expf(-9.0f * dt);

    const float open_fade = 0.20f + 0.80f * ease_out_cubic(clamp_f(static_cast<float>(now_ms - g_sub.page_open_ms) * 0.001f / 0.12f, 0.0f, 1.0f));
    float scene_vis = 1.0f;
    {
        uint8_t ftype = MEM8(0x00897E38u);
        float fcurt = MEMF(0x00897E2Cu);
        if (std::isfinite(fcurt) && fcurt > 0.004f &&
            (ftype == 2u || ftype == 3u || ftype == 4u || ftype == 5u ||
             ftype == 10u || ftype == 11u || ftype == 12u || ftype == 13u)) {
            scene_vis = 1.0f - clamp_f(fcurt, 0.0f, 1.0f);
        }
    }
    const float alpha = clamp_f(g_sub.live_alpha * open_fade * scene_vis, 0.0f, 1.0f);
    if (alpha <= 0.01f) return;

    const ImGuiIO &io = ImGui::GetIO();
    const float disp_w = std::max(io.DisplaySize.x, 1.0f);
    const float disp_h = std::max(io.DisplaySize.y, 1.0f);
    const float cx = vp_x + vp_w * 0.50f;
    const bool is_boot_disclaimer = (MEM32(0x00BCC660u) <= 1u);

    if (is_boot_disclaimer) {
        uint32_t ww = 0u, wh = 0u;
        uint64_t wtex = d3d12_get_warning_bg_tex(&ww, &wh);
        if (wtex != 0ull && ww > 0u && wh > 0u) {
            dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(disp_w, disp_h), IM_COL32(0, 0, 0, 255));
            float src_asp = static_cast<float>(ww) / static_cast<float>(wh);
            float dst_asp = vp_w / vp_h;
            float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
            if (dst_asp > src_asp) {
                float keep = src_asp / dst_asp;
                v0 = (1.0f - keep) * 0.5f;
                v1 = 1.0f - v0;
            } else if (dst_asp < src_asp) {
                float keep = dst_asp / src_asp;
                u0 = (1.0f - keep) * 0.5f;
                u1 = 1.0f - u0;
            }
            int wa = static_cast<int>(clamp_f(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
            dl->AddImage(static_cast<ImTextureID>(wtex),
                         ImVec2(vp_x, vp_y), ImVec2(vp_x + vp_w, vp_y + vp_h),
                         ImVec2(u0, v0), ImVec2(u1, v1),
                         IM_COL32(255, 255, 255, wa));
        }
    }

    float body_sz = is_boot_disclaimer
        ? (39.0f * scale)
        : ((g_sub.line_count >= 5) ? (27.5f * scale) : (31.5f * scale));
    float body_track = is_boot_disclaimer ? (1.45f * scale) : (0.85f * scale);
    float max_line_w = 0.0f;
    for (int i = 0; i < g_sub.line_count; i++) {
        max_line_w = std::max(max_line_w, sub_measure_line(serif, body_sz, body_track, g_sub.lines[i]));
    }
    const float max_allowed_w = vp_w * 0.78f;
    if (max_line_w > max_allowed_w && max_line_w > 1.0f) {
        float shrink = max_allowed_w / max_line_w;
        body_sz *= shrink;
        body_track *= shrink;
        max_line_w = max_allowed_w;
    }
    const float line_step = body_sz * 1.34f;
    const float body_h = (g_sub.line_count > 0) ? (static_cast<float>(g_sub.line_count) * line_step) : 0.0f;

    if (g_sub.is_choice && g_sub.choice_count > 0) {
        int sel = std::clamp<int>(static_cast<int>(MEM16(0x070C9CBAu)), 0, g_sub.choice_count - 1);
        g_sub.sel_choice = sel;

        const float choice_sz = 34.0f * scale;
        const float choice_track = 1.2f * scale;
        const float v_choice_step = 48.0f * scale;
        const float gap_q_to_c = (g_sub.line_count > 0) ? (30.0f * scale) : 0.0f;
        const float choices_h = g_sub.is_yesno
            ? (choice_sz * 1.25f)
            : (static_cast<float>(g_sub.choice_count) * v_choice_step);
        const float total_h = body_h + gap_q_to_c + choices_h;

        float block_cy = g_sub.vertical_center ? (vp_y + vp_h * 0.52f) : (vp_y + vp_h * 0.785f);
        float top_y = block_cy - total_h * 0.5f;
        float max_bottom = vp_y + vp_h * 0.89f;
        if (top_y + total_h > max_bottom) top_y = max_bottom - total_h;
        if (top_y < vp_y + vp_h * 0.14f) top_y = vp_y + vp_h * 0.14f;

        ImU32 bot_0 = IM_COL32(4, 2, 2, 0);
        ImU32 bot_1 = IM_COL32(4, 2, 2, static_cast<int>(192.0f * alpha));
        dl->AddRectFilledMultiColor(ImVec2(vp_x, vp_y + vp_h * 0.62f), ImVec2(vp_x + vp_w, vp_y + vp_h),
                                    bot_0, bot_0, bot_1, bot_1);

        float veil_hw = std::max(max_line_w * 0.64f + 120.0f * scale, vp_w * 0.30f);
        float veil_hh = total_h * 0.72f + 78.0f * scale;
        draw_smooth_radial_glow(dl, cx, top_y + total_h * 0.50f, veil_hw, veil_hh,
                                8, 4, 4, static_cast<int>(195.0f * alpha));

        for (int i = 0; i < g_sub.line_count; i++) {
            sub_draw_line_centered(dl, serif, body_sz, cx, top_y + static_cast<float>(i) * line_step,
                                   body_track, alpha, 2.0f * scale, g_sub.lines[i]);
        }

        float choice_top = top_y + body_h + gap_q_to_c;
        if (g_sub.is_yesno) {
            float btn_cy = choice_top + choice_sz * 0.55f;
            float btn_dx = 124.0f * scale;
            for (int c = 0; c < 2; c++) {
                float tgt = (c == sel) ? 1.0f : 0.0f;
                float rate = (tgt > g_sub.choice_glow[c]) ? glow_in : glow_out;
                g_sub.choice_glow[c] += (tgt - g_sub.choice_glow[c]) * rate;
                float g = clamp_f(g_sub.choice_glow[c], 0.0f, 1.0f);

                float bx = (c == 0) ? (cx - btn_dx) : (cx + btn_dx);
                float bw = sub_measure_utf8(serif, choice_sz, choice_track, g_sub.choice_labels[c]);
                float hw = std::max(bw * 0.5f + 44.0f * scale, 84.0f * scale);
                float hh = 30.0f * scale;
                g_sub.choice_rects[c] = {(bx - hw) / disp_w, (btn_cy - hh) / disp_h,
                                         (bx + hw) / disp_w, (btn_cy + hh) / disp_h};

                if (g > 0.005f) {
                    draw_smooth_radial_glow(dl, bx, btn_cy, hw * 1.38f, 34.0f * scale,
                                            196, 54, 36, static_cast<int>(184.0f * alpha * g * pulse));
                    draw_smooth_radial_glow(dl, bx, btn_cy, hw * 0.86f, 17.0f * scale,
                                            248, 168, 126, static_cast<int>(84.0f * alpha * g * pulse));
                }
                int tr = static_cast<int>(172.0f + (255.0f - 172.0f) * g);
                int tg = static_cast<int>(164.0f + (250.0f - 164.0f) * g);
                int tb = static_cast<int>(154.0f + (242.0f - 154.0f) * g);
                sub_draw_utf8_centered(dl, serif, choice_sz, bx, btn_cy - choice_sz * 0.52f, choice_track,
                                       IM_COL32(tr, tg, tb, static_cast<int>((192.0f + 63.0f * g) * alpha)),
                                       IM_COL32(0, 0, 0, static_cast<int>(232.0f * alpha)),
                                       2.0f * scale, g_sub.choice_labels[c]);
            }
        } else {
            for (int c = 0; c < g_sub.choice_count; c++) {
                float tgt = (c == sel) ? 1.0f : 0.0f;
                float rate = (tgt > g_sub.choice_glow[c]) ? glow_in : glow_out;
                g_sub.choice_glow[c] += (tgt - g_sub.choice_glow[c]) * rate;
                float g = clamp_f(g_sub.choice_glow[c], 0.0f, 1.0f);

                float row_cy = choice_top + static_cast<float>(c) * v_choice_step + v_choice_step * 0.5f;
                float bw = sub_measure_utf8(serif, choice_sz * 0.92f, choice_track, g_sub.choice_labels[c]);
                float hw = std::max(bw * 0.5f + 54.0f * scale, 130.0f * scale);
                float hh = v_choice_step * 0.48f;
                g_sub.choice_rects[c] = {(cx - hw) / disp_w, (row_cy - hh) / disp_h,
                                         (cx + hw) / disp_w, (row_cy + hh) / disp_h};

                if (g > 0.005f) {
                    draw_smooth_radial_glow(dl, cx, row_cy, hw * 1.32f, 28.0f * scale,
                                            196, 54, 36, static_cast<int>(176.0f * alpha * g * pulse));
                    draw_smooth_radial_glow(dl, cx, row_cy, hw * 0.84f, 15.0f * scale,
                                            248, 168, 126, static_cast<int>(78.0f * alpha * g * pulse));
                }
                int tr = static_cast<int>(174.0f + (255.0f - 174.0f) * g);
                int tg = static_cast<int>(166.0f + (250.0f - 166.0f) * g);
                int tb = static_cast<int>(156.0f + (242.0f - 156.0f) * g);
                sub_draw_utf8_centered(dl, serif, choice_sz * 0.92f, cx, row_cy - choice_sz * 0.48f, choice_track,
                                       IM_COL32(tr, tg, tb, static_cast<int>((192.0f + 63.0f * g) * alpha)),
                                       IM_COL32(0, 0, 0, static_cast<int>(232.0f * alpha)),
                                       2.0f * scale, g_sub.choice_labels[c]);
            }
        }

        const float bar_cy     = vp_y + vp_h * 0.942f;
        const float right_edge = vp_x + vp_w * 0.946f;
        const float gap        = 26.0f * scale;
        float w_nav = measure_arrow_keycap_prompt(sans, serif, scale, "Choose");
        float w_sel = measure_role_prompt(sans, serif, scale, PROMPT_ROLE_CONFIRM, "Select");
        float nx    = right_edge - (w_nav + gap + w_sel);
        draw_arrow_keycap_prompt(dl, sans, serif, nx, bar_cy, scale, alpha * 0.92f, g_sub.is_yesno, "Choose", &nx);
        draw_role_prompt(dl, sans, serif, nx + gap, bar_cy, scale, alpha * 0.92f, PROMPT_ROLE_CONFIRM, "Select", nullptr);
        return;
    }

    if (g_sub.line_count <= 0) return;

    float base_bottom = vp_y + vp_h * 0.896f;
    float top_y = g_sub.vertical_center
        ? (vp_y + vp_h * 0.50f - body_h * 0.5f)
        : (base_bottom - body_h);
    if (top_y < vp_y + vp_h * 0.14f) top_y = vp_y + vp_h * 0.14f;

    float block_cy = top_y + body_h * 0.50f;
    float veil_hw = std::max(max_line_w * 0.62f + 95.0f * scale, vp_w * 0.24f);
    float veil_hh = body_h * 0.78f + 42.0f * scale;

    draw_smooth_radial_glow(dl, cx, block_cy, veil_hw, veil_hh,
                            6, 4, 4, static_cast<int>(184.0f * alpha));

    for (int i = 0; i < g_sub.line_count; i++) {
        sub_draw_line_centered(dl, serif, body_sz, cx, top_y + static_cast<float>(i) * line_step,
                               body_track, alpha, 2.0f * scale, g_sub.lines[i]);
    }

    bool waiting_manual = !is_boot_disclaimer &&
                          (MEM16(0x070C938Eu) == 0xFFFFu) &&
                          ((MEM8(0x070C9390u) & 7u) != 2u) &&
                          ((MEM8(0x070C9378u) & 0x10u) == 0u);
    if (waiting_manual) {
        float hint_a = alpha * (0.68f + 0.24f * sinf(t_sec * 3.4f));
        float bar_cy = vp_y + vp_h * 0.946f;
        float right_edge = vp_x + vp_w * 0.946f;
        float w_cont = measure_role_prompt(sans, serif, scale * 0.88f, PROMPT_ROLE_CONFIRM, "Continue");
        draw_role_prompt(dl, sans, serif, right_edge - w_cont, bar_cy, scale * 0.88f, hint_a,
                         PROMPT_ROLE_CONFIRM, "Continue", nullptr);
    }
}
