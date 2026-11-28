#pragma once
#include <cstdint>

struct ImFont;

ImFont *d3d12_get_serif_font(void);
ImFont *d3d12_get_sans_font(void);
uint64_t d3d12_get_pause_logo_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_title_bg_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_options_bg_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_save_bg_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_save_portrait_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_xbox_ctrl_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_ps_ctrl_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_boot_konami_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_boot_kcet_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_boot_definitive_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_warning_bg_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_pause_glow_tex(void);
uint64_t d3d12_get_inv_portrait_tex(uint32_t *out_w, uint32_t *out_h);
uint64_t d3d12_get_world_preview_tex(uint32_t *out_w, uint32_t *out_h);
bool d3d12_get_vram_usage_gb(float *out_used_gb, float *out_budget_gb);
void d3d12_render_heather_portrait(float hp_norm, float time_sec);
bool d3d12_in_portrait_render(void);

bool modern_pause_menu_active(void);
float modern_pause_blur_strength(void);
uint32_t modern_pause_menu_tick(void);
void modern_render_pause_menu(float vp_x, float vp_y, float vp_w, float vp_h);

bool modern_inventory_active(void);
bool modern_can_snapshot_world_bg(void);
float modern_inventory_blur_strength(void);
void modern_inventory_on_frame_begin(void);
void modern_inventory_on_frame_end(uint32_t ret_code);
void modern_inventory_record_cmd_draw(uint32_t cmd_visible, uint32_t cmd_focused);
void modern_inventory_record_item_info(uint32_t item_id);
void modern_inventory_record_examine_draw(void);
void modern_inventory_record_radio_vol_draw(void);
void modern_inventory_record_radio_meter(uint32_t cur_vol, uint32_t max_vol);
void modern_inventory_adjust_item_sprite(uint32_t item_id, float *io_x, float *io_y, float *io_scale);
uint32_t modern_inventory_mouse_input(uint32_t allow_row_switch, uint32_t allow_item_scroll);
uint32_t modern_inventory_cmd_mouse_input(uint32_t is_examine, uint32_t is_radio_vol);
uint32_t modern_inventory_step_list(uint32_t dec_dir, uint32_t inc_dir, uint32_t idx_ptr_va, uint32_t count);
void modern_render_inventory_menu(float vp_x, float vp_y, float vp_w, float vp_h);

bool modern_options_active(void);
uint32_t modern_options_menu_tick(void);
void modern_render_options_menu(float vp_x, float vp_y, float vp_w, float vp_h);
void modern_options_on_close_cleanup(void);

bool classic_options_overlay_active(void);
bool classic_definitive_options_active(void);
bool classic_options_tick(void);
void classic_render_options_overlay(float vp_x, float vp_y, float vp_w, float vp_h);

bool modern_title_active(void);
void modern_title_mark_bg_frame(void);
bool modern_boot_splash_active(void);
bool modern_boot_splash_tick(void);
void modern_render_boot_splash(float vp_x, float vp_y, float vp_w, float vp_h);
uint32_t modern_title_main_menu_tick(uint32_t is_active);
uint32_t modern_title_action_level_tick(uint32_t is_active);
uint32_t modern_title_riddle_level_tick(uint32_t is_active);
void modern_render_title_menu(float vp_x, float vp_y, float vp_w, float vp_h);

bool modern_saveload_active(void);
void modern_saveload_on_draw(uint32_t draw_enable, uint32_t show_list, uint32_t list_focused,
                             uint32_t show_detail, uint32_t show_yesno, uint32_t show_status);
uint32_t modern_saveload_list_input_tick(void);
uint32_t modern_saveload_confirm_input_tick(void);
uint32_t modern_saveload_status_dismiss_tick(void);
void modern_render_saveload_menu(float vp_x, float vp_y, float vp_w, float vp_h);

bool modern_subtitle_active(void);
bool modern_choice_prompt_active(void);
void modern_subtitle_on_page_loaded(void);
void modern_subtitle_input_tick(bool allow_actions);
bool modern_subtitle_should_suppress_vanilla(void);
void modern_subtitle_mark_draw_frame(void);
void modern_render_subtitles(float vp_x, float vp_y, float vp_w, float vp_h);
void modern_stage_mes_guard_tick(bool force_restore = false);

int modern_dik_to_sdl_scancode(uint8_t dik);
bool modern_kb_mouse_bind_down(uint8_t code);
const char *modern_dik_display_name(uint8_t dik);
const char *modern_pad_btn_name(uint8_t pad_btn, bool is_ps);
