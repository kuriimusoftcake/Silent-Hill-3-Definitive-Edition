#pragma once
#include <cstdint>

bool modern_in_active_gameplay(void);
bool modern_gameplay_ticking(void);
bool modern_camera_active(void);
bool modern_free_aim_active(void);
bool modern_keys_active(void);
bool modern_is_aiming(void);
bool modern_pad_sprint_active(void);
bool modern_flashlight_world_occluded(void);

void modern_on_camera_post_update(void);
bool modern_want_2d_movement(void);
void modern_on_vpad_post_update(void);
bool modern_override_auto_lock(void);
bool modern_override_head_look(uint32_t player_va);
bool modern_override_aim_pitch(uint32_t player_va);
void modern_override_weapon_ray(uint32_t player_va, uint32_t out_origin_va, uint32_t out_dir_va);
void modern_override_bullet_attack(uint32_t atk_va);
bool modern_allow_auto_fire_repeat(uint8_t weapon_id);
uint32_t modern_get_audio_view_matrix_va(void);
bool modern_get_audio_listener_pos(float out_pos[4]);
double modern_audio_azimuth_from_view_pos(float vx, float vz);

bool modern_hud_wants_frame(void);
void modern_render_hud(float vp_x, float vp_y, float vp_w, float vp_h);
