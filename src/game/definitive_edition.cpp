#include "definitive_edition.h"
#include "definitive_ui.h"
#include "game_config.h"
#include "../runtime/rt.h"

#include <SDL3/SDL.h>
#include "imgui.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

static constexpr uint32_t kScratchRotVa      = 0x0EC00200u;
static constexpr uint32_t kScratchMatVa      = 0x0EC00240u;
static constexpr uint32_t kScratchRayStartVa = 0x0EC00280u;
static constexpr uint32_t kScratchRayEndVa   = 0x0EC00290u;
static constexpr uint32_t kScratchRayHitVa   = 0x0EC00300u;
static constexpr uint32_t kScratchAudioViewVa = 0x0EC00400u;

static constexpr float kPi = 3.14159265358979323846f;
static constexpr float kTwoPi = 6.28318530717958647692f;

struct GuestCallGuard {
    uint32_t eax, ecx, edx, ebx, esi, edi, ebp, seh_ebp;
    int fp_top;
    double fp_stack[8];

    GuestCallGuard()
        : eax(g_eax), ecx(g_ecx), edx(g_edx), ebx(g_ebx),
          esi(g_esi), edi(g_edi), ebp(g_ebp), seh_ebp(g_seh_ebp),
          fp_top(g_fp_top) {
        memcpy(fp_stack, g_fp_stack, sizeof(fp_stack));
    }
    ~GuestCallGuard() {
        g_eax = eax; g_ecx = ecx; g_edx = edx; g_ebx = ebx;
        g_esi = esi; g_edi = edi; g_ebp = ebp; g_seh_ebp = seh_ebp;
        g_fp_top = fp_top;
        memcpy(g_fp_stack, fp_stack, sizeof(fp_stack));
    }
};

struct ModernState {
    bool initialized = false;
    bool was_cam_active = false;
    uint32_t last_room_id = 0xFFFFFFFFu;
    float last_player_pos[3] = {};

    float cam_yaw = 0.0f;
    float cam_pitch = -0.01f;
    float aim_blend = 0.0f;
    float cur_dist = 575.0f;
    float cur_shoulder = 205.0f;
    float cur_col_dist = 575.0f;
    float cur_col_shoulder = 205.0f;
    float cur_focal = 448.0f;
    float saved_vanilla_focal = 448.0f;
    float saved_vanilla_near_z = 100.0f;
    bool shown_intro_hint = false;

    float cam_eye[3] = {};
    float cam_fwd[3] = {0.0f, 0.0f, 1.0f};
    float cam_right[3] = {1.0f, 0.0f, 0.0f};
    float cam_up[3] = {0.0f, -1.0f, 0.0f};

    bool has_aim_point = false;
    bool aim_on_enemy = false;
    float aim_world_pt[3] = {};
    float move_spread = 0.0f;
    float fire_recoil = 0.0f;

    bool prev_lmb = false;
    bool prev_rmb = false;
    bool prev_r_key = false;
    bool prev_pad_run = false;
    bool pad_sprint_toggle = false;
    float pad_idle_timer = 0.0f;
    bool is_aiming = false;
    bool prev_2d_mode = false;
    bool idle_body_turning = false;
    bool init_test_yaw_set = false;
    float init_test_yaw = 0.0f;
    int last_cam_tick_frame = -100;
    Uint64 last_cam_tick_ms = 0;
    Uint64 last_perf_counter = 0;
    Uint64 last_vpad_perf = 0;
    Uint64 last_head_perf = 0;

    Uint64 next_auto_shot_perf = 0;
    Uint64 last_auto_shot_perf = 0;
    uint8_t last_auto_weapon = 0xFFu;

    float melee_hold_sec = 0.0f;
    bool melee_heavy_fired = false;
    bool melee_was_moving = false;
    uint8_t last_melee_weapon = 0xFFu;
};

static ModernState g_m;

static void sync_sh3_2d_facing_cache(uint32_t h, float yaw) {
    if (h >= 0x00400000u && h < 0xF0000000u) {
        MEMF(h + 0x124u) = yaw;
    }
    MEMF(0x00BB2EA8u) = yaw;
    MEMF(0x00BB2EACu) = yaw;
    MEM32(0x00BB2EB0u) = 0u;
    MEMF(0x00BB2EB4u) = yaw;
    MEM8(0x0712C134u) = 0u;
    MEM8(0x0712C135u) = 0xFFu;
}

static float wrap_angle(float a) {
    while (a > kPi) a -= kTwoPi;
    while (a < -kPi) a += kTwoPi;
    return a;
}

static float lerp_f(float a, float b, float t) {
    return a + (b - a) * t;
}

static float clamp_f(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float u32_to_f(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, 4);
    return f;
}

static uint32_t f_to_u32(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, 4);
    return u;
}

static float fov_deg_to_focal(float fov_deg) {
    fov_deg = clamp_f(fov_deg, 30.0f, 115.0f);
    float rad = fov_deg * (kPi / 180.0f);
    float t = tanf(rad * 0.5f);
    return (t > 1e-4f) ? clamp_f(256.0f / t, 140.0f, 1200.0f) : 448.0f;
}

static bool sys_flag_set(int bit) {
    uint32_t word = MEM32(0x070E66A0u + static_cast<uint32_t>(bit >> 5) * 4u);
    return ((word >> (bit & 31)) & 1u) != 0;
}

bool modern_in_active_gameplay(void) {
    if (!g_xbox_mem_offset) return false;
    uint32_t st1 = MEM32(0x00BCC660u);
    uint32_t flags0 = MEM32(0x070E66A0u);
    uint32_t cam_mode = MEM32(0x0712C750u);
    uint32_t h = MEM32(0x0712C100u);

    if (st1 != 5u) return false;
    if (MEM8(0x00BCC634u) != 0u) return false;
    if (modern_options_active()) return false;
    if (modern_choice_prompt_active()) return false;
    if (cam_mode != 0u) return false;
    if ((flags0 & 0x000010FEu) != 0u) return false;
    if (h < 0x00400000u || h > 0xF0000000u) return false;

    return true;
}

bool modern_gameplay_ticking(void) {
    if (!modern_in_active_gameplay()) return false;
    if (g_m.last_cam_tick_ms == 0u) return false;
    Uint64 elapsed = SDL_GetTicks() - g_m.last_cam_tick_ms;
    return elapsed <= 150u;
}

bool modern_camera_active(void) {
    return g_sh3_config.camera_mode != CAM_ORIGINAL && modern_in_active_gameplay();
}

bool modern_free_aim_active(void) {
    return g_sh3_config.free_aim && modern_camera_active();
}

bool modern_keys_active(void) {
    return true;
}

bool modern_is_aiming(void) {
    return modern_camera_active() && (g_m.is_aiming || (MEM8(0x0089E8AFu) != 0u));
}

bool modern_pad_sprint_active(void) {
    if (!modern_in_active_gameplay()) return false;
    bool run_btn = dinput_pad_bind_down(g_sh3_config.pad_run);
    if (g_sh3_config.pad_run == PAD_L3 || g_sh3_config.pad_run == PAD_R3) {
        return run_btn || g_m.pad_sprint_toggle;
    }
    return run_btn;
}

static constexpr uint32_t kRayFlagsCamera = 0x0000083Eu;
static constexpr uint32_t kRayFlagsBullet = 0x0100021Fu;

struct Sh3RayHit {
    uint32_t type = 0u;
    float pt[3] = {};
    float nrm[3] = {};
    float dist = 0.0f;
    uint32_t entity = 0u;
};

static bool cast_sh3_ray(uint32_t player_va, const float start[3], const float end[3],
                         uint32_t flags, Sh3RayHit *out_hit) {
    MEMF(kScratchRayStartVa + 0) = start[0];
    MEMF(kScratchRayStartVa + 4) = start[1];
    MEMF(kScratchRayStartVa + 8) = start[2];
    MEMF(kScratchRayStartVa + 12) = 1.0f;

    MEMF(kScratchRayEndVa + 0) = end[0];
    MEMF(kScratchRayEndVa + 4) = end[1];
    MEMF(kScratchRayEndVa + 8) = end[2];
    MEMF(kScratchRayEndVa + 12) = 1.0f;

    memset(GPTR(kScratchRayHitVa), 0, 0x80);
    uint32_t args[5] = {kScratchRayHitVa, player_va, kScratchRayStartVa, kScratchRayEndVa, flags};
    guest_call(0x004B1A10u, 5, args, 0);

    uint32_t htype = MEM32(kScratchRayHitVa);
    if (out_hit) {
        *out_hit = {};
        out_hit->type = htype;
    }
    if (htype == 1u || htype == 2u) {
        float hx = MEMF(kScratchRayHitVa + 0x04u);
        float hy = MEMF(kScratchRayHitVa + 0x08u);
        float hz = MEMF(kScratchRayHitVa + 0x0Cu);
        if (out_hit) {
            out_hit->pt[0] = hx;
            out_hit->pt[1] = hy;
            out_hit->pt[2] = hz;
            if (htype == 1u) {
                float nx = MEMF(kScratchRayHitVa + 0x14u);
                float ny = MEMF(kScratchRayHitVa + 0x18u);
                float nz = MEMF(kScratchRayHitVa + 0x1Cu);
                float nl = sqrtf(nx * nx + ny * ny + nz * nz);
                if (nl > 1e-4f) {
                    out_hit->nrm[0] = nx / nl;
                    out_hit->nrm[1] = ny / nl;
                    out_hit->nrm[2] = nz / nl;
                }
            }
            float dx = hx - start[0], dy = hy - start[1], dz = hz - start[2];
            out_hit->dist = sqrtf(dx * dx + dy * dy + dz * dz);
        }
        return true;
    }
    if (htype == 3u) {
        uint32_t ent = MEM32(kScratchRayHitVa + 0x04u);
        float hx = MEMF(kScratchRayHitVa + 0x08u);
        float hy = MEMF(kScratchRayHitVa + 0x0Cu);
        float hz = MEMF(kScratchRayHitVa + 0x10u);
        if (out_hit) {
            out_hit->entity = ent;
            out_hit->pt[0] = hx;
            out_hit->pt[1] = hy;
            out_hit->pt[2] = hz;
            float dx = hx - start[0], dy = hy - start[1], dz = hz - start[2];
            out_hit->dist = sqrtf(dx * dx + dy * dy + dz * dz);
        }
        return true;
    }
    return false;
}

static bool cast_cam_world_ray(uint32_t player_va, const float start[3], const float end[3],
                               Sh3RayHit *out_hit) {
    Sh3RayHit rh{};
    if (cast_sh3_ray(player_va, start, end, kRayFlagsCamera, &rh) && (rh.type == 1u || rh.type == 2u)) {
        if (out_hit) *out_hit = rh;
        return true;
    }
    return false;
}

bool modern_flashlight_world_occluded(void) {
    if (!modern_camera_active()) return false;
    uint32_t h = MEM32(0x0712C100u);
    if (h < 0x00400000u || h >= 0xF0000000u) return false;
    float emit[3] = {MEMF(0x008983E0u), MEMF(0x008983E4u), MEMF(0x008983E8u)};
    float dx = emit[0] - g_m.cam_eye[0];
    float dy = emit[1] - g_m.cam_eye[1];
    float dz = emit[2] - g_m.cam_eye[2];
    float total_d = sqrtf(dx * dx + dy * dy + dz * dz);
    if (total_d < 10.0f) return false;

    GuestCallGuard guard;
    Sh3RayHit rh{};
    if (cast_cam_world_ray(h, g_m.cam_eye, emit, &rh)) {
        if (rh.dist < total_d - 40.0f) {
            return true;
        }
    }
    return false;
}

static float compute_bullet_start_t(uint32_t player_va, const float eye[3], const float fwd[3]) {
    float t_start = 45.0f;
    if (player_va >= 0x00400000u && player_va < 0xF0000000u) {
        float cx = MEMF(player_va + 0x00u) - eye[0];
        float cy = (MEMF(player_va + 0x04u) - 680.0f) - eye[1];
        float cz = MEMF(player_va + 0x08u) - eye[2];
        float t_heather = cx * fwd[0] + cy * fwd[1] + cz * fwd[2];
        t_start = clamp_f(t_heather - 120.0f, 45.0f, 560.0f);
    }
    if (t_start > 55.0f) {
        float p0[3] = {eye[0] + fwd[0] * 40.0f, eye[1] + fwd[1] * 40.0f, eye[2] + fwd[2] * 40.0f};
        float p1[3] = {eye[0] + fwd[0] * t_start, eye[1] + fwd[1] * t_start, eye[2] + fwd[2] * t_start};
        Sh3RayHit wall{};
        if (cast_sh3_ray(player_va, p0, p1, kRayFlagsBullet, &wall) && (wall.type == 1u || wall.type == 2u)) {
            t_start = 40.0f;
        }
    }
    return t_start;
}

static void update_crosshair_target(uint32_t player_va) {
    const float max_dist = 24000.0f;
    float t_start = compute_bullet_start_t(player_va, g_m.cam_eye, g_m.cam_fwd);
    float ray_start[3] = {
        g_m.cam_eye[0] + g_m.cam_fwd[0] * t_start,
        g_m.cam_eye[1] + g_m.cam_fwd[1] * t_start,
        g_m.cam_eye[2] + g_m.cam_fwd[2] * t_start,
    };
    float ray_end[3] = {
        g_m.cam_eye[0] + g_m.cam_fwd[0] * max_dist,
        g_m.cam_eye[1] + g_m.cam_fwd[1] * max_dist,
        g_m.cam_eye[2] + g_m.cam_fwd[2] * max_dist,
    };

    float best_pt[3] = {ray_end[0], ray_end[1], ray_end[2]};
    bool hit_enemy = false;

    Sh3RayHit rh{};
    if (cast_sh3_ray(player_va, ray_start, ray_end, kRayFlagsBullet, &rh)) {
        best_pt[0] = rh.pt[0];
        best_pt[1] = rh.pt[1];
        best_pt[2] = rh.pt[2];
        if (rh.type == 3u && rh.entity >= 0x00400000u && rh.entity < 0xF0000000u) {
            uint16_t etype = MEM16(rh.entity + 0x80u);
            float hp = MEMF(rh.entity + 0x180u);
            if ((etype & 0xFF00u) == 0x0200u && hp > 0.0f) {
                hit_enemy = true;
            }
        }
    }

    g_m.aim_world_pt[0] = best_pt[0];
    g_m.aim_world_pt[1] = best_pt[1];
    g_m.aim_world_pt[2] = best_pt[2];
    g_m.has_aim_point = true;
    g_m.aim_on_enemy = hit_enemy;
}

static bool weapon_is_shootable_gun(uint8_t w);
static bool weapon_uses_ammo(uint8_t w);
static void read_current_ammo(uint8_t w, int *out_loaded, int *out_reserve, bool *out_infinite);

static void restore_vanilla_camera_params(void) {
    if (g_m.was_cam_active) {
        GuestCallGuard guard;
        MEMF(0x0712C73Cu) = g_m.saved_vanilla_near_z;
        uint32_t farg = f_to_u32(g_m.saved_vanilla_focal);
        guest_call(0x004A0F20u, 1, &farg, 0);
        MEMF(0x0712C42Cu) = 0.0f;
        MEMF(0x0712C430u) = 0.0f;
        MEMF(0x0712C43Cu) = 0.0f;
        uint32_t h = MEM32(0x0712C100u);
        if (h >= 0x00400000u && h < 0xF0000000u) {
            MEMF(h + 0x1F8u) = 0.0f;
            MEMF(h + 0x1FCu) = 0.0f;
            MEMF(h + 0x208u) = 0.0f;
            MEMF(h + 0x218u) = 0.0f;
            MEMF(h + 0x21Cu) = 0.0f;
            MEMF(h + 0x2A0u) = 0.0f;
            MEMF(h + 0x2A4u) = 0.0f;
        }
        g_m.was_cam_active = false;
    }
    rt_set_mouse_capture(false);
}

void modern_on_camera_post_update(void) {
    g_m.last_cam_tick_frame = rt_frame;
    g_m.last_cam_tick_ms = SDL_GetTicks();
    if (modern_in_active_gameplay() && !g_m.shown_intro_hint) {
        g_m.shown_intro_hint = true;
    }
    if (!modern_camera_active()) {
        restore_vanilla_camera_params();
        g_m.has_aim_point = false;
        g_m.aim_on_enemy = false;
        return;
    }

    rt_set_mouse_capture(!g_sh3_config.show_overlay && rt_window_focused());

    Uint64 now_perf = SDL_GetPerformanceCounter();
    Uint64 perf_freq = SDL_GetPerformanceFrequency();
    float dt = 1.0f / 60.0f;
    if (g_m.last_perf_counter != 0 && perf_freq > 0 && now_perf >= g_m.last_perf_counter) {
        dt = static_cast<float>(static_cast<double>(now_perf - g_m.last_perf_counter) / static_cast<double>(perf_freq));
        dt = clamp_f(dt, 0.0001f, 0.05f);
    }
    g_m.last_perf_counter = now_perf;

    uint32_t h = MEM32(0x0712C100u);
    float px = MEMF(h + 0x00u);
    float py = MEMF(h + 0x04u);
    float pz = MEMF(h + 0x08u);
    float h_yaw = MEMF(h + 0x14u);
    uint32_t room_id = MEM32(0x00897E48u);

    bool room_changed = (room_id != g_m.last_room_id);
    float tele_dx = px - g_m.last_player_pos[0];
    float tele_dz = pz - g_m.last_player_pos[2];
    bool teleported = (tele_dx * tele_dx + tele_dz * tele_dz) > (2500.0f * 2500.0f);

    if (!g_m.was_cam_active || !g_m.initialized || room_changed || teleported) {
        if (!g_m.was_cam_active) {
            float cur_f = MEMF(0x0712C720u);
            g_m.saved_vanilla_focal = (cur_f >= 100.0f && cur_f <= 2000.0f) ? cur_f : 448.0f;
            float cur_nz = MEMF(0x0712C73Cu);
            g_m.saved_vanilla_near_z = (cur_nz >= 20.0f && cur_nz <= 500.0f) ? cur_nz : 100.0f;
        }
        g_m.cam_yaw = wrap_angle(h_yaw);
        g_m.cam_pitch = -0.01f;
        g_m.cur_dist = 575.0f;
        g_m.cur_shoulder = 205.0f;
        g_m.cur_col_dist = 575.0f;
        g_m.cur_col_shoulder = 205.0f;
        g_m.cur_focal = fov_deg_to_focal(g_sh3_config.fov_ots);
        g_m.initialized = true;
        g_m.was_cam_active = true;
        g_m.idle_body_turning = false;
        g_m.last_room_id = room_id;
        sync_sh3_2d_facing_cache(h, g_m.cam_yaw);
        float dump_x = 0.0f, dump_y = 0.0f;
        rt_consume_mouse_delta(&dump_x, &dump_y);
    }
    g_m.last_player_pos[0] = px;
    g_m.last_player_pos[1] = py;
    g_m.last_player_pos[2] = pz;

    float mdx = 0.0f, mdy = 0.0f;
    rt_consume_mouse_delta(&mdx, &mdy);
    float rx = 0.0f, ry = 0.0f;
    dinput_get_right_stick(&rx, &ry);

    bool aiming = g_m.is_aiming || (MEM8(0x0089E8AFu) != 0u);
    float aim_mult = aiming ? 0.65f : 1.0f;
    float m_sens = g_sh3_config.mouse_sensitivity * aim_mult;
    float c_sens = g_sh3_config.controller_sensitivity * aim_mult;
    float y_sign = g_sh3_config.invert_y ? 1.0f : -1.0f;

    g_m.cam_yaw = wrap_angle(g_m.cam_yaw + mdx * 0.0024f * m_sens + rx * 2.35f * c_sens * dt);
    g_m.cam_pitch = clamp_f(g_m.cam_pitch + (mdy * 0.0024f * m_sens + ry * 1.85f * c_sens * dt) * y_sign,
                            -1.22f, 1.22f);

    if (const char *tcam = getenv("SH3_TEST_CAM")) {
        float ty_off = 0.0f, tp = 0.0f;
        if (strncmp(tcam, "init:", 5) == 0 && sscanf(tcam + 5, "%f,%f", &ty_off, &tp) == 2) {
            if (!g_m.init_test_yaw_set) {
                g_m.init_test_yaw = h_yaw;
                g_m.init_test_yaw_set = true;
            }
            g_m.cam_yaw = wrap_angle(g_m.init_test_yaw + ty_off);
            g_m.cam_pitch = clamp_f(tp, -1.22f, 1.22f);
        } else if (sscanf(tcam, "%f,%f", &ty_off, &tp) == 2) {
            g_m.cam_yaw = wrap_angle(h_yaw + ty_off);
            g_m.cam_pitch = clamp_f(tp, -1.22f, 1.22f);
        }
    }

    float aim_target = aiming ? 1.0f : 0.0f;
    float alpha = 1.0f - expf(-14.0f * dt);
    float col_ease_out = 1.0f - expf(-10.0f * dt);
    g_m.aim_blend = lerp_f(g_m.aim_blend, aim_target, alpha);
    g_m.fire_recoil = std::max(0.0f, g_m.fire_recoil - dt * 5.0f);

    float move_mag = MEMF(0x0089E8BCu);
    g_m.move_spread = lerp_f(g_m.move_spread, clamp_f(move_mag, 0.0f, 1.0f), 1.0f - expf(-10.0f * dt));

    GuestCallGuard guard;

    MEMF(kScratchRotVa + 0) = g_m.cam_pitch;
    MEMF(kScratchRotVa + 4) = g_m.cam_yaw;
    MEMF(kScratchRotVa + 8) = 0.0f;
    MEMF(kScratchRotVa + 12) = 1.0f;

    memcpy(GPTR(kScratchMatVa), GPTR(0x006B0980u), 64);
    uint32_t rot_args[2] = {kScratchRotVa, kScratchMatVa};
    guest_call(0x004BDC60u, 2, rot_args, 0);

    float *mat = static_cast<float *>(GPTR(kScratchMatVa));
    float right[3] = {mat[0], mat[1], mat[2]};
    float up[3]    = {mat[4], mat[5], mat[6]};
    float fwd[3]   = {mat[8], mat[9], mat[10]};
    g_m.cam_right[0] = right[0]; g_m.cam_right[1] = right[1]; g_m.cam_right[2] = right[2];
    g_m.cam_up[0]    = up[0];    g_m.cam_up[1]    = up[1];    g_m.cam_up[2]    = up[2];
    g_m.cam_fwd[0]   = fwd[0];   g_m.cam_fwd[1]   = fwd[1];   g_m.cam_fwd[2]   = fwd[2];

    float desired_shoulder = lerp_f(205.0f, 225.0f, g_m.aim_blend);
    float desired_dist = lerp_f(575.0f, 505.0f, g_m.aim_blend);
    float spine_h = lerp_f(790.0f, 775.0f, g_m.aim_blend);
    g_m.cur_shoulder = lerp_f(g_m.cur_shoulder, desired_shoulder, alpha);
    g_m.cur_dist = lerp_f(g_m.cur_dist, desired_dist, alpha);

    float spine[3] = {px, py - spine_h, pz};
    const float shoulder_pad = 135.0f;
    float sh_reach = g_m.cur_shoulder + shoulder_pad;
    float target_col_shoulder = g_m.cur_shoulder;
    {
        static const float kShOff[5][2] = {
            {0.0f, 0.0f}, {0.0f, 55.0f}, {0.0f, -55.0f}, {55.0f, 0.0f}, {-55.0f, 0.0f}
        };
        for (int i = 0; i < 5; i++) {
            float end_p[3] = {
                spine[0] + right[0] * sh_reach + fwd[0] * kShOff[i][0] + up[0] * kShOff[i][1],
                spine[1] + right[1] * sh_reach + fwd[1] * kShOff[i][0] + up[1] * kShOff[i][1],
                spine[2] + right[2] * sh_reach + fwd[2] * kShOff[i][0] + up[2] * kShOff[i][1],
            };
            Sh3RayHit rh{};
            if (cast_cam_world_ray(h, spine, end_p, &rh)) {
                float proj = (rh.pt[0] - spine[0]) * right[0]
                           + (rh.pt[1] - spine[1]) * right[1]
                           + (rh.pt[2] - spine[2]) * right[2];
                float safe_s = clamp_f(proj - shoulder_pad, 0.0f, g_m.cur_shoulder);
                if (safe_s < target_col_shoulder) target_col_shoulder = safe_s;
            }
        }
    }
    if (target_col_shoulder < g_m.cur_col_shoulder) {
        g_m.cur_col_shoulder = target_col_shoulder;
    } else {
        g_m.cur_col_shoulder = lerp_f(g_m.cur_col_shoulder, target_col_shoulder, col_ease_out);
    }
    float pivot[3] = {
        spine[0] + right[0] * g_m.cur_col_shoulder,
        spine[1] + right[1] * g_m.cur_col_shoulder,
        spine[2] + right[2] * g_m.cur_col_shoulder,
    };

    const float back_pad = 125.0f;
    const float probe_w = 110.0f;
    const float probe_h = 72.0f;
    float pull_reach = g_m.cur_dist + back_pad;
    float target_col_dist = g_m.cur_dist;
    {
        static const float kFrustumOff[9][2] = {
            { 0.00f,  0.00f},
            { 1.00f,  0.00f}, {-1.00f,  0.00f},
            { 0.00f,  1.00f}, { 0.00f, -1.00f},
            { 0.78f,  0.78f}, {-0.78f,  0.78f},
            { 0.78f, -0.78f}, {-0.78f, -0.78f},
        };
        for (int i = 0; i < 9; i++) {
            float ox = right[0] * (kFrustumOff[i][0] * probe_w) + up[0] * (kFrustumOff[i][1] * probe_h);
            float oy = right[1] * (kFrustumOff[i][0] * probe_w) + up[1] * (kFrustumOff[i][1] * probe_h);
            float oz = right[2] * (kFrustumOff[i][0] * probe_w) + up[2] * (kFrustumOff[i][1] * probe_h);
            float end_p[3] = {
                pivot[0] - fwd[0] * pull_reach + ox,
                pivot[1] - fwd[1] * pull_reach + oy,
                pivot[2] - fwd[2] * pull_reach + oz,
            };
            Sh3RayHit rh{};
            if (cast_cam_world_ray(h, pivot, end_p, &rh)) {
                float dx = end_p[0] - pivot[0], dy = end_p[1] - pivot[1], dz = end_p[2] - pivot[2];
                float rlen = sqrtf(dx * dx + dy * dy + dz * dz);
                float frac = (rlen > 1e-3f) ? clamp_f(rh.dist / rlen, 0.0f, 1.0f) : 0.0f;
                float safe_d = clamp_f(frac * pull_reach - back_pad, 35.0f, g_m.cur_dist);
                if (safe_d < target_col_dist) target_col_dist = safe_d;
            }
        }
        static const float kSpineOff[5][2] = {
            {0.0f, 0.0f}, {65.0f, 0.0f}, {-65.0f, 0.0f}, {0.0f, 45.0f}, {0.0f, -45.0f}
        };
        for (int i = 0; i < 5; i++) {
            float ox = right[0] * kSpineOff[i][0] + up[0] * kSpineOff[i][1];
            float oy = right[1] * kSpineOff[i][0] + up[1] * kSpineOff[i][1];
            float oz = right[2] * kSpineOff[i][0] + up[2] * kSpineOff[i][1];
            float end_p[3] = {
                pivot[0] - fwd[0] * pull_reach + ox,
                pivot[1] - fwd[1] * pull_reach + oy,
                pivot[2] - fwd[2] * pull_reach + oz,
            };
            Sh3RayHit rh{};
            if (cast_cam_world_ray(h, spine, end_p, &rh)) {
                float proj = (pivot[0] - rh.pt[0]) * fwd[0]
                           + (pivot[1] - rh.pt[1]) * fwd[1]
                           + (pivot[2] - rh.pt[2]) * fwd[2];
                float safe_d = clamp_f(proj - back_pad, 35.0f, g_m.cur_dist);
                if (safe_d < target_col_dist) target_col_dist = safe_d;
            }
        }
    }
    if (target_col_dist < g_m.cur_col_dist) {
        g_m.cur_col_dist = target_col_dist;
    } else {
        g_m.cur_col_dist = lerp_f(g_m.cur_col_dist, target_col_dist, col_ease_out);
    }
    float eye[3] = {
        pivot[0] - fwd[0] * g_m.cur_col_dist,
        pivot[1] - fwd[1] * g_m.cur_col_dist,
        pivot[2] - fwd[2] * g_m.cur_col_dist,
    };

    for (int iter = 0; iter < 2; iter++) {
        const float dirs[6][3] = {
            { right[0],  right[1],  right[2]},
            {-right[0], -right[1], -right[2]},
            { up[0],     up[1],     up[2]},
            {-up[0],    -up[1],    -up[2]},
            {-fwd[0],   -fwd[1],   -fwd[2]},
            { fwd[0],    fwd[1],    fwd[2]},
        };
        const float radii[6] = {115.0f, 115.0f, 75.0f, 75.0f, 110.0f, 60.0f};
        bool pushed = false;
        for (int k = 0; k < 6; k++) {
            float probe_end[3] = {
                eye[0] + dirs[k][0] * radii[k],
                eye[1] + dirs[k][1] * radii[k],
                eye[2] + dirs[k][2] * radii[k],
            };
            Sh3RayHit rh{};
            if (cast_cam_world_ray(h, eye, probe_end, &rh) && rh.dist < radii[k] - 1.0f) {
                float pen = radii[k] - rh.dist;
                float opp_end[3] = {
                    eye[0] - dirs[k][0] * (pen + 25.0f),
                    eye[1] - dirs[k][1] * (pen + 25.0f),
                    eye[2] - dirs[k][2] * (pen + 25.0f),
                };
                Sh3RayHit opp{};
                float allowed = pen;
                if (cast_cam_world_ray(h, eye, opp_end, &opp)) {
                    allowed = std::min(pen, std::max(0.0f, opp.dist * 0.5f));
                }
                if (allowed > 0.5f) {
                    eye[0] -= dirs[k][0] * allowed;
                    eye[1] -= dirs[k][1] * allowed;
                    eye[2] -= dirs[k][2] * allowed;
                    pushed = true;
                }
            }
        }
        if (!pushed) break;
    }
    {
        Sh3RayHit sight{};
        if (cast_cam_world_ray(h, spine, eye, &sight)) {
            float dx = eye[0] - spine[0], dy = eye[1] - spine[1], dz = eye[2] - spine[2];
            float total = sqrtf(dx * dx + dy * dy + dz * dz);
            if (total > 10.0f && sight.dist < total - 5.0f) {
                float safe_frac = clamp_f(std::max(25.0f, sight.dist - 55.0f) / total, 0.05f, 0.92f);
                eye[0] = lerp_f(spine[0], eye[0], safe_frac);
                eye[1] = lerp_f(spine[1], eye[1], safe_frac);
                eye[2] = lerp_f(spine[2], eye[2], safe_frac);
            }
        }
    }

    float target_fov = lerp_f(g_sh3_config.fov_ots, g_sh3_config.fov_aim, g_m.aim_blend);

    g_m.cam_eye[0] = eye[0];
    g_m.cam_eye[1] = eye[1];
    g_m.cam_eye[2] = eye[2];

    mat[12] = eye[0];
    mat[13] = eye[1];
    mat[14] = eye[2];
    mat[15] = 1.0f;

    float tight_t = clamp_f((g_m.cur_col_dist - 160.0f) / 280.0f, 0.0f, 1.0f);
    float desired_near_z = lerp_f(32.0f, std::min(g_m.saved_vanilla_near_z, 75.0f), tight_t);
    MEMF(0x0712C73Cu) = desired_near_z;

    float target_focal = fov_deg_to_focal(target_fov);
    g_m.cur_focal = lerp_f(g_m.cur_focal, target_focal, alpha);
    uint32_t focal_arg = f_to_u32(g_m.cur_focal);
    guest_call(0x004A0F20u, 1, &focal_arg, 0);

    uint32_t set_args[2] = {0u, kScratchMatVa};
    guest_call(0x004718B0u, 2, set_args, 0);
    guest_call(0x00471860u, 0, nullptr, 0);

    MEMF(0x0089E850u) = eye[0];
    MEMF(0x0089E854u) = eye[1];
    MEMF(0x0089E858u) = eye[2];
    MEMF(0x0089E85Cu) = 1.0f;
    MEMF(0x0089E860u) = g_m.cam_pitch;
    MEMF(0x0089E864u) = g_m.cam_yaw;
    MEMF(0x0089E868u) = 0.0f;

    MEMF(0x0711A660u) = eye[0];
    MEMF(0x0711A664u) = eye[1];
    MEMF(0x0711A668u) = eye[2];
    MEMF(0x0711A66Cu) = 1.0f;
    MEMF(0x0711A69Cu) = eye[0] + fwd[0] * 1000.0f;
    MEMF(0x0711A6A0u) = eye[1] + fwd[1] * 1000.0f;
    MEMF(0x0711A6A4u) = eye[2] + fwd[2] * 1000.0f;
    MEMF(0x0711A6A8u) = 1.0f;
    MEMF(0x0711A6B8u) = g_m.cam_pitch;
    MEMF(0x0711A6BCu) = g_m.cam_yaw;
    MEMF(0x0712C12Cu) = g_m.cam_yaw;
    MEMF(0x0712C130u) = g_m.cam_yaw;
    MEM8(0x0712C134u) = 0u;
    MEM8(0x0712C135u) = 0u;

    update_crosshair_target(h);

    if (getenv("SH3_TEST_DIAG") && (rt_frame % 20 == 0)) {
        int l_mag = 0, l_res = 0; bool l_inf = false;
        uint8_t cur_w = MEM8(0x0712C656u);
        read_current_ammo(cur_w, &l_mag, &l_res, &l_inf);
        rt_log("DIAG f=%d t=%.2f pos=(%.0f,%.0f,%.0f) hyaw=%.2f cyaw=%.2f cpitch=%.2f head=(%.2f,%.2f) turn=%d dist=%.0f/%.0f sh=%.0f w=%u mag=%d/%d st=%u ready=%u aimB=%.2f",
               rt_frame, rt_elapsed_sec(), px, py, pz, h_yaw, g_m.cam_yaw, g_m.cam_pitch,
               MEMF(h + 0x1F8u), MEMF(h + 0x1FCu), g_m.idle_body_turning ? 1 : 0,
               g_m.cur_col_dist, g_m.cur_dist, g_m.cur_col_shoulder,
               cur_w, l_mag, l_res, MEM32(0x0712C18Cu), MEM8(0x0089E8AFu), g_m.aim_blend);
    }
}

bool modern_get_audio_listener_pos(float out_pos[4]) {
    if (!modern_camera_active() || !out_pos) return false;
    uint32_t h = MEM32(0x0712C100u);
    if (h < 0x00400000u || h >= 0xF0000000u) return false;
    float lx = MEMF(h + 0x00u);
    float ly = MEMF(h + 0x04u) - 790.0f;
    float lz = MEMF(h + 0x08u);
    if (!std::isfinite(lx) || !std::isfinite(ly) || !std::isfinite(lz)) return false;
    out_pos[0] = lx;
    out_pos[1] = ly;
    out_pos[2] = lz;
    out_pos[3] = 1.0f;
    return true;
}

uint32_t modern_get_audio_view_matrix_va(void) {
    float lis[4] = {};
    if (!modern_get_audio_listener_pos(lis)) return 0x00B7F5B0u;

    const float *v = static_cast<const float *>(GPTR(0x00B7F5B0u));
    float *a = static_cast<float *>(GPTR(kScratchAudioViewVa));
    memcpy(a, v, 64);
    a[12] = -(lis[0] * v[0] + lis[1] * v[4] + lis[2] * v[8]);
    a[13] = -(lis[0] * v[1] + lis[1] * v[5] + lis[2] * v[9]);
    a[14] = -(lis[0] * v[2] + lis[1] * v[6] + lis[2] * v[10]);
    a[15] = 1.0f;
    return kScratchAudioViewVa;
}

double modern_audio_azimuth_from_view_pos(float vx, float vz) {
    static constexpr float kHeadRadius = 280.0f;
    float z_eff = sqrtf(vz * vz + kHeadRadius * kHeadRadius);
    if (vz < 0.0f) z_eff = -z_eff;
    return atan2(static_cast<double>(vx), static_cast<double>(z_eff));
}

static void try_trigger_reload(void) {
    uint8_t w = MEM8(0x0712C656u);
    if (w != 1u && w != 2u && w != 3u && w != 8u && w != 15u && w != 16u) return;
    if (MEM16(0x0712C64Au) != 0u) return;
    if (MEM8(0x0712C662u) != 0u) return;

    uint32_t st = MEM32(0x0712C18Cu);
    if (st == 0x1Au || st == 0x1Bu || st == 0x1Cu || st == 0x1Eu || st == 0x23u || st == 0x24u) return;

    uint8_t eq_w = MEM8(0x0712CABFu);
    if (eq_w == 0u) eq_w = w;
    int16_t item = static_cast<int16_t>(MEM16(0x006BDD24u + static_cast<uint32_t>(eq_w) * 2u));
    if (item < 9 || item > 12) return;

    int mag_cap = static_cast<int>(static_cast<int8_t>(MEM8(0x006BDD17u + static_cast<uint32_t>(item))));
    int loaded = 0, reserve = 0;
    bool inf = false;
    read_current_ammo(w, &loaded, &reserve, &inf);
    if (inf || mag_cap <= 0 || loaded >= mag_cap || reserve <= 0) return;

    GuestCallGuard guard;
    uint32_t arg0 = 0u;
    uint32_t new_loaded = guest_call(0x00497860u, 1, &arg0, 0) & 0xFFFFu;
    if (static_cast<int>(new_loaded) <= loaded) return;

    MEM32(0x0712C644u) = new_loaded;
    uint32_t act = 0x0Fu;
    guest_call(0x00496240u, 1, &act, 0);
    rt_log("Reload triggered (weapon=%u): %d -> %u", w, loaded, new_loaded);
}

bool modern_want_2d_movement(void) {
    if (!modern_camera_active()) return false;
    bool aiming = g_m.is_aiming || (MEM8(0x0089E8AFu) != 0u);
    return !aiming;
}

static bool classic_pad_btn_is_bound(uint8_t btn) {
    return g_sh3_config.pad_aim == btn ||
           g_sh3_config.pad_fire == btn ||
           g_sh3_config.pad_interact == btn ||
           g_sh3_config.pad_run == btn ||
           g_sh3_config.pad_reload == btn ||
           g_sh3_config.pad_flashlight == btn ||
           g_sh3_config.pad_inventory == btn ||
           g_sh3_config.pad_map == btn ||
           g_sh3_config.pad_pause == btn ||
           g_sh3_config.pad_free_look == btn ||
           g_sh3_config.pad_cancel == btn;
}

void modern_on_vpad_post_update(void) {
    Uint64 now_perf = SDL_GetPerformanceCounter();
    Uint64 perf_freq = SDL_GetPerformanceFrequency();
    float vdt = 1.0f / 60.0f;
    if (g_m.last_vpad_perf != 0u && perf_freq > 0u && now_perf >= g_m.last_vpad_perf) {
        vdt = static_cast<float>(static_cast<double>(now_perf - g_m.last_vpad_perf) / static_cast<double>(perf_freq));
        vdt = clamp_f(vdt, 0.0001f, 0.05f);
    }
    g_m.last_vpad_perf = now_perf;

    if (!modern_camera_active()) {
        g_m.prev_lmb = false;
        g_m.prev_rmb = false;
        g_m.is_aiming = false;
        g_m.prev_2d_mode = false;
        g_m.idle_body_turning = false;
        g_m.melee_hold_sec = 0.0f;
        g_m.melee_heavy_fired = false;
        g_m.melee_was_moving = false;
        g_m.last_melee_weapon = 0xFFu;
        if (MEM8(0x0089E8A8u) == 0u) {
            g_m.next_auto_shot_perf = 0u;
            g_m.last_auto_shot_perf = 0u;
        }
        bool in_gp = modern_in_active_gameplay() &&
                     !modern_pause_menu_active() &&
                     !modern_options_active() &&
                     !modern_title_active() &&
                     !modern_saveload_active() &&
                     !modern_inventory_active() &&
                     !classic_definitive_options_active();
        if (!in_gp) {
            g_m.prev_r_key = false;
            g_m.prev_pad_run = false;
            g_m.pad_sprint_toggle = false;
            g_m.pad_idle_timer = 0.0f;
            return;
        }

        float lx = 0.0f, ly = 0.0f;
        dinput_get_left_stick(&lx, &ly);
        float lstick_mag = clamp_f(sqrtf(lx * lx + ly * ly), 0.0f, 1.0f);

        float rx = 0.0f, ry = 0.0f;
        dinput_get_right_stick(&rx, &ry);
        float rstick_mag = clamp_f(sqrtf(rx * rx + ry * ry), 0.0f, 1.0f);

        bool aiming = dinput_pad_bind_down(g_sh3_config.pad_aim) || (MEM8(0x0089E8AFu) != 0u);

        bool r_down = modern_kb_mouse_bind_down(g_sh3_config.key_reload) || dinput_pad_bind_down(g_sh3_config.pad_reload);
        if (r_down && !g_m.prev_r_key) {
            try_trigger_reload();
        }
        g_m.prev_r_key = r_down;

        {
            bool pad_run_down = dinput_pad_bind_down(g_sh3_config.pad_run);
            if (g_sh3_config.pad_run == PAD_L3 || g_sh3_config.pad_run == PAD_R3) {
                if (pad_run_down && !g_m.prev_pad_run && !aiming) {
                    g_m.pad_sprint_toggle = !g_m.pad_sprint_toggle;
                    g_m.pad_idle_timer = 0.0f;
                }
                if (aiming) {
                    g_m.pad_sprint_toggle = false;
                    g_m.pad_idle_timer = 0.0f;
                } else if (!pad_run_down && lstick_mag < 0.12f) {
                    g_m.pad_idle_timer += vdt;
                    if (g_m.pad_idle_timer > 0.35f) {
                        g_m.pad_sprint_toggle = false;
                    }
                } else {
                    g_m.pad_idle_timer = 0.0f;
                }
            } else {
                g_m.pad_sprint_toggle = false;
                g_m.pad_idle_timer = 0.0f;
            }
            g_m.prev_pad_run = pad_run_down;
        }

        if (lstick_mag > 0.0f) {
            MEMF(0x0089E894u) = lx;
            MEMF(0x0089E898u) = ly;
            MEM8(0x0089E8A4u) = 1u;
            MEMF(0x0089E8B8u) = atan2f(lx, -ly);
            MEMF(0x0089E8BCu) = lstick_mag;
            MEM8(0x0089E8A7u) = (lx < -0.05f) ? 0xFFu : ((lx > 0.05f) ? 1u : 0u);
            MEM8(0x0089E880u) = 0u;
            MEM8(0x0089E881u) = 0u;
            MEM8(0x0089E882u) = 0u;
            MEM8(0x0089E883u) = 0u;
        }

        bool pad_search = dinput_pad_bind_down(g_sh3_config.pad_free_look) ||
                          (!classic_pad_btn_is_bound(PAD_LB) && dinput_pad_bind_down(PAD_LB));
        bool rstick_look = (!aiming && rstick_mag > 0.08f);
        if (pad_search || rstick_look) {
            MEM8(0x0089E886u) = 1u;
            MEM8(0x0089E8AEu) = 1u;
        }
        if (rstick_mag > 0.0f && (MEM8(0x0089E8AEu) != 0u)) {
            float ry_use = g_sh3_config.invert_y ? -ry : ry;
            MEMF(0x0089E89Cu) = rx;
            MEMF(0x0089E8A0u) = ry_use;
            MEMF(0x0089E8B0u) = atan2f(rx, -ry_use);
            MEMF(0x0089E8B4u) = rstick_mag;
        }
        return;
    }

    float lx = 0.0f, ly = 0.0f;
    dinput_get_left_stick(&lx, &ly);
    float lstick_mag = clamp_f(sqrtf(lx * lx + ly * ly), 0.0f, 1.0f);
    bool kb_fwd   = modern_kb_mouse_bind_down(g_sh3_config.key_forward);
    bool kb_back  = modern_kb_mouse_bind_down(g_sh3_config.key_backward);
    bool kb_left  = modern_kb_mouse_bind_down(g_sh3_config.key_left);
    bool kb_right = modern_kb_mouse_bind_down(g_sh3_config.key_right);
    bool player_moving_now = kb_fwd || kb_back || kb_left || kb_right || (fabsf(lx) > 0.22f) || (fabsf(ly) > 0.22f);

    bool lmb = modern_kb_mouse_bind_down(g_sh3_config.key_fire) || dinput_pad_bind_down(g_sh3_config.pad_fire);
    bool rmb = modern_kb_mouse_bind_down(g_sh3_config.key_aim)  || dinput_pad_bind_down(g_sh3_config.pad_aim);
    bool lmb_edge = (lmb && !g_m.prev_lmb);
    bool lmb_release = (!lmb && g_m.prev_lmb);

    MEM8(0x0089E886u) = 0u;
    MEM8(0x0089E8AEu) = 0u;

    if (rmb) {
        MEM8(0x0089E887u) = 1u;
        MEM8(0x0089E8AFu) = 1u;
    }
    bool aiming = rmb || (MEM8(0x0089E8AFu) != 0u);
    g_m.is_aiming = aiming;

    uint8_t cur_w = MEM8(0x0712C656u);
    if (cur_w != g_m.last_melee_weapon) {
        g_m.melee_hold_sec = 0.0f;
        g_m.melee_heavy_fired = false;
        g_m.melee_was_moving = false;
        g_m.last_melee_weapon = cur_w;
    }
    bool is_melee = (cur_w == 0u || cur_w == 4u || cur_w == 5u || cur_w == 6u ||
                     cur_w == 7u || cur_w == 9u || cur_w == 13u || cur_w == 14u);
    bool has_walk_atk = (cur_w == 5u || cur_w == 6u || cur_w == 9u || cur_w == 13u || cur_w == 14u);

    if (is_melee) {
        static constexpr float kMeleeHeavyHoldSec = 0.26f;
        if (MEM8(0x0089E8A8u) == 0u) {
            g_m.next_auto_shot_perf = 0u;
            g_m.last_auto_shot_perf = 0u;
        }
        if (lmb) {
            if (lmb_edge) {
                g_m.melee_hold_sec = 0.0f;
                g_m.melee_heavy_fired = false;
                g_m.melee_was_moving = player_moving_now;
            } else {
                g_m.melee_hold_sec += vdt;
                if (!g_m.melee_heavy_fired && player_moving_now) {
                    g_m.melee_was_moving = true;
                }
            }
            MEM8(0x0089E884u) = 1u;
            MEMF(0x0089EB0Cu) = g_m.melee_hold_sec;
            if (g_m.melee_hold_sec >= kMeleeHeavyHoldSec) {
                g_m.melee_heavy_fired = true;
                MEM8(0x0089E8A8u) = 1u;
                MEM8(0x0089E8A9u) = 0u;
                MEM8(0x0089E8AAu) = 0u;
                MEM8(0x0089E8ABu) = 1u;
            } else {
                MEM8(0x0089E8A8u) = 0u;
                MEM8(0x0089E8A9u) = 0u;
                MEM8(0x0089E8AAu) = 0u;
                MEM8(0x0089E8ABu) = lmb_edge ? 1u : 0u;
            }
        } else if (lmb_release) {
            MEM8(0x0089E884u) = 0u;
            MEMF(0x0089EB0Cu) = 0.0f;
            MEM8(0x0089E8A8u) = 0u;
            MEM8(0x0089E8ABu) = 0u;
            if (!g_m.melee_heavy_fired) {
                bool do_walk_atk = has_walk_atk && (g_m.melee_was_moving || player_moving_now);
                MEM8(0x0089E8A9u) = do_walk_atk ? 0u : 1u;
                MEM8(0x0089E8AAu) = do_walk_atk ? 1u : 0u;
            } else {
                MEM8(0x0089E8A9u) = 0u;
                MEM8(0x0089E8AAu) = 0u;
            }
            g_m.melee_hold_sec = 0.0f;
            g_m.melee_heavy_fired = false;
            g_m.melee_was_moving = false;
        } else {
            g_m.melee_hold_sec = 0.0f;
            g_m.melee_heavy_fired = false;
            g_m.melee_was_moving = false;
            if (aiming) {
                MEM8(0x0089E884u) = 0u;
                MEM8(0x0089E8A8u) = 0u;
                MEM8(0x0089E8A9u) = 0u;
                MEM8(0x0089E8AAu) = 0u;
                MEM8(0x0089E8ABu) = 0u;
                MEMF(0x0089EB0Cu) = 0.0f;
            }
        }
    } else if (lmb) {
        MEM8(0x0089E884u) = 1u;
        MEM8(0x0089E8A8u) = 1u;
        MEM8(0x0089E8AAu) = 0u;
        if (lmb_edge) {
            MEM8(0x0089E8A9u) = 1u;
            MEM8(0x0089E8ABu) = 1u;
        }
    } else {
        if (MEM8(0x0089E8A8u) == 0u) {
            g_m.next_auto_shot_perf = 0u;
            g_m.last_auto_shot_perf = 0u;
        }
    }

    bool r_down = modern_kb_mouse_bind_down(g_sh3_config.key_reload) || dinput_pad_bind_down(g_sh3_config.pad_reload);
    if (r_down && !g_m.prev_r_key) {
        try_trigger_reload();
    }
    g_m.prev_r_key = r_down;

    {
        bool pad_run_down = dinput_pad_bind_down(g_sh3_config.pad_run);
        if (g_sh3_config.pad_run == PAD_L3 || g_sh3_config.pad_run == PAD_R3) {
            if (pad_run_down && !g_m.prev_pad_run && !aiming) {
                g_m.pad_sprint_toggle = !g_m.pad_sprint_toggle;
                g_m.pad_idle_timer = 0.0f;
            }
            if (aiming) {
                g_m.pad_sprint_toggle = false;
                g_m.pad_idle_timer = 0.0f;
            } else if (!pad_run_down && lstick_mag < 0.12f) {
                g_m.pad_idle_timer += vdt;
                if (g_m.pad_idle_timer > 0.35f) {
                    g_m.pad_sprint_toggle = false;
                }
            } else {
                g_m.pad_idle_timer = 0.0f;
            }
        } else {
            g_m.pad_sprint_toggle = false;
            g_m.pad_idle_timer = 0.0f;
        }
        g_m.prev_pad_run = pad_run_down;
    }

    uint32_t h = MEM32(0x0712C100u);
    bool want_2d = modern_want_2d_movement();
    if (h >= 0x00400000u && h < 0xF0000000u) {
        if (want_2d && !g_m.prev_2d_mode) {
            sync_sh3_2d_facing_cache(h, MEMF(h + 0x14u));
        }

        if (want_2d) {
            float kx = (modern_kb_mouse_bind_down(g_sh3_config.key_right) ? 1.0f : 0.0f) - (modern_kb_mouse_bind_down(g_sh3_config.key_left) ? 1.0f : 0.0f);
            float ky = (modern_kb_mouse_bind_down(g_sh3_config.key_backward) ? 1.0f : 0.0f) - (modern_kb_mouse_bind_down(g_sh3_config.key_forward) ? 1.0f : 0.0f);
            float mv_x = 0.0f, mv_y = 0.0f, mv_mag = 0.0f;
            if (kx != 0.0f || ky != 0.0f) {
                float klen = sqrtf(kx * kx + ky * ky);
                mv_x = kx / klen;
                mv_y = ky / klen;
                mv_mag = 1.0f;
            } else if (lstick_mag > 0.0f) {
                mv_x = lx;
                mv_y = ly;
                mv_mag = lstick_mag;
            }
            if (mv_mag > 0.0f) {
                g_m.idle_body_turning = false;
                MEMF(0x0089E894u) = mv_x;
                MEMF(0x0089E898u) = mv_y;
                MEM8(0x0089E8A4u) = 1u;
                MEMF(0x0089E8B8u) = atan2f(mv_x, -mv_y);
                MEMF(0x0089E8BCu) = mv_mag;
                MEM8(0x0089E880u) = 0u;
                MEM8(0x0089E881u) = 0u;
                MEM8(0x0089E882u) = 0u;
                MEM8(0x0089E883u) = 0u;
            } else if (g_m.initialized && g_m.was_cam_active) {
                bool free_look = modern_kb_mouse_bind_down(g_sh3_config.key_free_look) ||
                                 (g_sh3_config.key_free_look == 0x38u && dinput_key_down(SDL_SCANCODE_RALT)) ||
                                 dinput_pad_bind_down(g_sh3_config.pad_free_look);
                uint32_t st = MEM32(0x0712C18Cu);
                bool can_idle_turn = !free_look
                                  && (st == 0u || st == 1u)
                                  && (MEMF(0x0089E8BCu) < 0.05f)
                                  && (MEM8(0x0712C662u) == 0u)
                                  && (MEM16(0x0712C64Au) == 0u);
                if (!can_idle_turn) {
                    g_m.idle_body_turning = false;
                } else {
                    float cur_yaw = MEMF(h + 0x14u);
                    float diff = wrap_angle(g_m.cam_yaw - cur_yaw);
                    constexpr float kNeckBoneLimit = 0.96f;
                    constexpr float kBodyAligned   = 0.08f;
                    if (fabsf(diff) > kNeckBoneLimit) {
                        g_m.idle_body_turning = true;
                    }
                    if (g_m.idle_body_turning) {
                        float step = diff * (1.0f - expf(-5.5f * vdt));
                        float max_step = 4.6f * vdt;
                        float min_step = 0.95f * vdt;
                        if (fabsf(step) > max_step) {
                            step = (step > 0.0f) ? max_step : -max_step;
                        } else if (fabsf(diff) > kBodyAligned && fabsf(step) < min_step) {
                            step = (diff > 0.0f) ? std::min(diff, min_step) : std::max(diff, -min_step);
                        }
                        float next_yaw = wrap_angle(cur_yaw + step);
                        MEMF(h + 0x14u) = next_yaw;
                        sync_sh3_2d_facing_cache(h, next_yaw);
                        if (fabsf(wrap_angle(g_m.cam_yaw - next_yaw)) <= kBodyAligned) {
                            g_m.idle_body_turning = false;
                        }
                    }
                }
            }
        } else if (aiming) {
            g_m.idle_body_turning = false;
            float kx = (kb_right ? 1.0f : 0.0f) - (kb_left ? 1.0f : 0.0f);
            float ky = (kb_back  ? 1.0f : 0.0f) - (kb_fwd  ? 1.0f : 0.0f);
            bool kb_any = (kx != 0.0f || ky != 0.0f);

            bool want_left = false, want_right = false;
            float move_y = 0.0f;
            if (kb_any) {
                if (ky != 0.0f) {
                    move_y = ky;
                } else if (kx < 0.0f) {
                    want_left = true;
                } else if (kx > 0.0f) {
                    want_right = true;
                }
            } else {
                float ax = fabsf(lx), ay = fabsf(ly);
                if (ax > 0.22f && ax > ay) {
                    want_left  = (lx < 0.0f);
                    want_right = (lx > 0.0f);
                } else if (ay > 0.22f) {
                    move_y = ly;
                }
            }

            MEMF(0x0089E894u) = 0.0f;
            MEM8(0x0089E880u) = 0u;
            MEM8(0x0089E881u) = 0u;
            MEM8(0x0089E882u) = 0u;
            MEM8(0x0089E883u) = 0u;

            if (want_left) {
                MEM8(0x0089E889u) = 1u;
                MEM8(0x0089E888u) = 0u;
                MEM8(0x0089E8A5u) = (MEM8(0x0089E8C9u) == 0u) ? 8u : 4u;
                MEMF(0x0089E898u) = 0.0f;
                MEMF(0x0089E8BCu) = 0.0f;
            } else if (want_right) {
                MEM8(0x0089E888u) = 1u;
                MEM8(0x0089E889u) = 0u;
                MEM8(0x0089E8A5u) = (MEM8(0x0089E8C8u) == 0u) ? 2u : 1u;
                MEMF(0x0089E898u) = 0.0f;
                MEMF(0x0089E8BCu) = 0.0f;
            } else if (fabsf(move_y) > 0.15f) {
                MEM8(0x0089E888u) = 0u;
                MEM8(0x0089E889u) = 0u;
                MEM8(0x0089E8A5u) = 0u;
                MEMF(0x0089E898u) = move_y;
                MEM8(0x0089E8A4u) = 1u;
                MEMF(0x0089E8BCu) = clamp_f(fabsf(move_y), 0.0f, 1.0f);
            } else {
                MEM8(0x0089E888u) = 0u;
                MEM8(0x0089E889u) = 0u;
                MEM8(0x0089E8A5u) = 0u;
                MEMF(0x0089E898u) = 0.0f;
                MEMF(0x0089E8BCu) = 0.0f;
            }

            if (g_m.initialized && g_m.was_cam_active) {
                float cur_yaw = MEMF(h + 0x14u);
                float diff = wrap_angle(g_m.cam_yaw - cur_yaw);
                float aim_turn = 1.0f - expf(-16.0f * vdt);
                MEMF(h + 0x14u) = wrap_angle(cur_yaw + diff * aim_turn);
            }
        }
    }

    g_m.prev_2d_mode = want_2d;
    g_m.prev_lmb = lmb;
    g_m.prev_rmb = rmb;
}

bool modern_override_auto_lock(void) {
    if (!modern_free_aim_active()) return false;
    return true;
}

bool modern_override_head_look(uint32_t player_va) {
    if (!modern_camera_active() || !g_m.initialized || !g_m.was_cam_active) {
        g_m.last_head_perf = 0u;
        return false;
    }
    if (player_va < 0x00400000u || player_va >= 0xF0000000u) return false;
    if (player_va != MEM32(0x0712C100u)) return false;

    Uint64 now_perf = SDL_GetPerformanceCounter();
    Uint64 perf_freq = SDL_GetPerformanceFrequency();
    float hdt = 1.0f / 60.0f;
    if (g_m.last_head_perf != 0u && perf_freq > 0u && now_perf >= g_m.last_head_perf) {
        hdt = static_cast<float>(static_cast<double>(now_perf - g_m.last_head_perf) / static_cast<double>(perf_freq));
        hdt = clamp_f(hdt, 0.0001f, 0.05f);
    }
    g_m.last_head_perf = now_perf;

    uint32_t st = MEM32(0x0712C18Cu);
    bool disabled = (st == 0x1Au || st == 0x1Bu || st == 0x1Cu || st == 0x1Eu
                  || st == 0x23u || st == 0x24u || st == 0x29u
                  || MEM8(0x0712C662u) != 0u || MEM16(0x0712C64Au) != 0u);

    bool free_look = modern_kb_mouse_bind_down(g_sh3_config.key_free_look) ||
                     (g_sh3_config.key_free_look == 0x38u && dinput_key_down(SDL_SCANCODE_RALT)) ||
                     dinput_pad_bind_down(g_sh3_config.pad_free_look);
    if (free_look && !disabled) {
        return true;
    }

    float target_pitch = 0.0f;
    float target_yaw = 0.0f;
    if (!disabled) {
        float h_yaw = MEMF(player_va + 0x14u);
        float horiz = sqrtf(g_m.cam_fwd[0] * g_m.cam_fwd[0] + g_m.cam_fwd[2] * g_m.cam_fwd[2]);
        float look_yaw = (horiz > 0.05f) ? atan2f(g_m.cam_fwd[0], g_m.cam_fwd[2]) : g_m.cam_yaw;
        float look_pitch = -atan2f(g_m.cam_fwd[1], std::max(horiz, 1e-4f));
        float rel_yaw = wrap_angle(look_yaw - h_yaw);

        bool aiming = g_m.is_aiming || (MEM8(0x0089E8AFu) != 0u);
        bool is_gun = weapon_is_shootable_gun(MEM8(0x0712C656u));

        float weight = 1.0f;
        bool is_moving = (MEMF(0x0089E8BCu) > 0.05f) && !aiming;
        if (is_moving) {
            float abs_ry = fabsf(rel_yaw);
            if (abs_ry > 1.75f) {
                weight = clamp_f(1.0f - (abs_ry - 1.75f) / 0.55f, 0.0f, 1.0f);
            }
        }

        target_yaw = clamp_f(rel_yaw, -1.00f, 1.00f) * weight;
        if (aiming && is_gun) {
            target_pitch = clamp_f(look_pitch * 0.30f, -0.22f, 0.28f);
        } else {
            target_pitch = clamp_f(look_pitch, -0.42f, 0.65f) * weight;
        }
    }

    float h_alpha = 1.0f - expf(-11.0f * hdt);
    float next_pitch = lerp_f(MEMF(player_va + 0x1F8u), target_pitch, h_alpha);
    float next_yaw   = lerp_f(MEMF(player_va + 0x1FCu), target_yaw,   h_alpha);
    if (fabsf(next_pitch) < 0.002f && target_pitch == 0.0f) next_pitch = 0.0f;
    if (fabsf(next_yaw)   < 0.002f && target_yaw   == 0.0f) next_yaw   = 0.0f;

    MEMF(0x0712C42Cu) = target_pitch;
    MEMF(0x0712C430u) = target_yaw;
    MEMF(player_va + 0x1F8u) = next_pitch;
    MEMF(player_va + 0x1FCu) = next_yaw;

    float neck_pitch = next_pitch * 0.22f;
    float neck_yaw   = next_yaw   * 0.25f;
    MEMF(player_va + 0x218u) = neck_pitch;
    MEMF(player_va + 0x21Cu) = neck_yaw;
    MEMF(player_va + 0x2A0u) = neck_pitch;
    MEMF(player_va + 0x2A4u) = neck_yaw;
    return true;
}

bool modern_override_aim_pitch(uint32_t player_va) {
    if (!modern_free_aim_active()) return false;

    uint8_t w = MEM8(0x0712C656u);
    bool ready_stance = g_m.is_aiming || (MEM8(0x0089E8AFu) != 0u);
    bool is_gun = weapon_is_shootable_gun(w);

    if (!ready_stance || !is_gun) {
        MEMF(0x0712C43Cu) = 0.0f;
        MEM8(0x0712C450u) = 1u;
        MEM8(0x0712C451u) = 1u;
        if (player_va >= 0x00400000u && player_va < 0xF0000000u) {
            float cur = MEMF(player_va + 0x208u);
            float next = lerp_f(cur, 0.0f, 0.35f);
            if (fabsf(next) < 0.005f) next = 0.0f;
            MEMF(player_va + 0x208u) = next;
        }
        return true;
    }

    float pitch = clamp_f(g_m.cam_pitch, -0.50f, 0.55f);
    MEMF(0x0712C43Cu) = pitch;

    if (w == 2u) {
        MEM8(0x0712C451u) = MEM8(0x0712C450u);
        MEM8(0x0712C450u) = (pitch > 0.25f) ? 2u : ((pitch < -0.25f) ? 0u : 1u);
    } else if (player_va >= 0x00400000u && player_va < 0xF0000000u) {
        MEM8(0x0712C450u) = 1u;
        MEM8(0x0712C451u) = 1u;
        float cur = MEMF(player_va + 0x208u);
        MEMF(player_va + 0x208u) = lerp_f(cur, pitch, 0.35f);
    }
    return true;
}

static double auto_fire_interval_sec(uint8_t w) {
    return (w == 10u) ? (1.0 / 15.0) : 0.092;
}

void modern_override_weapon_ray(uint32_t player_va, uint32_t out_origin_va, uint32_t out_dir_va) {
    if (!modern_free_aim_active() || !g_m.initialized || !g_m.was_cam_active) return;
    if (player_va != MEM32(0x0712C100u)) return;
    if (!out_origin_va || !out_dir_va) return;

    uint8_t w = MEM8(0x0712C656u);
    if (w == 2u) {
        MEMF(out_dir_va + 0) = g_m.cam_fwd[0];
        MEMF(out_dir_va + 4) = g_m.cam_fwd[1];
        MEMF(out_dir_va + 8) = g_m.cam_fwd[2];
        MEMF(out_dir_va + 12) = 0.0f;
        g_m.fire_recoil = std::min(1.0f, g_m.fire_recoil + 0.55f);
        return;
    }

    GuestCallGuard guard;
    update_crosshair_target(player_va);

    float ox = MEMF(out_origin_va + 0);
    float oy = MEMF(out_origin_va + 4);
    float oz = MEMF(out_origin_va + 8);
    float dx = g_m.aim_world_pt[0] - ox;
    float dy = g_m.aim_world_pt[1] - oy;
    float dz = g_m.aim_world_pt[2] - oz;
    float len = sqrtf(dx * dx + dy * dy + dz * dz);
    if (len < 150.0f) {
        dx = g_m.cam_fwd[0];
        dy = g_m.cam_fwd[1];
        dz = g_m.cam_fwd[2];
        len = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    if (len > 1e-4f) {
        MEMF(out_dir_va + 0) = dx / len;
        MEMF(out_dir_va + 4) = dy / len;
        MEMF(out_dir_va + 8) = dz / len;
        MEMF(out_dir_va + 12) = 0.0f;
        g_m.fire_recoil = std::min(1.0f, g_m.fire_recoil + 0.45f);
    }
}

void modern_override_bullet_attack(uint32_t atk_va) {
    if (!atk_va || atk_va < 0x00400000u || atk_va >= 0xF0000000u) return;
    uint32_t h = MEM32(0x0712C100u);
    if (h < 0x00400000u || h >= 0xF0000000u) return;

    uint16_t type = MEM16(atk_va + 0x00u);
    uint32_t attacker = MEM32(atk_va + 0x04u);
    if (attacker != h) return;
    if (type != 4u && type != 5u) return;

    uint8_t w = MEM8(0x0712C656u);
    if (type == 4u && (w == 3u || w == 10u || w == 16u || w == 17u || w == 18u)) {
        Uint64 now = SDL_GetPerformanceCounter();
        Uint64 freq = SDL_GetPerformanceFrequency();
        if (freq > 0) {
            Uint64 interval = static_cast<Uint64>(auto_fire_interval_sec(w) * static_cast<double>(freq));
            if (g_m.last_auto_shot_perf == 0u || g_m.last_auto_weapon != w
                || now < g_m.last_auto_shot_perf || (now - g_m.last_auto_shot_perf) > interval * 3u) {
                g_m.next_auto_shot_perf = now + interval;
            }
            g_m.last_auto_shot_perf = now;
            g_m.last_auto_weapon = w;
        }
    }

    if (!modern_free_aim_active() || !g_m.initialized || !g_m.was_cam_active) return;

    float sx0 = MEMF(atk_va + 0x08u), sy0 = MEMF(atk_va + 0x0Cu), sz0 = MEMF(atk_va + 0x10u);
    float ex0 = MEMF(atk_va + 0x18u), ey0 = MEMF(atk_va + 0x1Cu), ez0 = MEMF(atk_va + 0x20u);
    float vx = ex0 - sx0, vy = ey0 - sy0, vz = ez0 - sz0;
    float orig_len = sqrtf(vx * vx + vy * vy + vz * vz);
    float max_range = std::max(orig_len, 6500.0f);

    GuestCallGuard guard;
    float t_start = compute_bullet_start_t(h, g_m.cam_eye, g_m.cam_fwd);
    float rstart[3] = {
        g_m.cam_eye[0] + g_m.cam_fwd[0] * t_start,
        g_m.cam_eye[1] + g_m.cam_fwd[1] * t_start,
        g_m.cam_eye[2] + g_m.cam_fwd[2] * t_start,
    };

    float dir[3] = {g_m.cam_fwd[0], g_m.cam_fwd[1], g_m.cam_fwd[2]};
    if (type == 5u && orig_len > 1e-3f) {
        dir[0] = vx / orig_len;
        dir[1] = vy / orig_len;
        dir[2] = vz / orig_len;
    }

    float rend[3] = {
        rstart[0] + dir[0] * max_range,
        rstart[1] + dir[1] * max_range,
        rstart[2] + dir[2] * max_range,
    };

    MEMF(atk_va + 0x08u) = rstart[0];
    MEMF(atk_va + 0x0Cu) = rstart[1];
    MEMF(atk_va + 0x10u) = rstart[2];
    MEMF(atk_va + 0x14u) = 1.0f;

    MEMF(atk_va + 0x18u) = rend[0];
    MEMF(atk_va + 0x1Cu) = rend[1];
    MEMF(atk_va + 0x20u) = rend[2];
    MEMF(atk_va + 0x24u) = 1.0f;

    if (getenv("SH3_TEST_DIAG")) {
        Sh3RayHit check{};
        bool hit = cast_sh3_ray(h, rstart, rend, kRayFlagsBullet, &check);
        float ndc_x = 0.0f, ndc_y = 0.0f;
        if (hit) {
            const float *vp = static_cast<const float *>(GPTR(0x00B7F630u));
            float cx = check.pt[0] * vp[0] + check.pt[1] * vp[4] + check.pt[2] * vp[8]  + vp[12];
            float cy = check.pt[0] * vp[1] + check.pt[1] * vp[5] + check.pt[2] * vp[9]  + vp[13];
            float cw = check.pt[0] * vp[3] + check.pt[1] * vp[7] + check.pt[2] * vp[11] + vp[15];
            if (fabsf(cw) > 1e-4f) { ndc_x = cx / cw; ndc_y = cy / cw; }
        }
        rt_log("SHOT_DIAG f=%d t=%.3f w=%u type=%u tStart=%.0f hit=%u dist=%.0f ndc=(%.4f,%.4f)",
               rt_frame, rt_elapsed_sec(), w, type, t_start, hit ? check.type : 0u,
               hit ? check.dist : 0.0f, ndc_x, ndc_y);
    }
}

bool modern_allow_auto_fire_repeat(uint8_t weapon_id) {
    Uint64 now = SDL_GetPerformanceCounter();
    Uint64 freq = SDL_GetPerformanceFrequency();
    if (freq == 0) return true;

    Uint64 interval = static_cast<Uint64>(auto_fire_interval_sec(weapon_id) * static_cast<double>(freq));
    if ((MEM32(0x0712C1C0u) & 0x10u) != 0u) {
        g_m.next_auto_shot_perf = now + interval;
        g_m.last_auto_weapon = weapon_id;
        return true;
    }

    if (g_m.next_auto_shot_perf == 0u || g_m.last_auto_weapon != weapon_id
        || now > g_m.next_auto_shot_perf + interval * 3u) {
        g_m.next_auto_shot_perf = now + interval;
        g_m.last_auto_weapon = weapon_id;
        return false;
    }

    if (now < g_m.next_auto_shot_perf) {
        return false;
    }

    g_m.next_auto_shot_perf += interval;
    if (g_m.next_auto_shot_perf + interval < now) {
        g_m.next_auto_shot_perf = now + interval;
    }
    return true;
}

static bool weapon_is_shootable_gun(uint8_t w) {
    return (w == 1u || w == 2u || w == 3u || w == 10u || w == 11u || w == 12u
         || w == 15u || w == 16u || w == 17u || w == 18u);
}

static bool weapon_uses_ammo(uint8_t w) {
    return (w == 1 || w == 2 || w == 3 || w == 8 || w == 15 || w == 16 || w == 17 || w == 18);
}

static void read_current_ammo(uint8_t w, int *out_loaded, int *out_reserve, bool *out_infinite) {
    *out_loaded = 0;
    *out_reserve = 0;
    *out_infinite = (w == 17 || w == 18);
    if (!weapon_uses_ammo(w)) return;

    uint8_t eq_w = MEM8(0x0712CABFu);
    if (eq_w == 0) eq_w = w;
    int16_t item = static_cast<int16_t>(MEM16(0x006BDD24u + static_cast<uint32_t>(eq_w) * 2u));
    uint32_t inv_mask0 = MEM32(0x0712CA80u);

    if (item >= 9 && item <= 13) {
        *out_loaded = static_cast<int>(static_cast<int16_t>(MEM16(0x0712CA8Eu + static_cast<uint32_t>(item) * 2u)));
    } else {
        *out_loaded = static_cast<int>(MEM32(0x0712C644u));
    }
    if (*out_loaded < 0) *out_loaded = 0;

    switch (item) {
    case 9:  if (inv_mask0 & 0x00004000u) *out_reserve = static_cast<int>(static_cast<int16_t>(MEM16(0x0712CAAAu))); break;
    case 10: if (inv_mask0 & 0x00008000u) *out_reserve = static_cast<int>(static_cast<int16_t>(MEM16(0x0712CAACu))); break;
    case 11: if (inv_mask0 & 0x00010000u) *out_reserve = static_cast<int>(static_cast<int16_t>(MEM16(0x0712CAAEu))); break;
    case 12: if (inv_mask0 & 0x00020000u) *out_reserve = static_cast<int>(static_cast<int16_t>(MEM16(0x0712CAB0u))); break;
    default: break;
    }
    if (*out_reserve < 0) *out_reserve = 0;
}

bool modern_hud_wants_frame(void) {
    if (!modern_gameplay_ticking() || g_sh3_config.camera_mode == CAM_ORIGINAL) {
        rt_set_mouse_capture(false);
    }
    if (modern_boot_splash_active() || modern_pause_menu_active() ||
        modern_inventory_active() || modern_options_active() ||
        modern_title_active() || modern_saveload_active() ||
        modern_subtitle_active() || classic_options_overlay_active()) return true;
    char tmp[8];
    float a = 0.0f;
    if (rt_get_toast(tmp, sizeof(tmp), &a)) return true;
    if (!g_sh3_config.modern_hud || !modern_camera_active() || !modern_gameplay_ticking()) {
        return false;
    }
    bool rmb_held = g_m.is_aiming || modern_kb_mouse_bind_down(g_sh3_config.key_aim) || dinput_pad_bind_down(g_sh3_config.pad_aim);
    return rmb_held && weapon_is_shootable_gun(MEM8(0x0712C656u));
}

void modern_render_hud(float vp_x, float vp_y, float vp_w, float vp_h) {
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (!dl || vp_w < 100.0f || vp_h < 100.0f) return;

    const ImGuiIO &io = ImGui::GetIO();
    float fb_sx = (io.DisplayFramebufferScale.x > 0.1f) ? io.DisplayFramebufferScale.x : 1.0f;
    float fb_sy = (io.DisplayFramebufferScale.y > 0.1f) ? io.DisplayFramebufferScale.y : 1.0f;
    vp_x /= fb_sx;
    vp_y /= fb_sy;
    vp_w /= fb_sx;
    vp_h /= fb_sy;

    if (modern_boot_splash_active()) {
        modern_render_boot_splash(vp_x, vp_y, vp_w, vp_h);
    } else if (modern_pause_menu_active()) {
        modern_render_pause_menu(vp_x, vp_y, vp_w, vp_h);
    } else if (modern_inventory_active()) {
        modern_render_inventory_menu(vp_x, vp_y, vp_w, vp_h);
    } else if (modern_options_active()) {
        modern_render_options_menu(vp_x, vp_y, vp_w, vp_h);
    } else if (classic_options_overlay_active()) {
        classic_render_options_overlay(vp_x, vp_y, vp_w, vp_h);
    } else if (modern_saveload_active()) {
        modern_render_saveload_menu(vp_x, vp_y, vp_w, vp_h);
    } else if (modern_title_active()) {
        modern_render_title_menu(vp_x, vp_y, vp_w, vp_h);
    } else if (modern_subtitle_active()) {
        modern_render_subtitles(vp_x, vp_y, vp_w, vp_h);
    }

    ImFont *font = ImGui::GetFont();
    const float scale = clamp_f(vp_h / 1080.0f, 0.65f, 2.0f);
    const float f_md = 19.0f * scale;

    char toast[128];
    float toast_a = 0.0f;
    if (rt_get_toast(toast, sizeof(toast), &toast_a) && toast_a > 0.01f) {
        ImVec2 tsz = font->CalcTextSizeA(f_md, FLT_MAX, 0.0f, toast);
        float pad_x = 20.0f * scale, pad_y = 10.0f * scale;
        float bx = vp_x + (vp_w - (tsz.x + pad_x * 2.0f)) * 0.5f;
        float by = vp_y + 28.0f * scale;
        ImU32 bg = IM_COL32(14, 11, 10, static_cast<int>(215.0f * toast_a));
        ImU32 brd = IM_COL32(186, 112, 68, static_cast<int>(220.0f * toast_a));
        ImU32 txt = IM_COL32(240, 230, 214, static_cast<int>(255.0f * toast_a));
        dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + tsz.x + pad_x * 2.0f, by + tsz.y + pad_y * 2.0f), bg, 5.0f * scale);
        dl->AddRect(ImVec2(bx, by), ImVec2(bx + tsz.x + pad_x * 2.0f, by + tsz.y + pad_y * 2.0f), brd, 5.0f * scale, 0, 1.5f * scale);
        dl->AddText(font, f_md, ImVec2(bx + pad_x, by + pad_y), txt, toast);
    }

    if (!g_sh3_config.modern_hud || !modern_camera_active() || !modern_gameplay_ticking()) return;

    uint8_t w = MEM8(0x0712C656u);
    if (!weapon_is_shootable_gun(w)) return;

    bool rmb_held = g_m.is_aiming || modern_kb_mouse_bind_down(g_sh3_config.key_aim) || dinput_pad_bind_down(g_sh3_config.pad_aim);
    if (!rmb_held) return;

    float aim_t = clamp_f(g_m.aim_blend, 0.0f, 1.0f);
    float a = std::max(aim_t, 0.55f);

    float cx = vp_x + vp_w * 0.5f;
    float cy = vp_y + vp_h * 0.5f;

    ImU32 col_main = g_m.aim_on_enemy
        ? IM_COL32(236, 62, 50, static_cast<int>(245.0f * a))
        : IM_COL32(244, 236, 222, static_cast<int>(240.0f * a));
    ImU32 col_shadow = IM_COL32(0, 0, 0, static_cast<int>(205.0f * a));

    dl->AddCircleFilled(ImVec2(cx, cy), 2.8f * scale, col_shadow);
    dl->AddCircleFilled(ImVec2(cx, cy), 1.9f * scale, col_main);

    float thick = 2.0f * scale;
    auto tick = [&](float x0, float y0, float x1, float y1) {
        dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col_shadow, thick + 2.0f * scale);
        dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col_main, thick);
    };

    if (w == 2u) {
        float rad = (lerp_f(22.0f, 15.0f, aim_t) + g_m.move_spread * 7.0f + g_m.fire_recoil * 12.0f) * scale;
        dl->AddCircle(ImVec2(cx, cy), rad, col_shadow, 32, thick + 1.8f * scale);
        dl->AddCircle(ImVec2(cx, cy), rad, col_main, 32, 1.6f * scale);
        float len = 5.5f * scale;
        tick(cx - rad - len, cy, cx - rad - 1.5f * scale, cy);
        tick(cx + rad + 1.5f * scale, cy, cx + rad + len, cy);
        tick(cx, cy - rad - len, cx, cy - rad - 1.5f * scale);
        tick(cx, cy + rad + 1.5f * scale, cx, cy + rad + len);
    } else {
        float gap = (lerp_f(11.5f, 6.0f, aim_t) + g_m.move_spread * 8.0f + g_m.fire_recoil * 14.0f) * scale;
        float len = lerp_f(6.5f, 10.5f, aim_t) * scale;
        tick(cx - gap - len, cy, cx - gap, cy);
        tick(cx + gap, cy, cx + gap + len, cy);
        tick(cx, cy - gap - len, cx, cy - gap);
        tick(cx, cy + gap, cx, cy + gap + len);
    }
}
