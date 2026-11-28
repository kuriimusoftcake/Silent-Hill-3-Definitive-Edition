#include "../runtime/rt.h"
#include "../d3d12/d3d12_upscaler.h"
#include "game_config.h"
#include "definitive_edition.h"
#include "definitive_ui.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
void sub_00661D20(void);
void sub_0066F9C0(void);

void sub_00402B60_gen(void);
void sub_004193A0_gen(void);
void sub_00419760_gen(void);
void sub_0041B2C0_gen(void);
void sub_0041BAF0_gen(void);
void sub_0041BE50_gen(void);
void sub_0043AB80_gen(void);
void sub_0043ABC0_gen(void);
void sub_004579F0_gen(void);
void sub_004686A0_gen(void);
void sub_00471800_gen(void);
void sub_00472250_gen(void);
void sub_00472EA0_gen(void);
void sub_00473030_gen(void);
void sub_00474260_gen(void);
void sub_0047EAA0_gen(void);
void sub_0048B3A0_gen(void);
void sub_00495B60_gen(void);
void sub_00498110_gen(void);
void sub_00499160_gen(void);
void sub_0049FAC0_gen(void);
void sub_004A0500_gen(void);
void sub_004A66F0_gen(void);
void sub_004A79C0_gen(void);
void sub_004ACE10_gen(void);
void sub_004B3D50_gen(void);
void sub_004B4670_gen(void);
void sub_004C7DC0_gen(void);
void sub_004C8190_gen(void);
void sub_004D4700_gen(void);
void sub_004DC770_gen(void);
void sub_004DD300_gen(void);
void sub_00593080_gen(void);
void sub_00596190_gen(void);
void sub_00597600_gen(void);
void sub_00597640_gen(void);
void sub_005D7290_gen(void);
void sub_005D7620_gen(void);
void sub_005D80C0_gen(void);
void sub_005D83E0_gen(void);
void sub_005D8760_gen(void);
void sub_005D97D0_gen(void);
void sub_005D9A50_gen(void);
void sub_005DAFA0_gen(void);
void sub_005DB320_gen(void);
void sub_005DBC30_gen(void);
void sub_005DBD80_gen(void);
void sub_005DCF70_gen(void);
void sub_005DD170_gen(void);
void sub_005DDA70_gen(void);
void sub_005DDB60_gen(void);
void sub_005DDDC0_gen(void);
void sub_005DE3E0_gen(void);
void sub_005DE580_gen(void);
void sub_005DE810_gen(void);
void sub_005E2300_gen(void);
void sub_005E4310_gen(void);
void sub_005E5BF0_gen(void);
void sub_005E62A0_gen(void);
void sub_005E68F0_gen(void);
void sub_005E81C0_gen(void);
void sub_005E88B0_gen(void);
void sub_005ECED0_gen(void);
void sub_005F0950_gen(void);
void sub_005FCE20_gen(void);
void sub_005FE340_gen(void);
void sub_005FE510_gen(void);
void sub_00603930_gen(void);
void sub_00603AF0_gen(void);
void sub_006040E0_gen(void);
void sub_0060BAE0_gen(void);
void sub_0060CC90_gen(void);
void sub_0060DA50_gen(void);
void sub_00682BA0_gen(void);
}

static constexpr uint32_t kScratchVa = 0x0EC00000u;
static constexpr uint32_t kStrWindowedVa = 0x0EC00100u;
static constexpr uint32_t kStrBorderlessVa = 0x0EC00120u;
static constexpr uint32_t kStrFullscreenVa = 0x0EC00140u;

static int g_pending_screen_mode = SCREEN_BORDERLESS;
static int g_orig_screen_mode = SCREEN_BORDERLESS;
static bool g_in_options_menu = false;

bool game_in_options_menu(void) { return g_in_options_menu; }

static LARGE_INTEGER g_qpc_freq = {};
static LARGE_INTEGER g_last_clock_qpc = {};
static bool g_clock_qpc_init = false;
static bool g_hires_dt_active = false;
static double g_int_tick_accum = 0.0;
static double g_cur_float_ticks = 1.0;

static LARGE_INTEGER g_pacer_next_qpc = {};
static bool g_pacer_init = false;
static int g_pacer_last_mode = -1;

struct PadTickTrack {
    uint32_t pad_va = 0;
    float prev_ac0 = 0.0f;
    bool valid = false;
};
static PadTickTrack g_pad_tracks[4] = {};

static PadTickTrack *find_pad_track(uint32_t pad_va, bool create) {
    for (auto &t : g_pad_tracks) {
        if (t.valid && t.pad_va == pad_va) return &t;
    }
    if (!create) return nullptr;
    for (auto &t : g_pad_tracks) {
        if (!t.valid) {
            t.pad_va = pad_va;
            t.valid = true;
            return &t;
        }
    }
    g_pad_tracks[0].pad_va = pad_va;
    g_pad_tracks[0].valid = true;
    return &g_pad_tracks[0];
}

struct AnimRemSlot {
    uint32_t anim_va = 0;
    uint32_t last_hdr = 0;
    double rem = 0.0;
    double blend_rem = 0.0;
};
static AnimRemSlot g_anim_rems[64] = {};
static uint32_t g_anim_rem_cursor = 0;

static AnimRemSlot &anim_slot(uint32_t anim_va) {
    for (auto &s : g_anim_rems) {
        if (s.anim_va == anim_va) return s;
    }
    AnimRemSlot &s = g_anim_rems[g_anim_rem_cursor++ & 63u];
    s.anim_va = anim_va;
    s.last_hdr = 0u;
    s.rem = 0.0;
    s.blend_rem = 0.0;
    return s;
}

static void anim_rem_clear(uint32_t anim_va) {
    for (auto &s : g_anim_rems) {
        if (s.anim_va == anim_va) {
            s.rem = 0.0;
            return;
        }
    }
}

static void anim_blend_rem_clear(uint32_t anim_va) {
    for (auto &s : g_anim_rems) {
        if (s.anim_va == anim_va) {
            s.blend_rem = 0.0;
            return;
        }
    }
}

static bool valid_anim_va(uint32_t va) {
    return va >= 0x00400000u && va < 0xF0000000u;
}

static int32_t anim_wrap_pos(int32_t pos, int32_t span) {
    if (span <= 0) return pos;
    while (pos < 0) pos += span;
    while (pos >= span) pos -= span;
    return pos;
}

static int32_t clamp_i16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return v;
}

static bool is_hires_fps_mode(void) {
    return g_sh3_config.fps_cap == FPS_CAP_UNCAPPED
        || g_sh3_config.fps_cap == FPS_CAP_120
        || g_sh3_config.fps_cap == FPS_CAP_144;
}

static double cur_bb_aspect(void) {
    uint32_t w = MEM32(0x0072C780u);
    uint32_t h = MEM32(0x0072C784u);
    if (!w || !h) { w = rt_res_w; h = rt_res_h; }
    return (h > 0) ? (static_cast<double>(w) / static_cast<double>(h)) : (4.0 / 3.0);
}

static bool ws_active(void) {
    return g_sh3_config.widescreen_fix && (cur_bb_aspect() > 1.35);
}

static double ws_fov_scale(void) {
    return (4.0 / 3.0) / cur_bb_aspect();
}

static void play_menu_sfx(uint32_t id) {
    uint32_t seax = g_eax, secx = g_ecx, sedx = g_edx;
    uint32_t sebx = g_ebx, sesi = g_esi, sedi = g_edi;
    uint32_t a[3] = {id, 0x3F800000u, 0u};
    guest_call(0x0046CD50u, 3, a, 0);
    g_eax = seax; g_ecx = secx; g_edx = sedx;
    g_ebx = sebx; g_esi = sesi; g_edi = sedi;
}

extern "C" {

void sub_005F0950(void) {
    sub_005F0950_gen();
    MEM32(0x00BCC5E8u) = g_sh3_config.default_game_w;
    MEM32(0x00BCC5ECu) = g_sh3_config.default_game_h;
    MEM32(0x00BCC5F0u) = g_sh3_config.render_res_w;
    MEM32(0x00BCC5F4u) = g_sh3_config.render_res_h;
    MEM32(0x00BCC5F8u) = 0x15u;
    MEM8(0x00BCC5FCu) = (g_sh3_config.screen_mode == SCREEN_WINDOWED) ? 0u : 1u;
}

void sub_00402B60(void) {
    static bool first_init = true;
    if (first_init && ARG(0) == 512u && ARG(1) == 512u) {
        ARG(0) = g_sh3_config.render_res_w;
        ARG(1) = g_sh3_config.render_res_h;
        first_init = false;
    }
    sub_00402B60_gen();
    g_sh3_config.stats.render_res_w = MEM32(0x0072BFD0u);
    g_sh3_config.stats.render_res_h = MEM32(0x0072BFD4u);
}

void sub_004193A0(void) {
    MEM32(0x0072C780u) = g_sh3_config.default_game_w;
    MEM32(0x0072C784u) = g_sh3_config.default_game_h;
    MEM32(0x0072C788u) = g_sh3_config.default_game_w;
    MEM32(0x0072C78Cu) = g_sh3_config.default_game_h;
    sub_004193A0_gen();
}

void sub_00419760(void) {
    bool res_dirty = (MEM8(0x0072C655u) != 0);
    sub_00419760_gen();

    uint32_t cur_rw = MEM32(0x0072BFD0u);
    uint32_t cur_rh = MEM32(0x0072BFD4u);
    if (cur_rw >= 256u && cur_rh >= 256u) {
        g_sh3_config.stats.render_res_w = cur_rw;
        g_sh3_config.stats.render_res_h = cur_rh;
        g_sh3_config.render_res_w = cur_rw;
        g_sh3_config.render_res_h = cur_rh;
    }

    if (g_sh3_config.pending_render_w == 0u && g_sh3_config.pending_render_h == 0u) {
        uint32_t disp_w = g_sh3_config.stats.swapchain_w ? g_sh3_config.stats.swapchain_w : g_sh3_config.default_game_w;
        uint32_t disp_h = g_sh3_config.stats.swapchain_h ? g_sh3_config.stats.swapchain_h : g_sh3_config.default_game_h;
        uint32_t want_rw = 0u, want_rh = 0u;
        if (dx_upscaler_get_target_render_res(disp_w, disp_h, &want_rw, &want_rh)) {
            if (cur_rw != want_rw || cur_rh != want_rh) {
                g_sh3_config.pending_render_w = want_rw;
                g_sh3_config.pending_render_h = want_rh;
            }
        } else {
            uint32_t urw = g_sh3_config.user_render_res_w ? g_sh3_config.user_render_res_w : 4096u;
            uint32_t urh = g_sh3_config.user_render_res_h ? g_sh3_config.user_render_res_h : 4096u;
            if (cur_rw != urw || cur_rh != urh) {
                g_sh3_config.pending_render_w = urw;
                g_sh3_config.pending_render_h = urh;
            }
        }
    }

    if (g_sh3_config.pending_render_w >= 256u && g_sh3_config.pending_render_h >= 256u) {
        uint32_t rw = g_sh3_config.pending_render_w;
        uint32_t rh = g_sh3_config.pending_render_h;
        g_sh3_config.pending_render_w = 0;
        g_sh3_config.pending_render_h = 0;

        if (rw != MEM32(0x0072BFD0u) || rh != MEM32(0x0072BFD4u)) {
            uint32_t prev_rt = 0u, prev_ds = 0u, prev_flag = 0u;
            dx_prepare_rt_resize(&prev_rt, &prev_ds, &prev_flag);

            uint32_t seax = g_eax, secx = g_ecx, sedx = g_edx;
            uint32_t sebx = g_ebx, sesi = g_esi, sedi = g_edi;
            uint32_t a[2] = {rw, rh};
            guest_call(0x00402E00u, 2, a, 0);
            g_eax = seax; g_ecx = secx; g_edx = sedx;
            g_ebx = sebx; g_esi = sesi; g_edi = sedi;

            dx_finish_rt_resize(prev_rt, prev_ds, prev_flag);
        }

        g_sh3_config.stats.render_res_w = MEM32(0x0072BFD0u);
        g_sh3_config.stats.render_res_h = MEM32(0x0072BFD4u);
        g_sh3_config.render_res_w = g_sh3_config.stats.render_res_w;
        g_sh3_config.render_res_h = g_sh3_config.stats.render_res_h;
        rt_log("Rendering Resolution -> %ux%u", g_sh3_config.stats.render_res_w, g_sh3_config.stats.render_res_h);
    }

    if (res_dirty) {
        sh3_save_config();
    }
}

void sub_0041B2C0(void) {
    modern_stage_mes_guard_tick(false);
    if (is_hires_fps_mode()) {
        double target_hz = 0.0;
        if (g_sh3_config.fps_cap == FPS_CAP_120) target_hz = 120.0;
        else if (g_sh3_config.fps_cap == FPS_CAP_144) target_hz = 144.0;

        if (target_hz > 0.0) {
            if (g_qpc_freq.QuadPart == 0) QueryPerformanceFrequency(&g_qpc_freq);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            int64_t period = static_cast<int64_t>(static_cast<double>(g_qpc_freq.QuadPart) / target_hz);
            if (!g_pacer_init || g_pacer_last_mode != g_sh3_config.fps_cap) {
                g_pacer_next_qpc.QuadPart = now.QuadPart + period;
                g_pacer_init = true;
                g_pacer_last_mode = g_sh3_config.fps_cap;
            } else {
                int64_t rem = g_pacer_next_qpc.QuadPart - now.QuadPart;
                if (rem > 0) {
                    double rem_ms = static_cast<double>(rem) * 1000.0 / static_cast<double>(g_qpc_freq.QuadPart);
                    if (rem_ms > 2.0) {
                        DWORD sleep_ms = static_cast<DWORD>(rem_ms - 1.5);
                        if (sleep_ms > 0) Sleep(sleep_ms);
                    }
                    do {
                        _mm_pause();
                        QueryPerformanceCounter(&now);
                    } while (now.QuadPart < g_pacer_next_qpc.QuadPart);
                }
                g_pacer_next_qpc.QuadPart += period;
                if (now.QuadPart - g_pacer_next_qpc.QuadPart > period * 2) {
                    g_pacer_next_qpc.QuadPart = now.QuadPart + period;
                }
            }
        } else {
            g_pacer_init = false;
        }

        MEM32(0x0072C7F4u) = 1u;
        MEM32(0x0072C7F8u) = 0u;
        MEM32(0x0072C7F0u) = MEM32(0x0072C7F0u) + 1u;
        g_esp += 4u;
        return;
    }

    g_pacer_init = false;
    g_pacer_last_mode = g_sh3_config.fps_cap;
    if (g_sh3_config.fps_cap == FPS_CAP_30) {
        uint32_t orig_ticks = MEM32(0x0072C7E8u);
        if (orig_ticks < 2u) MEM32(0x0072C7E8u) = 2u;
        sub_0041B2C0_gen();
        MEM32(0x0072C7E8u) = orig_ticks;
        return;
    }
    sub_0041B2C0_gen();
}

void sub_0060DA50(void) {
    sub_0060DA50_gen();

    if (!is_hires_fps_mode()) {
        g_hires_dt_active = false;
        g_clock_qpc_init = false;
        g_int_tick_accum = 0.0;
        g_cur_float_ticks = 1.0;
        return;
    }

    if (MEM32(0x070E67A4u) == 0u) {
        g_hires_dt_active = false;
        g_clock_qpc_init = false;
        return;
    }

    if (g_qpc_freq.QuadPart == 0) QueryPerformanceFrequency(&g_qpc_freq);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    double real_dt = 1.0 / 60.0;
    if (!g_clock_qpc_init) {
        g_last_clock_qpc = now;
        g_clock_qpc_init = true;
        g_int_tick_accum = 0.0;
    } else {
        real_dt = static_cast<double>(now.QuadPart - g_last_clock_qpc.QuadPart)
                / static_cast<double>(g_qpc_freq.QuadPart);
        g_last_clock_qpc = now;
        if (real_dt < 0.0005) real_dt = 0.0005;
        if (real_dt > 0.05) real_dt = 0.05;
    }

    double base_hz = (MEM32(0x070E67A4u) == 1u && MEMF(0x070E67ACu) > 0.018f) ? 50.0 : 60.0;
    double float_ticks = real_dt * base_hz;

    g_int_tick_accum += float_ticks;
    int int_ticks = static_cast<int>(g_int_tick_accum);
    g_int_tick_accum -= static_cast<double>(int_ticks);
    if (int_ticks > 3) int_ticks = 3;

    MEM32(0x070E67A4u) = static_cast<uint32_t>(int_ticks);
    MEM32(0x070E67C0u) = static_cast<uint32_t>(int_ticks);
    MEMF(0x070E67A8u) = static_cast<float>(float_ticks);
    MEMF(0x070E67B4u) = static_cast<float>(float_ticks);
    MEMF(0x070E67ACu) = static_cast<float>(real_dt);
    MEMF(0x070E67C4u) = static_cast<float>(1.0 / real_dt);

    g_cur_float_ticks = float_ticks;
    g_hires_dt_active = true;
}

void sub_004A66F0(void) {
    if (!g_hires_dt_active) {
        sub_004A66F0_gen();
        return;
    }

    int32_t end_frame = static_cast<int32_t>(g_eax);
    int32_t start_frame = static_cast<int32_t>(g_ecx);
    uint32_t anim = g_esi;
    bool stepped_nonzero = false;
    int32_t base_speed = 0;

    if (static_cast<int8_t>(MEM8(anim + 0x30u)) != -1) {
        uint32_t hdr = MEM32(anim + 0x44u);
        base_speed = static_cast<int32_t>(static_cast<int16_t>(MEM16(hdr + 4u)))
                   + static_cast<int32_t>(static_cast<int16_t>(MEM16(anim + 0x24u)));
        AnimRemSlot &slot = anim_slot(anim);
        if (slot.last_hdr != hdr) {
            slot.rem = 0.0;
            slot.last_hdr = hdr;
        }
        double exact = static_cast<double>(base_speed) * g_cur_float_ticks + slot.rem;
        int32_t step = static_cast<int32_t>(std::trunc(exact));
        slot.rem = exact - static_cast<double>(step);
        step = clamp_i16(step);
        MEM16(anim + 0x28u) = static_cast<uint16_t>(static_cast<int16_t>(step));
        MEM32(anim + 0x18u) = static_cast<uint32_t>(static_cast<int32_t>(MEM32(anim + 0x18u)) + step);
        stepped_nonzero = (step != 0);
    }

    uint32_t hdr = MEM32(anim + 0x44u);
    int32_t pos = static_cast<int32_t>(MEM32(anim + 0x18u));
    if (MEM8(hdr + 0xAu) == 1u) {
        int32_t span = (end_frame - start_frame + 1) << 12;
        pos = anim_wrap_pos(pos, span);
        MEM32(anim + 0x18u) = static_cast<uint32_t>(pos);
    } else {
        if (pos <= 0) {
            if (base_speed > 0 && !stepped_nonzero && pos == 0) {
                g_esp += 4u;
                return;
            }
            MEM16(anim + 0x2Cu) = static_cast<uint16_t>(static_cast<int16_t>(start_frame));
            MEM32(anim + 0x1Cu) = 0u;
            MEM8(anim + 0x30u) = 0xFFu;
            MEM32(anim + 0x18u) = 0u;
            anim_rem_clear(anim);
            g_esp += 4u;
            return;
        }
        int32_t max_pos = (end_frame - start_frame) << 12;
        if (pos >= max_pos) {
            MEM16(anim + 0x2Cu) = static_cast<uint16_t>(static_cast<int16_t>(end_frame));
            MEM16(anim + 0x2Eu) = static_cast<uint16_t>(static_cast<int16_t>(end_frame));
            MEM32(anim + 0x1Cu) = 0xFFFu;
            MEM8(anim + 0x30u) = 0xFFu;
            MEM32(anim + 0x18u) = static_cast<uint32_t>(max_pos);
            anim_rem_clear(anim);
            g_esp += 4u;
            return;
        }
        MEM32(anim + 0x18u) = static_cast<uint32_t>(pos);
    }
    g_esp += 4u;
}

void sub_00474260(void) {
    uint32_t entity = ARG(0);
    uint32_t part = ARG(1);
    uint8_t mode = static_cast<uint8_t>(ARG(2) & 0xFFu);
    uint32_t new_hdr = ARG(3);
    uint32_t anim = 0u;
    if (valid_anim_va(entity)) {
        if (part == 1u) anim = entity + 0x1B0u;
        else if (part == 0u || part == 2u) anim = entity + 0x238u;
    }

    int8_t prev_state = -1;
    uint32_t prev_old_hdr = 0u;
    uint32_t prev_cur_hdr = 0u;
    int32_t prev_blend = 0;
    if (valid_anim_va(anim)) {
        prev_state = static_cast<int8_t>(MEM8(anim + 0x30u));
        prev_old_hdr = MEM32(anim + 0x40u);
        prev_cur_hdr = MEM32(anim + 0x44u);
        prev_blend = static_cast<int32_t>(MEM32(anim + 0x20u));
    }

    sub_00474260_gen();

    if (!valid_anim_va(anim)) return;
    anim_blend_rem_clear(anim);
    if (mode != 6u) {
        anim_rem_clear(anim);
    }
    if (mode == 4u && (prev_state == 5 || prev_state == 6)) {
        MEM32(anim + 0x20u) = 0u;
    } else if (mode == 6u) {
        if ((prev_state == 5 || prev_state == 6) &&
            prev_old_hdr == new_hdr && prev_cur_hdr != new_hdr &&
            prev_blend > 0 && prev_blend < 0x1000) {
            MEM32(anim + 0x20u) = static_cast<uint32_t>(0x1000 - prev_blend);
        }
        uint32_t hdr = MEM32(anim + 0x44u);
        if (valid_anim_va(hdr)) {
            int32_t start_fr = static_cast<int32_t>(MEM16(hdr + 6u));
            int32_t end_fr = static_cast<int32_t>(MEM16(hdr + 8u));
            int32_t span = (end_fr - start_fr + 1) << 12;
            if (span > 0) {
                int32_t cur_pos = static_cast<int32_t>(MEM32(anim + 0x18u));
                MEM32(anim + 0x18u) = static_cast<uint32_t>(anim_wrap_pos(cur_pos, span));
            }
        }
    }
}

void sub_004A79C0(void) {
    uint32_t anim = ARG(0);
    uint32_t part = ARG(1);
    if (!valid_anim_va(anim)) {
        sub_004A79C0_gen();
        return;
    }

    int8_t state = static_cast<int8_t>(MEM8(anim + 0x30u));
    if (state == 5 || state == 6) {
        uint32_t hdr_new = MEM32(anim + 0x44u);
        if (!valid_anim_va(hdr_new)) {
            sub_004A79C0_gen();
            return;
        }
        int32_t start_fr = static_cast<int32_t>(MEM16(hdr_new + 6u));
        int32_t end_fr = static_cast<int32_t>(MEM16(hdr_new + 8u));
        int32_t span = (end_fr - start_fr + 1) << 12;
        int32_t cur_pos = anim_wrap_pos(static_cast<int32_t>(MEM32(anim + 0x18u)), span);

        int32_t bstep = 0;
        if (g_hires_dt_active) {
            AnimRemSlot &slot = anim_slot(anim);
            double exact_b = 192.0 * g_cur_float_ticks + slot.blend_rem;
            bstep = static_cast<int32_t>(std::trunc(exact_b));
            slot.blend_rem = exact_b - static_cast<double>(bstep);
            bstep = clamp_i16(bstep);
        } else {
            int32_t t = static_cast<int32_t>(MEM32(0x070E67C0u));
            bstep = static_cast<int32_t>(static_cast<int16_t>(0xC0 * t));
        }

        int32_t new_blend = static_cast<int32_t>(MEM32(anim + 0x20u)) + bstep;
        if (new_blend >= 0x1000) {
            MEM32(anim + 0x18u) = static_cast<uint32_t>(cur_pos);
            MEM32(anim + 0x20u) = 0u;
            MEM16(anim + 0x2Au) = 0u;
            MEM16(anim + 0x26u) = 0u;
            MEM32(anim + 0x40u) = hdr_new;
            MEM16(anim + 0x2Cu) = 0xFFFFu;
            MEM16(anim + 0x2Eu) = 0xFFFFu;
            MEM8(anim + 0x30u) = 1u;
            anim_blend_rem_clear(anim);
            sub_004A79C0_gen();
            return;
        }

        int32_t base_speed = static_cast<int32_t>(static_cast<int16_t>(MEM16(hdr_new + 4u)))
                           + static_cast<int32_t>(static_cast<int16_t>(MEM16(anim + 0x24u)));
        int32_t fstep = 0;
        if (g_hires_dt_active) {
            AnimRemSlot &slot = anim_slot(anim);
            if (slot.last_hdr != hdr_new) {
                slot.rem = 0.0;
                slot.last_hdr = hdr_new;
            }
            double exact_f = static_cast<double>(base_speed) * g_cur_float_ticks + slot.rem;
            fstep = static_cast<int32_t>(std::trunc(exact_f));
            slot.rem = exact_f - static_cast<double>(fstep);
            fstep = clamp_i16(fstep);
        } else {
            int32_t t = static_cast<int32_t>(MEM32(0x070E67C0u));
            fstep = static_cast<int32_t>(static_cast<int16_t>(base_speed * t));
        }

        int32_t eval_blend = new_blend;
        if (eval_blend < 1) eval_blend = 1;
        if (eval_blend > 0x0FFF) eval_blend = 0x0FFF;

        int32_t next_pos = anim_wrap_pos(cur_pos + fstep, span);
        MEM32(anim + 0x18u) = static_cast<uint32_t>(cur_pos);
        MEM32(anim + 0x20u) = static_cast<uint32_t>(eval_blend);

        uint32_t orig_ticks = MEM32(0x070E67C0u);
        MEM32(0x070E67C0u) = 0u;
        sub_004A79C0_gen();
        MEM32(0x070E67C0u) = orig_ticks;

        MEM32(anim + 0x18u) = static_cast<uint32_t>(next_pos);
        int32_t stored_blend = new_blend;
        if (stored_blend < 0) stored_blend = 0;
        if (stored_blend > 0x0FFF) stored_blend = 0x0FFF;
        MEM32(anim + 0x20u) = static_cast<uint32_t>(stored_blend);
        MEM16(anim + 0x28u) = static_cast<uint16_t>(static_cast<int16_t>(fstep));
        MEM16(anim + 0x2Au) = static_cast<uint16_t>(static_cast<int16_t>(bstep));
        return;
    }

    if (g_hires_dt_active && state == 3) {
        int32_t tbl_spd = 0;
        if (part == 0u) {
            tbl_spd = 0x200;
        } else if (part == 1u) {
            uint32_t idx = MEM32(0x0712C194u);
            if (idx < 1024u) tbl_spd = static_cast<int32_t>(static_cast<int16_t>(MEM16(0x00691608u + idx * 2u)));
        } else if (part == 2u) {
            uint32_t idx = MEM32(0x0712C198u);
            if (idx < 1024u) tbl_spd = static_cast<int32_t>(static_cast<int16_t>(MEM16(0x00691608u + idx * 2u)));
        }
        int32_t base_spd = tbl_spd + static_cast<int32_t>(static_cast<int16_t>(MEM16(anim + 0x26u)));
        if (base_spd > 0) {
            AnimRemSlot &slot = anim_slot(anim);
            double exact_b = static_cast<double>(base_spd) * g_cur_float_ticks + slot.blend_rem;
            int32_t bstep = static_cast<int32_t>(std::trunc(exact_b));
            slot.blend_rem = exact_b - static_cast<double>(bstep);
            bstep = clamp_i16(bstep);
            int32_t new_blend = static_cast<int32_t>(MEM32(anim + 0x20u)) + bstep;
            if (new_blend >= 0x1000) {
                MEM32(anim + 0x20u) = 0x1000u;
                slot.blend_rem = 0.0;
                slot.rem = 0.0;
                sub_004A79C0_gen();
                return;
            }
            if (new_blend < 0) new_blend = 0;
            MEM32(anim + 0x20u) = static_cast<uint32_t>(new_blend);
            uint32_t orig_ticks = MEM32(0x070E67C0u);
            MEM32(0x070E67C0u) = 0u;
            sub_004A79C0_gen();
            MEM32(0x070E67C0u) = orig_ticks;
            MEM16(anim + 0x2Au) = static_cast<uint16_t>(static_cast<int16_t>(bstep));
            return;
        }
    }

    if (g_hires_dt_active && state == 4) {
        anim_blend_rem_clear(anim);
        uint32_t orig_ticks = MEM32(0x070E67C0u);
        MEM32(0x070E67C0u) = 0u;
        sub_004A79C0_gen();
        MEM32(0x070E67C0u) = orig_ticks;
        return;
    }

    sub_004A79C0_gen();
}

void sub_00472EA0(void) {
    if (!g_hires_dt_active) {
        sub_00472EA0_gen();
        return;
    }
    uint32_t out_va = ARG(0);
    uint32_t orig_ticks = MEM32(0x0712C104u);
    MEM32(0x0712C104u) = 1u;
    sub_00472EA0_gen();
    MEM32(0x0712C104u) = orig_ticks;
    if (out_va && g_cur_float_ticks > 1e-4) {
        MEMF(out_va) = static_cast<float>(static_cast<double>(MEMF(out_va)) / g_cur_float_ticks);
    }
}

void sub_00473030(void) {
    if (!g_hires_dt_active) {
        sub_00473030_gen();
        return;
    }
    uint32_t from = MEM32(g_esp);
    uint32_t out_va = ARG(0);
    uint32_t orig_ticks = MEM32(0x0712C104u);
    MEM32(0x0712C104u) = 1u;
    sub_00473030_gen();
    MEM32(0x0712C104u) = orig_ticks;
    bool caller_multiplies_by_fps = (from >= 0x00498170u && from < 0x00498250u);
    if (!caller_multiplies_by_fps && out_va && g_cur_float_ticks > 1e-4) {
        MEMF(out_va) = static_cast<float>(static_cast<double>(MEMF(out_va)) / g_cur_float_ticks);
    }
}

void sub_006040E0(void) {
    uint32_t pad = ARG(0);
    float before_ac0 = pad ? MEMF(pad + 0xAC0u) : 0.0f;
    sub_006040E0_gen();
    if (pad) {
        PadTickTrack *tr = find_pad_track(pad, true);
        tr->prev_ac0 = before_ac0;
    }
}

static uint32_t eval_hires_repeat(uint32_t pad, float t_hold, uint32_t delay, uint32_t interval) {
    if (t_hold <= 0.0f) return 0u;
    uint32_t t_int = static_cast<uint32_t>(t_hold);
    if (t_int < delay) {
        return (t_hold == 1.0f) ? 1u : 0u;
    }
    if (interval == 0u) return 0u;
    float cur_ac0 = MEMF(pad + 0xAC0u);
    PadTickTrack *tr = find_pad_track(pad, false);
    float prev_ac0 = tr ? tr->prev_ac0 : cur_ac0;
    uint32_t prev_step = static_cast<uint32_t>(prev_ac0) / interval;
    uint32_t cur_step = static_cast<uint32_t>(cur_ac0) / interval;
    return (cur_step != prev_step) ? 1u : 0u;
}

void sub_00603930(void) {
    if (!g_hires_dt_active) {
        sub_00603930_gen();
        return;
    }
    uint32_t pad = ARG(0);
    uint32_t btn = ARG(1);
    uint32_t res = 0u;
    if (pad && MEM32(pad + 0xABCu) != 0u && btn < 32u) {
        res = eval_hires_repeat(pad, MEMF(pad + btn * 4u + 0x498u),
                                MEM32(pad + btn * 4u + 0x618u),
                                MEM32(pad + btn * 4u + 0x698u));
    }
    g_eax = res;
    g_esp += 4u;
}

void sub_00603AF0(void) {
    if (!g_hires_dt_active) {
        sub_00603AF0_gen();
        return;
    }
    uint32_t pad = ARG(0);
    uint32_t slot = ARG(1);
    uint32_t btn = ARG(2);
    uint32_t res = 0u;
    if (pad && MEM32(pad + 0xABCu) != 0u && MEM32(pad + 0xAC4u) != 0u
        && MEM32(pad + 0xAC8u) == slot && btn < 32u) {
        res = eval_hires_repeat(pad, MEMF(pad + btn * 4u + 0x83Cu),
                                MEM32(pad + btn * 4u + 0x9BCu),
                                MEM32(pad + btn * 4u + 0xA3Cu));
    }
    g_eax = res;
    g_esp += 4u;
}

void sub_005E2300(void) {
    float orig_max_aspect = MEMF(0x00690C1Cu);
    MEMF(0x00690C1Cu) = 4.0f;
    sub_005E2300_gen();
    MEMF(0x00690C1Cu) = orig_max_aspect;
}

void sub_005E4310(void) {
    sub_005E4310_gen();
    g_in_options_menu = true;
    MEM8(0x00BCC199u) = 1u;
    g_orig_screen_mode = g_sh3_config.screen_mode;
    g_pending_screen_mode = g_sh3_config.screen_mode;
}

void sub_005E62A0(void) {
    static const uint32_t kModeStrVa[3] = {kStrWindowedVa, kStrBorderlessVa, kStrFullscreenVa};
    if (g_pending_screen_mode < 0 || g_pending_screen_mode > 2) {
        g_pending_screen_mode = g_sh3_config.screen_mode;
    }

    bool focused = (MEM8(0x00BCC178u) == 0x17u);
    if (focused) {
        uint8_t cmd = MEM8(0x00BCC17Cu);
        if (cmd == 5u) {
            play_menu_sfx(5u);
            g_pending_screen_mode = (g_pending_screen_mode + 1) % 3;
            MEM8(0x00BCC17Cu) = 0u;
        } else if (cmd == 6u) {
            play_menu_sfx(5u);
            g_pending_screen_mode = (g_pending_screen_mode + 2) % 3;
            MEM8(0x00BCC17Cu) = 0u;
        } else if (cmd == 1u) {
            play_menu_sfx(3u);
            rt_set_screen_mode(g_pending_screen_mode, g_sh3_config.default_game_w, g_sh3_config.default_game_h);
            g_orig_screen_mode = g_pending_screen_mode;
            sh3_save_config();
            MEM8(0x00BCC17Cu) = 0u;
        }
    }

    uint32_t old_win_ptr = MEM32(0x0071E5E8u);
    uint32_t old_fs_ptr = MEM32(0x0071E5ECu);
    MEM32(0x0071E5E8u) = kModeStrVa[g_pending_screen_mode];
    MEM32(0x0071E5ECu) = kModeStrVa[2];
    MEM8(0x00BCC1B6u) = 0u;
    MEM8(0x00BCC0A4u) = (g_pending_screen_mode == g_orig_screen_mode) ? 0u : 1u;

    sub_005E62A0_gen();

    MEM32(0x0071E5E8u) = old_win_ptr;
    MEM32(0x0071E5ECu) = old_fs_ptr;

    if (MEM8(0x00BCC1B6u) != 0u) {
        if (MEM8(0x00BCC17Cu) == 6u) {
            g_pending_screen_mode = (g_pending_screen_mode + 2) % 3;
        } else {
            g_pending_screen_mode = (g_pending_screen_mode + 1) % 3;
        }
        MEM8(0x00BCC1B6u) = 0u;
    }
}

void sub_005E5BF0(void) {
    bool accept = (g_eax != 0u);
    g_in_options_menu = false;
    MEM8(0x00BCC1B6u) = (g_pending_screen_mode == SCREEN_WINDOWED) ? 0u : 1u;
    MEM8(0x00BCC0A4u) = (g_orig_screen_mode == SCREEN_WINDOWED) ? 0u : 1u;
    sub_005E5BF0_gen();

    if (accept) {
        if (g_pending_screen_mode != g_sh3_config.screen_mode) {
            rt_set_screen_mode(g_pending_screen_mode, g_sh3_config.default_game_w, g_sh3_config.default_game_h);
        }
        g_orig_screen_mode = g_pending_screen_mode;
        if (MEM32(0x0072C780u) >= 640u && MEM32(0x0072C784u) >= 480u) {
            g_sh3_config.default_game_w = MEM32(0x0072C780u);
            g_sh3_config.default_game_h = MEM32(0x0072C784u);
        }
        if (MEM32(0x0072BFD0u) >= 256u && MEM32(0x0072BFD4u) >= 256u) {
            g_sh3_config.render_res_w = MEM32(0x0072BFD0u);
            g_sh3_config.render_res_h = MEM32(0x0072BFD4u);
            g_sh3_config.stats.render_res_w = g_sh3_config.render_res_w;
            g_sh3_config.stats.render_res_h = g_sh3_config.render_res_h;
        }
        sh3_save_config();
    } else {
        if (g_orig_screen_mode != g_sh3_config.screen_mode) {
            rt_set_screen_mode(g_orig_screen_mode, g_sh3_config.default_game_w, g_sh3_config.default_game_h);
        }
        g_pending_screen_mode = g_orig_screen_mode;
    }
}

void sub_005E68F0(void) {
    if (!g_sh3_config.modern_mode) {
        if (modern_options_active()) {
            modern_options_on_close_cleanup();
        }
        if (classic_options_tick()) {
            g_eax = 0u;
            g_esp += 4u;
            return;
        }
        sub_005E68F0_gen();
        return;
    }
    uint32_t ret = modern_options_menu_tick();
    if (ret != 0u) {
        g_in_options_menu = false;
    }
    g_eax = ret;
    g_esp += 4u;
}

#define ST0 g_fp_stack[g_fp_top & 7u]

void sub_0043AB80(void) {
    uint32_t from = MEM32(g_esp);
    sub_0043AB80_gen();
    if (ws_active() && !MEM8(0x0081FAB5u)) {
        if (from == 0x00439EE8u) {
            ST0 = static_cast<float>((ST0 / ws_fov_scale()) * 1.30);
        } else if (from != 0x00599C29u && from != 0x004DDB98u) {
            ST0 = static_cast<float>(ST0 * ws_fov_scale());
        }
    }
}

void sub_0043ABC0(void) {
    sub_0043ABC0_gen();
    if (ws_active() && MEM8(0x0081FAB5u)) {
        ST0 = static_cast<float>(ST0 / ws_fov_scale());
    }
}

static const uint32_t kFullWidthCalls[] = {
    0x468B8Au, 0x468BDFu, 0x468C25u, 0x468C71u, 0x468E31u, 0x468E78u, 0x468EB7u, 0x468F0Cu,
    0x47A684u, 0x47A6D8u, 0x47A726u, 0x47A771u, 0x47A7B9u, 0x49FAF0u, 0x5F6D27u, 0x5F80F4u,
};

static thread_local bool g_force_full_width_2d = false;

void sub_004DC770(void) {
    uint32_t q = ARG(0);
    bool expand = false;
    if (q && ws_active() && g_sh3_config.modern_ui_widescreen) {
        uint16_t flags = MEM16(q + 0x42u);
        if ((flags & 0x200u) == 0u) {
            int32_t min_x, max_x, min_y, max_y;
            if ((flags & 0x80u) != 0u) {
                int32_t xs[4] = {
                    static_cast<int16_t>(MEM16(q + 0x0Cu)),
                    static_cast<int16_t>(MEM16(q + 0x10u)),
                    static_cast<int16_t>(MEM16(q + 0x14u)),
                    static_cast<int16_t>(MEM16(q + 0x18u)),
                };
                int32_t ys[4] = {
                    static_cast<int16_t>(MEM16(q + 0x0Eu)),
                    static_cast<int16_t>(MEM16(q + 0x12u)),
                    static_cast<int16_t>(MEM16(q + 0x16u)),
                    static_cast<int16_t>(MEM16(q + 0x1Au)),
                };
                min_x = std::min(std::min(xs[0], xs[1]), std::min(xs[2], xs[3]));
                max_x = std::max(std::max(xs[0], xs[1]), std::max(xs[2], xs[3]));
                min_y = std::min(std::min(ys[0], ys[1]), std::min(ys[2], ys[3]));
                max_y = std::max(std::max(ys[0], ys[1]), std::max(ys[2], ys[3]));
            } else {
                int32_t x0 = static_cast<int16_t>(MEM16(q + 0x0Cu));
                int32_t y0 = static_cast<int16_t>(MEM16(q + 0x0Eu));
                int32_t x1 = static_cast<int16_t>(MEM16(q + 0x10u));
                int32_t y1 = static_cast<int16_t>(MEM16(q + 0x12u));
                min_x = std::min(x0, x1); max_x = std::max(x0, x1);
                min_y = std::min(y0, y1); max_y = std::max(y0, y1);
            }
            int32_t qw = max_x - min_x;
            int32_t qh = max_y - min_y;

            uint32_t sp = MEM32(0x00BCC658u);
            uint32_t top_state = MEM32(0x00BCC65Cu + sp * 4u);
            bool is_boot_logo = (sp == 0u && top_state <= 1u);
            bool in_menu = (top_state != 5u) || (sp > 0u) || ((MEM32(0x070E66A0u) & ((1u << 2) | (1u << 6))) != 0u);

            if (!is_boot_logo) {
                if (qw >= 7200 && qh >= 6000) {
                    expand = true;
                } else if (in_menu && qh >= 6000 && qw >= 1800 && (min_x <= -3600 || max_x >= 3600 || (min_x >= -2100 && max_x <= 2100))) {
                    expand = true;
                }
            }
            if (getenv("SH3_LOG_UI_QUADS")) {
                static int qlog = 0;
                if (qlog < 80 && qh >= 3000) {
                    rt_log("UI_QUAD st=%u sp=%u fl=0x%04X x=[%d..%d](%d) y=[%d..%d](%d) exp=%d",
                           top_state, sp, flags, min_x, max_x, qw, min_y, max_y, qh, expand ? 1 : 0);
                    qlog++;
                }
            }
        }
    }
    bool prev = g_force_full_width_2d;
    g_force_full_width_2d = expand;
    sub_004DC770_gen();
    g_force_full_width_2d = prev;
}

void sub_00682BA0(void) {
    if (!ws_active()) {
        sub_00682BA0_gen();
        return;
    }
    uint32_t from = MEM32(g_esp);
    int32_t x = static_cast<int32_t>(ARG(0));
    bool full = g_force_full_width_2d;
    if (!full) {
        for (uint32_t c : kFullWidthCalls) {
            if (from == c) { full = true; break; }
        }
    }
    double asp = cur_bb_aspect();
    double w = static_cast<double>(static_cast<int32_t>(guest_call(0x00402BA0u, 0, nullptr, 0)));
    double left = full ? 256.0 : (192.0 * asp);
    double scale = full ? (1.0 / 512.0) : (1.0 / (384.0 * asp));
    rt_fpush(w * (static_cast<double>(x) * MEMF(0x0068E6E0u) - MEMF(0x0068E6DCu) + left) * scale);
    g_esp += 4u;
}

void sub_004579F0(void) {
    float intensity = ARGF(0);
    if (intensity > 0.005f && g_sh3_config.dx12_flashlight_boost != 1.0f) {
        float boosted = intensity * g_sh3_config.dx12_flashlight_boost;
        if (boosted > 2.5f) boosted = 2.5f;
        if (boosted < 0.0f) boosted = 0.0f;
        ARGF(0) = boosted;
    }
    sub_004579F0_gen();
}

void sub_004686A0(void) {
    sub_004686A0_gen();
    if (g_esi >= 0x00400000u && g_esi < 0xF0000000u) {
        float ang = MEMF(g_esi + 0x24u);
        if (ang < 0.0f) ang = -ang;
        if (modern_camera_active() && g_esi == 0x00898420u) {
            float dx = MEMF(0x008983E0u) - MEMF(0x0089E850u);
            float dz = MEMF(0x008983E8u) - MEMF(0x0089E858u);
            float bx = MEMF(0x008983D0u);
            float bz = MEMF(0x008983D8u);
            float dlen = sqrtf(dx * dx + dz * dz);
            float blen = sqrtf(bx * bx + bz * bz);
            if (dlen > 1.0f && blen > 1e-4f) {
                float dot_xz = (dx * bx + dz * bz) / (dlen * blen);
                if (dot_xz < -1.0f) dot_xz = -1.0f;
                if (dot_xz >  1.0f) dot_xz =  1.0f;
                float horiz_ang = acosf(dot_xz);
                if (horiz_ang > 1.38f) {
                    float floor_ang = horiz_ang * 0.95f;
                    if (floor_ang > 3.08f) floor_ang = 3.08f;
                    if (ang < floor_ang) ang = floor_ang;
                }
            }
        }
        MEMF(g_esi + 0x24u) = ang;
    }
}

void sub_0049FAC0(void) {
    if (modern_camera_active() && modern_flashlight_world_occluded()) {
        g_eax = 0u;
        g_esp += 4u;
        return;
    }
    uint32_t view_pos_va = ARG(1);
    float orig_z = 0.0f;
    bool adjusted = false;
    if (view_pos_va >= 0x00400000u && view_pos_va < 0xF0000000u) {
        orig_z = MEMF(view_pos_va + 8u);
        float near_z = MEMF(0x0712C73Cu);
        if (near_z < 10.0f || near_z > 500.0f) near_z = 100.0f;
        float bias = modern_camera_active() ? 220.0f : 80.0f;
        if (orig_z > near_z + 25.0f) {
            float pulled_z = orig_z - bias;
            if (pulled_z < near_z + 25.0f) pulled_z = near_z + 25.0f;
            MEMF(view_pos_va + 8u) = pulled_z;
            adjusted = true;
        }
    }
    sub_0049FAC0_gen();
    if (adjusted) {
        MEMF(view_pos_va + 8u) = orig_z;
    }
    if (getenv("SH3_TEST_DIAG") && (rt_frame % 20 == 0)) {
        rt_log("FLARE_ZTEST f=%d orig_z=%.1f adj=%d ret=%u cnt=%u",
               rt_frame, orig_z, adjusted ? 1 : 0, g_eax & 0xFFu, MEM32(0x008984C0u));
    }
}

void sub_00498110(void) {
    if (modern_camera_active()) {
        g_eax = 1u;
        g_esp += 4u;
        return;
    }
    sub_00498110_gen();
}

void sub_004DD300(void) {
    if (g_sh3_config.show_overlay || rt_is_mouse_captured()) {
        g_esp += 4u;
        return;
    }
    int32_t orig_x = static_cast<int32_t>(MEM32(0x070E6408u));
    if (modern_inventory_active() || modern_options_active() || modern_title_active() ||
        modern_saveload_active() || classic_definitive_options_active()) {
        g_esp += 4u;
        return;
    }
    bool remapped = false;
    if (ws_active()) {
        int32_t full_x = static_cast<int32_t>(std::lround((static_cast<double>(orig_x) - 256.0) * ws_fov_scale() + 256.0));
        MEM32(0x070E6408u) = static_cast<uint32_t>(full_x);
        remapped = true;
    }
    sub_004DD300_gen();
    if (remapped) {
        MEM32(0x070E6408u) = static_cast<uint32_t>(orig_x);
    }
    rt_notify_game_cursor_drawn();
}

void sub_00499160(void) {
    sub_00499160_gen();
    modern_on_camera_post_update();
}

void sub_0060CC90(void) {
    if (modern_want_2d_movement()) {
        g_eax = 1u;
        g_esp += 4u;
        return;
    }
    sub_0060CC90_gen();
}

void sub_00472250(void) {
    sub_00472250_gen();
    modern_on_vpad_post_update();
}

void sub_004D4700(void) {
    if (modern_override_auto_lock()) {
        g_esp += 4u;
        return;
    }
    sub_004D4700_gen();
}

void sub_004C7DC0(void) {
    uint32_t player_va = ARG(0);
    if (modern_override_head_look(player_va)) {
        g_esp += 4u;
        return;
    }
    sub_004C7DC0_gen();
}

void sub_004C8190(void) {
    uint32_t player_va = ARG(0);
    if (modern_override_aim_pitch(player_va)) {
        g_esp += 4u;
        return;
    }
    sub_004C8190_gen();
}

void sub_004ACE10(void) {
    uint32_t atk_va = ARG(0);
    modern_override_bullet_attack(atk_va);
    sub_004ACE10_gen();
}

void sub_004B3D50(void) {
    uint32_t player_va = ARG(0);
    uint32_t out_origin_va = ARG(2);
    uint32_t out_dir_va = ARG(3);
    sub_004B3D50_gen();
    modern_override_weapon_ray(player_va, out_origin_va, out_dir_va);
}

void sub_004B4670(void) {
    sub_004B4670_gen();
    if (g_eax != 0u) {
        uint8_t w = MEM8(0x0712C656u);
        if (!modern_allow_auto_fire_repeat(w)) {
            g_eax = 0u;
        }
    }
}

void sub_0041BAF0(void) {
    if (!ws_active()) { sub_0041BAF0_gen(); return; }
    float orig_side = MEMF(0x0068E6D4u);
    float orig_vbar = MEMF(0x0068A8F0u);
    MEMF(0x0068E6D4u) = 0.0f;
    if (cur_bb_aspect() > 1.5) MEMF(0x0068A8F0u) = 0.0f;
    sub_0041BAF0_gen();
    MEMF(0x0068E6D4u) = orig_side;
    MEMF(0x0068A8F0u) = orig_vbar;
}

void sub_0041BE50(void) {
    if (!ws_active()) { sub_0041BE50_gen(); return; }
    float orig_side = MEMF(0x0068E6D4u);
    MEMF(0x0068E6D4u) = 0.0f;
    sub_0041BE50_gen();
    MEMF(0x0068E6D4u) = orig_side;
}

static bool g_shadow_cam_override_active = false;
static float g_shadow_cam_override[4] = {0.0f, 0.0f, 0.0f, 1.0f};

void sub_0047EAA0(void) {
    uint32_t entity_va = ARG(0);
    uint32_t type_va   = ARG(1);
    uint32_t pos_va    = ARG(2);
    uint32_t dir_va    = ARG(3);
    uint32_t event_flg = ARG(4);
    uint32_t stage     = ARG(5);
    uint32_t room      = ARG(6);

    bool valid_ptrs = (entity_va >= 0x00400000u && entity_va < 0xF0000000u) &&
                      (type_va   >= 0x00400000u && type_va   < 0xF0000000u) &&
                      (pos_va    >= 0x00400000u && pos_va    < 0xF0000000u) &&
                      (dir_va    >= 0x00400000u && dir_va    < 0xF0000000u);
    uint32_t fl_va = MEM32(0x00848AF4u);
    bool fl_ptr_ok = (fl_va >= 0x00400000u && fl_va < 0xF0000000u);
    bool fl_on = fl_ptr_ok && (MEM16(fl_va) != 0u) && (MEM16(fl_va + 2u) != 0u);
    bool ots_active = modern_camera_active();

    if (!valid_ptrs || event_flg != 0u || MEM8(0x0712E051u) != 0u || (!fl_on && !ots_active)) {
        sub_0047EAA0_gen();
        return;
    }

    uint16_t entity_id = MEM16(entity_va + 0x80u);
    bool is_heather_or_weapon = (entity_id == 0x0100u) || (entity_id == 0x0180u) ||
                                (entity_id >= 0x0800u && entity_id <= 0x0981u);
    uint16_t in_type = MEM16(type_va);
    if (!is_heather_or_weapon || in_type == 0u || in_type == 5u) {
        sub_0047EAA0_gen();
        return;
    }

    uint32_t entry_esp = g_esp;
    uint32_t ret_va    = MEM32(entry_esp);
    uint32_t sb = g_ebx, ss = g_esi, sd = g_edi, sbp = g_ebp, sseh = g_seh_ebp;
    uint32_t in_pos[4] = { MEM32(pos_va), MEM32(pos_va + 4u), MEM32(pos_va + 8u), MEM32(pos_va + 12u) };
    uint32_t in_dir[4] = { MEM32(dir_va), MEM32(dir_va + 4u), MEM32(dir_va + 8u), MEM32(dir_va + 12u) };

    auto run_probe = [&](bool force_fl_off, const float *cam_override,
                         uint16_t &out_type, uint32_t out_pos[4], uint32_t out_dir[4]) {
        MEM16(type_va) = in_type;
        for (uint32_t i = 0u; i < 4u; ++i) {
            MEM32(pos_va + i * 4u) = in_pos[i];
            MEM32(dir_va + i * 4u) = in_dir[i];
        }
        g_esp = entry_esp;
        MEM32(entry_esp) = ret_va;
        g_ebx = sb; g_esi = ss; g_edi = sd; g_ebp = sbp; g_seh_ebp = sseh;

        uint16_t saved_fl = 0u;
        if (force_fl_off && fl_ptr_ok) {
            saved_fl = MEM16(fl_va + 2u);
            MEM16(fl_va + 2u) = 0u;
        }
        if (cam_override) {
            g_shadow_cam_override[0] = cam_override[0];
            g_shadow_cam_override[1] = cam_override[1];
            g_shadow_cam_override[2] = cam_override[2];
            g_shadow_cam_override[3] = cam_override[3];
            g_shadow_cam_override_active = true;
        }

        sub_0047EAA0_gen();

        g_shadow_cam_override_active = false;
        if (force_fl_off && fl_ptr_ok) {
            MEM16(fl_va + 2u) = saved_fl;
        }

        out_type = MEM16(type_va);
        for (uint32_t i = 0u; i < 4u; ++i) {
            out_pos[i] = MEM32(pos_va + i * 4u);
            out_dir[i] = MEM32(dir_va + i * 4u);
        }
    };

    uint16_t cur_type = 0u;
    uint32_t cur_pos[4] = {};
    uint32_t cur_dir[4] = {};
    run_probe(false, nullptr, cur_type, cur_pos, cur_dir);

    if (fl_on) {
        uint16_t off_type = 0u;
        uint32_t off_pos[4] = {};
        uint32_t off_dir[4] = {};
        run_probe(true, nullptr, off_type, off_pos, off_dir);
        if (off_type == 3u || off_type == 4u) {
            cur_type = off_type;
            for (uint32_t i = 0u; i < 4u; ++i) {
                cur_pos[i] = off_pos[i];
                cur_dir[i] = off_dir[i];
            }
        }
    }

    if (ots_active && (cur_type == 2u || cur_type == 6u)) {
        static const float kShadowProbeCams[4][4] = {
            { -10000.0f, -1500.0f, -150000.0f, 1.0f },
            {  65000.0f,  -400.0f, -150000.0f, 1.0f },
            {  65000.0f, -6000.0f, -150000.0f, 1.0f },
            {  65000.0f,   -50.0f, -150000.0f, 1.0f },
        };
        for (uint32_t k = 0u; k < 4u; ++k) {
            uint16_t probe_type = 0u;
            uint32_t probe_pos[4] = {};
            uint32_t probe_dir[4] = {};
            run_probe(fl_on, kShadowProbeCams[k], probe_type, probe_pos, probe_dir);
            if (probe_type == 3u || probe_type == 4u) {
                cur_type = probe_type;
                for (uint32_t i = 0u; i < 4u; ++i) {
                    cur_pos[i] = probe_pos[i];
                    cur_dir[i] = probe_dir[i];
                }
                break;
            }
        }
    }

    if (fl_on && stage == 3u &&
        (room == 0x1Fu || room == 0x21u || room == 0xFEu || room == 0xFFu) &&
        (cur_type == 2u || cur_type == 6u)) {
        cur_type = 3u;
        float px = MEMF(entity_va + 0u);
        float py = MEMF(entity_va + 4u) - 10000.0f;
        float pz = MEMF(entity_va + 8u);
        float pw = 1.0f;
        std::memcpy(&cur_pos[0], &px, 4u);
        std::memcpy(&cur_pos[1], &py, 4u);
        std::memcpy(&cur_pos[2], &pz, 4u);
        std::memcpy(&cur_pos[3], &pw, 4u);
        cur_dir[0] = 0u;
        cur_dir[1] = 0x3F800000u;
        cur_dir[2] = 0u;
        cur_dir[3] = 0u;
    }

    MEM16(type_va) = cur_type;
    for (uint32_t i = 0u; i < 4u; ++i) {
        MEM32(pos_va + i * 4u) = cur_pos[i];
        MEM32(dir_va + i * 4u) = cur_dir[i];
    }
}

void sub_0048B3A0(void) {
    if (d3d12_in_portrait_render()) {
        g_eax = 0u;
        g_esp += 4u;
        return;
    }
    sub_0048B3A0_gen();
}

void sub_005E81C0(void) {
    if (!g_sh3_config.modern_mode) {
        modern_inventory_on_frame_end(1u);
        sub_005E81C0_gen();
        return;
    }
    modern_inventory_on_frame_begin();
    sub_005E81C0_gen();
    modern_inventory_on_frame_end(g_eax);
}

void sub_005DAFA0(void) {
    if (!modern_inventory_active()) { sub_005DAFA0_gen(); return; }
    g_esp += 4u;
}

void sub_005DDDC0(void) {
    if (!modern_inventory_active()) { sub_005DDDC0_gen(); return; }
    g_eax = 1u;
    g_esp += 4u;
}

void sub_005DB320(void) {
    if (!modern_inventory_active()) { sub_005DB320_gen(); return; }
    modern_inventory_record_cmd_draw(ARG(0), ARG(1));
    g_esp += 4u;
}

void sub_005DE810(void) {
    if (!modern_inventory_active()) { sub_005DE810_gen(); return; }
    modern_inventory_record_item_info(g_eax);
    g_esp += 4u;
}

void sub_005DDA70(void) {
    if (!modern_inventory_active()) { sub_005DDA70_gen(); return; }
    g_esp += 4u;
}

void sub_005DDB60(void) {
    if (!modern_inventory_active()) { sub_005DDB60_gen(); return; }
    g_esp += 4u;
}

void sub_005DCF70(void) {
    if (!modern_inventory_active()) { sub_005DCF70_gen(); return; }
    g_eax = 1u;
    g_esp += 4u;
}

void sub_005DD170(void) {
    if (modern_inventory_active()) {
        modern_inventory_record_examine_draw();
    }
    sub_005DD170_gen();
}

void sub_005DBD80(void) {
    if (modern_inventory_active()) {
        modern_inventory_record_radio_vol_draw();
    }
    sub_005DBD80_gen();
}

void sub_005DE3E0(void) {
    if (!modern_inventory_active()) { sub_005DE3E0_gen(); return; }
    float x = MEMF(g_esp + 8u);
    float y = MEMF(g_esp + 12u);
    float s = MEMF(g_esp + 20u);
    modern_inventory_adjust_item_sprite(g_eax, &x, &y, &s);
    MEMF(g_esp + 8u)  = x;
    MEMF(g_esp + 12u) = y;
    MEMF(g_esp + 20u) = s;
    sub_005DE3E0_gen();
}

void sub_005DE580(void) {
    if (modern_inventory_active() && MEM32(g_esp) == 0x005DF715u) {
        g_eax = 0u;
        g_esp += 4u;
        return;
    }
    sub_005DE580_gen();
}

void sub_005ECED0(void) {
    if (modern_inventory_active()) {
        uint32_t max_bars = ARG(11);
        uint32_t cur_bars = ARG(9);
        modern_inventory_record_radio_meter(cur_bars, max_bars);
        g_eax = 0u;
        g_esp += 4u;
        return;
    }
    sub_005ECED0_gen();
}

void sub_005D97D0(void) {
    if (!modern_inventory_active()) { sub_005D97D0_gen(); return; }
    g_eax = modern_inventory_mouse_input(ARG(0), ARG(1));
    g_esp += 4u;
}

void sub_005D9A50(void) {
    if (!modern_inventory_active()) { sub_005D9A50_gen(); return; }
    g_eax = modern_inventory_cmd_mouse_input(g_esi, g_ebx);
    g_esp += 4u;
}

void sub_005DBC30(void) {
    if (!modern_inventory_active()) { sub_005DBC30_gen(); return; }
    g_eax = modern_inventory_step_list(g_eax, g_ecx, ARG(0), ARG(1));
    g_esp += 4u;
}

void sub_005D7620(void) {
    uint32_t ret_va = MEM32(g_esp);
    if (g_sh3_config.modern_mode && ret_va >= 0x005D8E80u && ret_va < 0x005D9200u) {
        modern_title_mark_bg_frame();
        g_esp += 4u;
        return;
    }
    sub_005D7620_gen();
}

void sub_005D80C0(void) {
    if (!g_sh3_config.modern_mode) { sub_005D80C0_gen(); return; }
    g_eax = modern_title_main_menu_tick(ARG(0));
    g_esp += 4u;
}

void sub_005D83E0(void) {
    if (!g_sh3_config.modern_mode) { sub_005D83E0_gen(); return; }
    g_eax = modern_title_action_level_tick(ARG(0));
    g_esp += 4u;
}

void sub_005D8760(void) {
    if (!g_sh3_config.modern_mode) { sub_005D8760_gen(); return; }
    g_eax = modern_title_riddle_level_tick(ARG(0));
    g_esp += 4u;
}

void sub_00596190(void) {
    if (!g_sh3_config.modern_mode) { sub_00596190_gen(); return; }
    uint32_t draw_en  = ARG(0);
    uint32_t show_lst = ARG(2);
    uint32_t lst_foc  = ARG(3);
    uint32_t show_det = ARG(5);
    uint32_t show_yn  = ARG(6);
    uint32_t show_st  = ARG(7);
    guest_call(0x005FAAD0u, 0, nullptr, 0);
    modern_saveload_on_draw(draw_en, show_lst, lst_foc, show_det, show_yn, show_st);
    g_esp += 4u;
}

void sub_00597640(void) {
    if (!g_sh3_config.modern_mode) { sub_00597640_gen(); return; }
    g_eax = modern_saveload_list_input_tick();
    g_esp += 4u;
}

void sub_00597600(void) {
    if (!g_sh3_config.modern_mode) { sub_00597600_gen(); return; }
    g_eax = modern_saveload_confirm_input_tick();
    g_esp += 4u;
}

void sub_00593080(void) {
    if (!g_sh3_config.modern_mode) { sub_00593080_gen(); return; }
    g_eax = modern_saveload_status_dismiss_tick();
    g_esp += 4u;
}

void sub_005D7290(void) {
    if (modern_boot_splash_tick()) {
        g_esp += 4u;
        return;
    }
    sub_005D7290_gen();
}

void sub_005E88B0(void) {
    if (!g_sh3_config.modern_mode || MEM8(0x00BCC218u) == 0u) {
        dsound_set_world_audio_paused(false);
        sub_005E88B0_gen();
        return;
    }
    g_eax = modern_pause_menu_tick();
    g_esp += 4u;
}

void sub_005FE340(void) {
    modern_stage_mes_guard_tick(false);
    sub_005FE340_gen();
    if (g_sh3_config.modern_mode) {
        modern_subtitle_on_page_loaded();
    }
}

void sub_005FE510(void) {
    modern_stage_mes_guard_tick(false);
    uint8_t pre_flags = MEM8(0x070C9378u);
    uint16_t pre_mode = MEM16(0x070C9390u);
    sub_005FE510_gen();
    if (g_sh3_config.modern_mode) {
        bool allow = ((pre_flags & 0x22u) == 0u) && (pre_mode != 5u) &&
                     (MEM16(0x070C9390u) == pre_mode);
        modern_subtitle_input_tick(allow);
    }
}

void sub_005FCE20(void) {
    if (g_sh3_config.modern_mode && modern_subtitle_should_suppress_vanilla()) {
        modern_subtitle_mark_draw_frame();
        g_eax = 0u;
        g_esp += 4u;
        return;
    }
    sub_005FCE20_gen();
}

void sub_00471800(void) {
    if (g_shadow_cam_override_active) {
        uint32_t out_va = ARG(0);
        MEMF(out_va + 0u)  = g_shadow_cam_override[0];
        MEMF(out_va + 4u)  = g_shadow_cam_override[1];
        MEMF(out_va + 8u)  = g_shadow_cam_override[2];
        MEMF(out_va + 12u) = g_shadow_cam_override[3];
        g_eax = out_va;
        g_esp += 4u;
        return;
    }
    if (MEM32(g_esp) == 0x0046CB49u) {
        float lis[4] = {};
        if (modern_get_audio_listener_pos(lis)) {
            uint32_t out_va = ARG(0);
            MEMF(out_va + 0u)  = lis[0];
            MEMF(out_va + 4u)  = lis[1];
            MEMF(out_va + 8u)  = lis[2];
            MEMF(out_va + 12u) = lis[3];
            g_eax = out_va;
            g_esp += 4u;
            return;
        }
    }
    sub_00471800_gen();
}

void sub_004A0500(void) {
    uint32_t ret_va = MEM32(g_esp);
    if (modern_camera_active() &&
        (ret_va == 0x0046CE76u || ret_va == 0x0046D066u ||
         ret_va == 0x004A2614u || ret_va == 0x004A28D0u)) {
        g_eax = modern_get_audio_view_matrix_va();
        g_esp += 4u;
        return;
    }
    sub_004A0500_gen();
}

void sub_0060BAE0(void) {
    uint32_t ret_va = MEM32(g_esp);
    if (modern_camera_active() &&
        (ret_va == 0x0046CE90u || ret_va == 0x0046D080u ||
         ret_va == 0x004A262Eu || ret_va == 0x004A28EAu)) {
        uint32_t vec_va = ARG(0);
        float vx = MEMF(vec_va + 0u);
        float vz = MEMF(vec_va + 8u);
        double angle = modern_audio_azimuth_from_view_pos(vx, vz);
        g_eax = vec_va;
        g_fp_top = (g_fp_top + 7u) & 7u;
        g_fp_stack[g_fp_top] = angle;
        g_esp += 4u;
        return;
    }
    sub_0060BAE0_gen();
}

void sub_00495B60(void) {
    uint32_t from = MEM32(g_esp);
    uint8_t type = MEM8(0x00897E38u), done = MEM8(0x00897E3Cu);
    bool fade_in = (type == 5u || type == 9u || type == 13u);
    if (fade_in && (from == 0x005E88E2u || from == 0x005E88F7u)) MEM8(0x00897E3Cu) = 1u;
    sub_00495B60_gen();
    MEM8(0x00897E3Cu) = done;
}

recomp_func_t recomp_lookup_manual(uint32_t va) {
    switch (va) {
    case 0x00661D20u: return sub_00661D20;
    case 0x0066F9C0u: return sub_0066F9C0;
    case 0x00402B60u: return sub_00402B60;
    case 0x004193A0u: return sub_004193A0;
    case 0x00419760u: return sub_00419760;
    case 0x0041B2C0u: return sub_0041B2C0;
    case 0x0041BAF0u: return sub_0041BAF0;
    case 0x0041BE50u: return sub_0041BE50;
    case 0x0043AB80u: return sub_0043AB80;
    case 0x0043ABC0u: return sub_0043ABC0;
    case 0x004579F0u: return sub_004579F0;
    case 0x004686A0u: return sub_004686A0;
    case 0x00471800u: return sub_00471800;
    case 0x00472250u: return sub_00472250;
    case 0x00472EA0u: return sub_00472EA0;
    case 0x00473030u: return sub_00473030;
    case 0x00474260u: return sub_00474260;
    case 0x0047EAA0u: return sub_0047EAA0;
    case 0x0048B3A0u: return sub_0048B3A0;
    case 0x00495B60u: return sub_00495B60;
    case 0x00498110u: return sub_00498110;
    case 0x00499160u: return sub_00499160;
    case 0x0049FAC0u: return sub_0049FAC0;
    case 0x004A0500u: return sub_004A0500;
    case 0x004A66F0u: return sub_004A66F0;
    case 0x004A79C0u: return sub_004A79C0;
    case 0x004ACE10u: return sub_004ACE10;
    case 0x004B3D50u: return sub_004B3D50;
    case 0x004B4670u: return sub_004B4670;
    case 0x004C7DC0u: return sub_004C7DC0;
    case 0x004C8190u: return sub_004C8190;
    case 0x004D4700u: return sub_004D4700;
    case 0x004DC770u: return sub_004DC770;
    case 0x004DD300u: return sub_004DD300;
    case 0x00593080u: return sub_00593080;
    case 0x00596190u: return sub_00596190;
    case 0x00597600u: return sub_00597600;
    case 0x00597640u: return sub_00597640;
    case 0x005D7290u: return sub_005D7290;
    case 0x005D7620u: return sub_005D7620;
    case 0x005D80C0u: return sub_005D80C0;
    case 0x005D83E0u: return sub_005D83E0;
    case 0x005D8760u: return sub_005D8760;
    case 0x005D97D0u: return sub_005D97D0;
    case 0x005D9A50u: return sub_005D9A50;
    case 0x005DAFA0u: return sub_005DAFA0;
    case 0x005DB320u: return sub_005DB320;
    case 0x005DBC30u: return sub_005DBC30;
    case 0x005DBD80u: return sub_005DBD80;
    case 0x005DCF70u: return sub_005DCF70;
    case 0x005DD170u: return sub_005DD170;
    case 0x005DDA70u: return sub_005DDA70;
    case 0x005DDB60u: return sub_005DDB60;
    case 0x005DDDC0u: return sub_005DDDC0;
    case 0x005DE3E0u: return sub_005DE3E0;
    case 0x005DE580u: return sub_005DE580;
    case 0x005DE810u: return sub_005DE810;
    case 0x005E2300u: return sub_005E2300;
    case 0x005E4310u: return sub_005E4310;
    case 0x005E5BF0u: return sub_005E5BF0;
    case 0x005E62A0u: return sub_005E62A0;
    case 0x005E68F0u: return sub_005E68F0;
    case 0x005E81C0u: return sub_005E81C0;
    case 0x005E88B0u: return sub_005E88B0;
    case 0x005ECED0u: return sub_005ECED0;
    case 0x005F0950u: return sub_005F0950;
    case 0x005FCE20u: return sub_005FCE20;
    case 0x005FE340u: return sub_005FE340;
    case 0x005FE510u: return sub_005FE510;
    case 0x00603930u: return sub_00603930;
    case 0x00603AF0u: return sub_00603AF0;
    case 0x006040E0u: return sub_006040E0;
    case 0x0060BAE0u: return sub_0060BAE0;
    case 0x0060CC90u: return sub_0060CC90;
    case 0x0060DA50u: return sub_0060DA50;
    case 0x00682BA0u: return sub_00682BA0;
    default: return nullptr;
    }
}

}

void game_init(void) {
    CreateDirectoryA("savedata", nullptr);

    host_arena_commit(kScratchVa, 0x1000u);
    strcpy(static_cast<char *>(GPTR(kStrWindowedVa)), "\\hWindowed");
    strcpy(static_cast<char *>(GPTR(kStrBorderlessVa)), "\\hBorderless");
    strcpy(static_cast<char *>(GPTR(kStrFullscreenVa)), "\\hFull Screen");

    g_pending_screen_mode = g_sh3_config.screen_mode;
    g_orig_screen_mode = g_sh3_config.screen_mode;

    rt_log("game_init: display=%ux%u render=%ux%u screen_mode=%d vsync=%d fps_cap=%d hor_plus=%d",
           g_sh3_config.default_game_w, g_sh3_config.default_game_h,
           g_sh3_config.render_res_w, g_sh3_config.render_res_h,
           g_sh3_config.screen_mode, g_sh3_config.vsync ? 1 : 0,
           g_sh3_config.fps_cap, g_sh3_config.widescreen_fix ? 1 : 0);
}
