#pragma once
#include <cstdint>

enum Sh3ScreenMode : int {
    SCREEN_WINDOWED = 0,
    SCREEN_BORDERLESS = 1,
    SCREEN_FULLSCREEN = 2,
};

enum Sh3FpsCap : int {
    FPS_CAP_60 = 0,
    FPS_CAP_30 = 1,
    FPS_CAP_UNCAPPED = 2,
    FPS_CAP_120 = 3,
    FPS_CAP_144 = 4,
};

enum Sh3CameraMode : int {
    CAM_ORIGINAL = 0,
    CAM_OTS = 1,
};

enum Sh3ControlScheme : int {
    SCHEME_KB_MOUSE = 0,
    SCHEME_XBOX     = 1,
    SCHEME_PS       = 2,
};

enum Sh3PromptStyle : int {
    PROMPT_AUTO     = 0,
    PROMPT_KEYBOARD = 1,
    PROMPT_XBOX     = 2,
    PROMPT_PS       = 3,
};

enum Sh3UpscalerMode : int {
    UPSCALER_OFF  = 0,
    UPSCALER_DLSS = 1,
    UPSCALER_DLAA = 2,
    UPSCALER_FSR  = 3,
};

enum Sh3UpscaleQuality : int {
    UPSCALE_QUALITY     = 0,
    UPSCALE_BALANCED    = 1,
    UPSCALE_PERFORMANCE = 2,
    UPSCALE_ULTRA_PERF  = 3,
    UPSCALE_NATIVE_AA   = 4,
};

enum Sh3ReflexMode : int {
    REFLEX_OFF      = 0,
    REFLEX_ON       = 1,
    REFLEX_ON_BOOST = 2,
};

enum Sh3FrameGenBackend : int {
    FG_BACKEND_AUTO   = 0,
    FG_BACKEND_DLSS_G = 1,
    FG_BACKEND_FSR_FG = 2,
};

enum Sh3AntiAliasing : int {
    AA_OFF        = 0,
    AA_FXAA       = 1,
    AA_SMAA       = 2,
    AA_MSAA_2X    = 3,
    AA_MSAA_4X    = 4,
    AA_DLAA       = 5,
    AA_FSR_NATIVE = 6,
};

static constexpr uint8_t kBindMouseLMB = 0xF1u;
static constexpr uint8_t kBindMouseRMB = 0xF2u;
static constexpr uint8_t kBindMouseMMB = 0xF3u;
static constexpr uint8_t kBindMouseX1  = 0xF4u;
static constexpr uint8_t kBindMouseX2  = 0xF5u;

enum Sh3PadBtn : uint8_t {
    PAD_SOUTH      = 0,
    PAD_EAST       = 1,
    PAD_WEST       = 2,
    PAD_NORTH      = 3,
    PAD_LB         = 4,
    PAD_RB         = 5,
    PAD_LT         = 6,
    PAD_RT         = 7,
    PAD_BACK       = 8,
    PAD_START      = 9,
    PAD_L3         = 10,
    PAD_R3         = 11,
    PAD_DPAD_UP    = 12,
    PAD_DPAD_DOWN  = 13,
    PAD_DPAD_LEFT  = 14,
    PAD_DPAD_RIGHT = 15,
    PAD_BTN_COUNT  = 16,
};

struct Sh3RuntimeStats {
    float fps = 0.0f;
    uint32_t frame_count = 0;
    uint32_t draw_calls = 0;
    uint32_t triangles = 0;
    uint32_t pso_count = 0;
    uint32_t shader_count = 0;
    uint32_t active_textures = 0;
    uint32_t guest_heap_mb = 0;
    uint32_t backbuffer_w = 0;
    uint32_t backbuffer_h = 0;
    uint32_t render_res_w = 4096;
    uint32_t render_res_h = 4096;
    uint32_t swapchain_w = 0;
    uint32_t swapchain_h = 0;
    uint32_t mvec_w = 0;
    uint32_t mvec_h = 0;
    uint32_t mvec_draws_total = 0;
    uint32_t mvec_draws_matched = 0;
    uint32_t mvec_draws_fallback = 0;
    uint32_t jitter_index = 0;
    uint32_t jitter_phase = 16;
    float jitter_px_x = 0.0f;
    float jitter_px_y = 0.0f;
    bool mvec_active = false;
    bool jitter_active = false;
    bool camera_cut = false;
    bool sl_loaded = false;
    bool dlss_supported = false;
    bool dlssg_supported = false;
    bool reflex_supported = false;
    bool fsr_loaded = false;
    bool fsr_upscale_supported = false;
    bool fsr_fg_supported = false;
    bool upscaler_active = false;
    bool fg_active = false;
    bool reflex_active = false;
    uint32_t upscale_in_w = 0;
    uint32_t upscale_in_h = 0;
    uint32_t upscale_out_w = 0;
    uint32_t upscale_out_h = 0;
    uint32_t dlssg_max_gen_frames = 0;
    uint32_t dlssg_presented_frames = 1;
    float effective_fps = 0.0f;
    char active_upscaler_name[32] = "Off";
    char active_fg_name[32] = "Off";
    char active_aa_name[32] = "Off";
    char upscaler_status_msg[128] = "";
    char adapter_name[128] = "Initializing DX12...";
    bool dxr_supported = false;
    bool dxr_active = false;
    uint32_t dxr_tier = 0;
    uint32_t dxr_tri_count = 0;
    uint32_t dxr_draw_count = 0;
    uint32_t msaa_samples = 1;
};

struct Sh3Config {
    bool modern_mode = false;
    bool widescreen_fix = true;
    bool widescreen_override = false;
    bool modern_ui_widescreen = true;
    bool show_overlay = false;
    bool vsync = true;
    bool wireframe = false;
    bool single_core_audio = false;

    int screen_mode = SCREEN_BORDERLESS;
    int fps_cap = FPS_CAP_60;

    int camera_mode = CAM_ORIGINAL;
    bool free_aim = true;
    bool modern_hud = true;
    float mouse_sensitivity = 1.0f;
    float controller_sensitivity = 1.0f;
    bool invert_y = false;
    float fov_ots = 70.0f;
    float fov_aim = 62.0f;

    bool dx12_aniso_16x = true;
    bool dx12_postprocess = false;
    float dx12_exposure = 1.04f;
    float dx12_contrast = 1.07f;
    float dx12_saturation = 1.02f;
    float dx12_sharpen = 0.25f;
    float dx12_vignette = 0.16f;
    float dx12_flashlight_boost = 1.25f;
    float dx12_gamma = 1.0f;
    bool dx12_mvec_enable = true;
    bool dx12_force_jitter = false;
    int dx12_jitter_phase = 16;
    int dx12_mvec_debug = 0;
    float dx12_mvec_debug_scale = 16.0f;
    int dx12_upscaler = UPSCALER_OFF;
    int dx12_upscale_quality = UPSCALE_QUALITY;
    bool dx12_frame_gen = false;
    int dx12_fg_backend = FG_BACKEND_AUTO;
    int dx12_reflex = REFLEX_ON;
    int dx12_aa_mode = AA_OFF;
    bool dx12_rt_shadows = false;
    bool dx12_rt_ao = false;
    bool dx12_rt_reflections = false;
    bool dx12_rt_pathtracing = false;
    float dx12_rt_shadow_strength = 0.78f;
    float dx12_rt_ao_strength = 0.72f;
    float dx12_rt_refl_strength = 0.52f;
    int dx12_rt_debug = 0;

    float master_volume = 1.0f;

    int control_scheme = SCHEME_KB_MOUSE;
    int button_prompts = PROMPT_AUTO;

    uint8_t key_forward = 0x11u;
    uint8_t key_backward = 0x1Fu;
    uint8_t key_left = 0x1Eu;
    uint8_t key_right = 0x20u;
    uint8_t key_aim = kBindMouseRMB;
    uint8_t key_fire = kBindMouseLMB;
    uint8_t key_interact = 0x12u;
    uint8_t key_flashlight = 0x21u;
    uint8_t key_inventory = 0x0Fu;
    uint8_t key_reload = 0x13u;
    uint8_t key_run = 0x2Au;
    uint8_t key_map = 0x32u;
    uint8_t key_free_look = 0x38u;
    uint8_t key_quicksave = 0x3Fu;
    uint8_t key_quickload = 0x43u;

    uint8_t pad_aim = PAD_LT;
    uint8_t pad_fire = PAD_RT;
    uint8_t pad_interact = PAD_SOUTH;
    uint8_t pad_run = PAD_L3;
    uint8_t pad_reload = PAD_WEST;
    uint8_t pad_flashlight = PAD_RB;
    uint8_t pad_inventory = PAD_NORTH;
    uint8_t pad_map = PAD_BACK;
    uint8_t pad_pause = PAD_START;
    uint8_t pad_free_look = PAD_R3;
    uint8_t pad_cancel = PAD_EAST;

    uint32_t window_w = 1280;
    uint32_t window_h = 720;
    uint32_t default_game_w = 1920;
    uint32_t default_game_h = 1080;
    uint32_t render_res_w = 4096;
    uint32_t render_res_h = 4096;
    uint32_t user_render_res_w = 4096;
    uint32_t user_render_res_h = 4096;

    uint32_t pending_render_w = 0;
    uint32_t pending_render_h = 0;

    int sh3_shadows = -1;
    int sh3_lens_flare = -1;
    int sh3_noise_effect = -1;
    int sh3_music_volume = -1;
    int sh3_sfx_volume = -1;
    int sh3_sound_output = -1;
    int sh3_vibration = -1;
    int sh3_subtitles = -1;
    int sh3_language = -1;
    int sh3_blood_color = -1;
    int sh3_blood_volume = -1;
    int sh3_walk_run = -1;
    int sh3_map_zoom = -1;
    int sh3_low_health = -1;
    int sh3_display_sharp = -1;
    int sh3_control_type = -1;

    Sh3RuntimeStats stats;
};

extern Sh3Config g_sh3_config;
void sh3_save_config(void);
void sh3_apply_modern_preset(bool enable);
void sh3_reset_default_keybinds(void);
void sh3_reset_default_pad_binds(void);
