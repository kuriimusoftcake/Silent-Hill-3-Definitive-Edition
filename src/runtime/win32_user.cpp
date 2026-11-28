#include "rt.h"
#include "../game/game_config.h"
#include "../game/definitive_ui.h"

#include <SDL3/SDL.h>
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <vector>

void sh3_link_user32(void) {}

int rt_format(char *out, size_t n, const char *fmt, uint32_t args) {
    size_t len = 0;
#define EMIT(...)                                                                      \
    do {                                                                               \
        int _k = snprintf(out + len, len < n ? n - len : 0, __VA_ARGS__);              \
        if (_k > 0) len += static_cast<size_t>(_k);                                    \
    } while (0)
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            if (len + 1 < n) out[len] = *p;
            len++;
            continue;
        }
        char spec[32] = "%";
        int s = 1, wide64 = 0, isshort = 0;
        for (p++; *p && strchr("-+ #0", *p); p++) spec[s++] = *p;
        for (; *p == '*' || isdigit(static_cast<unsigned char>(*p)) || *p == '.'; p++) {
            if (*p == '*') {
                s += snprintf(spec + s, sizeof(spec) - s, "%d", static_cast<int32_t>(MEM32(args)));
                args += 4;
            } else {
                spec[s++] = *p;
            }
        }
        if (*p == 'l' && p[1] == 'l') { wide64 = 1; p += 2; }
        else if (strncmp(p, "I64", 3) == 0) { wide64 = 1; p += 3; }
        else if (*p == 'h') { isshort = 1; p++; }
        else if (*p == 'l' || *p == 'L' || *p == 'I') p++;
        char c = *p;
        if (!c) break;
        if (c == '%') {
            if (len + 1 < n) out[len] = '%';
            len++;
            continue;
        }
        if (strchr("diouxXc", c)) {
            if (wide64) { spec[s++] = 'l'; spec[s++] = 'l'; }
            spec[s++] = c;
            spec[s] = '\0';
            uint64_t v = MEM32(args) | (wide64 ? (static_cast<uint64_t>(MEM32(args + 4)) << 32) : 0ULL);
            args += wide64 ? 8u : 4u;
            if (isshort) v = (c == 'd' || c == 'i') ? static_cast<uint64_t>(static_cast<int16_t>(v)) : static_cast<uint16_t>(v);
            else if (!wide64 && (c == 'd' || c == 'i')) v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v)));
            if (wide64) EMIT(spec, static_cast<long long>(v));
            else EMIT(spec, static_cast<int>(v));
        } else if (strchr("eEfgGaA", c)) {
            double d = 0.0;
            memcpy(&d, GPTR(args), 8);
            args += 8;
            spec[s++] = c;
            spec[s] = '\0';
            EMIT(spec, d);
        } else if (c == 's' || c == 'S') {
            uint32_t sv = MEM32(args);
            args += 4;
            spec[s++] = 's';
            spec[s] = '\0';
            EMIT(spec, sv ? GSTR(sv) : "(null)");
        } else if (c == 'p') {
            EMIT("%08X", MEM32(args));
            args += 4;
        } else if (c == 'n') {
            MEM32(MEM32(args)) = static_cast<uint32_t>(len);
            args += 4;
        }
    }
    if (n) out[len < n ? len : n - 1] = '\0';
    return static_cast<int>(len);
#undef EMIT
}

static constexpr uint32_t HWND_MAIN = 0x00010001u;
static constexpr uint32_t GUEST_WM_QUIT = 0x12u;

SDL_Window *rt_window = nullptr;
static uint32_t g_wndproc = 0;
static std::atomic<bool> g_quit_posted{false};
static std::atomic<bool> g_resized{false};
static std::atomic<uint32_t> g_win_w{1280}, g_win_h{720};
static bool g_imgui_sdl_ready = false;

static bool g_mouse_captured = false;
static bool g_win_focused = true;
static float g_mouse_dx = 0.0f;
static float g_mouse_dy = 0.0f;
static char g_toast_msg[128] = {};
static Uint64 g_toast_start_ms = 0;
static int g_game_cursor_frame = -100;
static bool g_os_cursor_hidden = false;
static int32_t g_last_ui_pt_x = 0;
static int32_t g_last_ui_pt_y = 0;

void rt_notify_game_cursor_drawn(void) {
    g_game_cursor_frame = rt_frame;
}

void rt_update_cursor_visibility(void) {
    if (!rt_window || getenv("SH3_HEADLESS")) return;
    bool want_hide = false;
    if (g_mouse_captured) {
        want_hide = true;
    } else if (g_sh3_config.show_overlay || modern_choice_prompt_active() || classic_definitive_options_active()) {
        want_hide = false;
    } else if (rt_frame - g_game_cursor_frame <= 2) {
        want_hide = true;
    }
    if (want_hide != g_os_cursor_hidden) {
        if (want_hide) SDL_HideCursor();
        else SDL_ShowCursor();
        g_os_cursor_hidden = want_hide;
    }
}

static bool parse_ui_mouse_test(float *out_nx, float *out_ny, int *out_btn_mask) {
    const char *s = getenv("SH3_UI_MOUSE");
    if (!s || !*s) return false;
    double now = rt_elapsed_sec();
    bool found = false;
    float nx = 0.5f, ny = 0.5f;
    int mask = 0;
    while (*s) {
        double at = 0.0, hold = 0.4;
        float tx = 0.5f, ty = 0.5f;
        int n = 0;
        if (sscanf(s, "%lf:%f,%f%n", &at, &tx, &ty, &n) < 3) break;
        s += n;
        if (*s == '+' && sscanf(s, "+%lf%n", &hold, &n) == 1) s += n;
        int b = 0;
        if (*s == '@') {
            s++;
            if (_strnicmp(s, "lmb", 3) == 0) { b = 1; s += 3; }
            else if (_strnicmp(s, "rmb", 3) == 0) { b = 2; s += 3; }
            else if (_strnicmp(s, "mmb", 3) == 0) { b = 4; s += 3; }
        }
        if (now >= at) {
            nx = tx;
            ny = ty;
            found = true;
            if (now < at + hold) mask |= b;
        }
        if (*s == ',') s++;
    }
    if (out_nx) *out_nx = nx;
    if (out_ny) *out_ny = ny;
    if (out_btn_mask) *out_btn_mask = mask;
    return found;
}

bool rt_ui_mouse_test_active(int *out_btn_mask) {
    return parse_ui_mouse_test(nullptr, nullptr, out_btn_mask);
}

bool rt_get_ui_mouse_norm(float *out_nx, float *out_ny, bool *out_lmb, bool *out_rmb) {
    float nx = 0.0f, ny = 0.0f;
    int mask = 0;
    if (parse_ui_mouse_test(&nx, &ny, &mask)) {
        if (out_nx) *out_nx = nx;
        if (out_ny) *out_ny = ny;
        if (out_lmb) *out_lmb = (mask & 1) != 0;
        if (out_rmb) *out_rmb = (mask & 2) != 0;
        return true;
    }
    if (!rt_window || getenv("SH3_HEADLESS")) return false;
    int ww = 0, wh = 0;
    SDL_GetWindowSize(rt_window, &ww, &wh);
    if (ww <= 0 || wh <= 0) return false;
    float mx = 0.0f, my = 0.0f;
    SDL_MouseButtonFlags mb = SDL_GetMouseState(&mx, &my);
    if (out_nx) *out_nx = mx / static_cast<float>(ww);
    if (out_ny) *out_ny = my / static_cast<float>(wh);
    bool focused = rt_window_focused();
    if (out_lmb) *out_lmb = focused && ((mb & SDL_BUTTON_MASK(1)) != 0);
    if (out_rmb) *out_rmb = focused && ((mb & SDL_BUTTON_MASK(3)) != 0);
    return true;
}

void rt_set_imgui_sdl_ready(bool ready) { g_imgui_sdl_ready = ready; }

bool rt_window_focused(void) {
    if (!rt_window) return false;
    return (SDL_GetWindowFlags(rt_window) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

void rt_set_mouse_capture(bool capture) {
    if (!rt_window || getenv("SH3_HEADLESS")) capture = false;
    if (!rt_window_focused() || g_sh3_config.show_overlay) capture = false;
    if (capture == g_mouse_captured) return;
    SDL_SetWindowRelativeMouseMode(rt_window, capture);
    g_mouse_captured = capture;
    if (capture) {
        g_mouse_dx = 0.0f;
        g_mouse_dy = 0.0f;
    }
}

bool rt_is_mouse_captured(void) { return g_mouse_captured; }

void rt_consume_mouse_delta(float *out_dx, float *out_dy) {
    if (out_dx) *out_dx = g_mouse_dx;
    if (out_dy) *out_dy = g_mouse_dy;
    g_mouse_dx = 0.0f;
    g_mouse_dy = 0.0f;
}

static Uint64 g_boot_ticks_ms = 0;

double rt_elapsed_sec(void) {
    if (!g_boot_ticks_ms) g_boot_ticks_ms = SDL_GetTicks();
    return static_cast<double>(SDL_GetTicks() - g_boot_ticks_ms) / 1000.0;
}

static bool scripted_mouse_button(int button) {
    const char *m = getenv("SH3_MOUSE");
    if (!m || !*m) return false;
    double now = rt_elapsed_sec();
    while (*m) {
        char name[16] = "";
        double at = 0.0, hold = 0.25;
        int n = 0;
        if (sscanf(m, "%lf:%15[^,+]%n", &at, name, &n) < 2) break;
        m += n;
        if (*m == '+' && sscanf(m, "+%lf%n", &hold, &n) == 1) m += n;
        int want = (_stricmp(name, "lmb") == 0) ? 1 : ((_stricmp(name, "rmb") == 0) ? 3 : 0);
        if (want == button && now >= at && now < at + hold) return true;
        if (*m == ',') m++;
    }
    return false;
}

bool rt_mouse_button_down(int button) {
    if (getenv("SH3_MOUSE") != nullptr) {
        return scripted_mouse_button(button);
    }
    if (!rt_window || !rt_window_focused()) return false;
    if (g_sh3_config.show_overlay && ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse) return false;
    if (getenv("SH3_HEADLESS")) return false;
    SDL_MouseButtonFlags m = SDL_GetMouseState(nullptr, nullptr);
    return (m & SDL_BUTTON_MASK(button)) != 0;
}

void rt_show_toast(const char *msg) {
    if (!msg) return;
    snprintf(g_toast_msg, sizeof(g_toast_msg), "%s", msg);
    g_toast_start_ms = SDL_GetTicks();
}

bool rt_get_toast(char *out_buf, size_t out_size, float *out_alpha) {
    if (!g_toast_msg[0] || !g_toast_start_ms) return false;
    Uint64 elapsed = SDL_GetTicks() - g_toast_start_ms;
    if (elapsed >= 2400u) {
        g_toast_msg[0] = '\0';
        return false;
    }
    float alpha = 1.0f;
    if (elapsed < 150u) alpha = static_cast<float>(elapsed) / 150.0f;
    else if (elapsed > 1800u) alpha = 1.0f - static_cast<float>(elapsed - 1800u) / 600.0f;
    if (alpha < 0.0f) alpha = 0.0f;
    if (out_buf && out_size) snprintf(out_buf, out_size, "%s", g_toast_msg);
    if (out_alpha) *out_alpha = alpha;
    return true;
}

void rt_query_desktop_res(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = static_cast<uint32_t>(GetSystemMetrics(SM_CXSCREEN));
    uint32_t h = static_cast<uint32_t>(GetSystemMetrics(SM_CYSCREEN));
    if (w < 640 || w > 7680) w = 1920;
    if (h < 480 || h > 4320) h = 1080;
    if (w > 3840) w = 3840;
    if (h > 2160) h = 2160;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

const Sh3DisplayMode *rt_get_display_modes(uint32_t *out_count) {
    static std::vector<Sh3DisplayMode> modes;
    if (modes.empty()) {
        static const uint32_t kBase[][2] = {
            {640, 480},   {800, 600},   {960, 720},   {1024, 768},
            {1280, 720},  {1280, 800},  {1280, 960},  {1280, 1024},
            {1366, 768},  {1440, 900},  {1440, 1080}, {1600, 900},
            {1600, 1200}, {1920, 1080}, {1920, 1200}, {2560, 1440},
            {3840, 2160},
        };
        uint32_t dw = 1920, dh = 1080;
        rt_query_desktop_res(&dw, &dh);
        auto add_unique = [&](uint32_t w, uint32_t h) {
            if (w < 640 || h < 480) return;
            for (const auto &m : modes) {
                if (m.w == w && m.h == h) return;
            }
            modes.push_back({w, h, 60});
        };
        for (const auto &m : kBase) {
            if (m[0] <= std::max<uint32_t>(dw, 1920u) && m[1] <= std::max<uint32_t>(dh, 1080u)) {
                add_unique(m[0], m[1]);
            }
        }
        add_unique(dw, dh);
        add_unique(rt_res_w, rt_res_h);
        std::sort(modes.begin(), modes.end(), [](const Sh3DisplayMode &a, const Sh3DisplayMode &b) {
            return (a.w != b.w) ? (a.w < b.w) : (a.h < b.h);
        });
    }
    if (out_count) *out_count = static_cast<uint32_t>(modes.size());
    return modes.data();
}

void rt_set_screen_mode(int mode, uint32_t w, uint32_t h) {
    if (mode < SCREEN_WINDOWED || mode > SCREEN_FULLSCREEN) mode = SCREEN_BORDERLESS;
    g_sh3_config.screen_mode = mode;
    if (!rt_window) return;

    if (mode == SCREEN_WINDOWED) {
        SDL_SetWindowFullscreen(rt_window, false);
        SDL_SetWindowBordered(rt_window, true);
        uint32_t dw = 1920, dh = 1080;
        rt_query_desktop_res(&dw, &dh);
        uint32_t tw = w ? w : g_sh3_config.window_w;
        uint32_t th = h ? h : g_sh3_config.window_h;
        if (tw >= dw || th >= dh) {
            tw = std::min<uint32_t>(1280u, dw - 80u);
            th = std::min<uint32_t>(720u, dh - 80u);
        }
        if (tw < 640) tw = 640;
        if (th < 480) th = 480;
        SDL_SetWindowSize(rt_window, static_cast<int>(tw), static_cast<int>(th));
        SDL_SetWindowPosition(rt_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        g_sh3_config.window_w = tw;
        g_sh3_config.window_h = th;
    } else if (mode == SCREEN_BORDERLESS) {
        SDL_SetWindowFullscreenMode(rt_window, nullptr);
        SDL_SetWindowFullscreen(rt_window, true);
    } else {
        SDL_DisplayID disp = SDL_GetDisplayForWindow(rt_window);
        if (!disp) disp = SDL_GetPrimaryDisplay();
        uint32_t tw = w ? w : g_sh3_config.default_game_w;
        uint32_t th = h ? h : g_sh3_config.default_game_h;
        SDL_DisplayMode chosen{};
        if (disp && SDL_GetClosestFullscreenDisplayMode(disp, static_cast<int>(tw), static_cast<int>(th), 0.0f, true, &chosen)) {
            SDL_SetWindowFullscreenMode(rt_window, &chosen);
        } else {
            SDL_SetWindowFullscreenMode(rt_window, nullptr);
        }
        SDL_SetWindowFullscreen(rt_window, true);
    }

    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(rt_window, &pw, &ph);
    if (pw > 0 && ph > 0) {
        g_win_w = static_cast<uint32_t>(pw);
        g_win_h = static_cast<uint32_t>(ph);
        g_resized = true;
    }
    static const char *kNames[3] = {"Windowed", "Borderless", "Full Screen"};
    rt_log("Screen mode -> %s (%ux%u)", kNames[mode], g_win_w.load(), g_win_h.load());
}

void rt_window_open(void) {
    if (rt_window) return;
    SDL_SetAppMetadata("SILENT HILL 3", "1.0.0.1", "com.konami.silenthill3");
    SDL_RegisterApp("{F713A21D-D7F1-4514-989B-EC45F2D49698}", CS_BYTEALIGNCLIENT | CS_OWNDC, GetModuleHandleW(nullptr));
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        rt_fatal("SDL_Init failed: %s", SDL_GetError());
    }
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE;
    if (getenv("SH3_HEADLESS")) flags |= SDL_WINDOW_HIDDEN;
    rt_window = SDL_CreateWindow("SILENT HILL 3",
                                 static_cast<int>(g_sh3_config.window_w),
                                 static_cast<int>(g_sh3_config.window_h),
                                 flags);
    if (!rt_window) {
        rt_fatal("SDL_CreateWindow failed: %s", SDL_GetError());
    }
    if (HWND hwnd = static_cast<HWND>(rt_window_hwnd())) {
        HINSTANCE hinst = GetModuleHandleW(nullptr);
        HICON hbig = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                   GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
        HICON hsmall = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                     GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
        if (hbig) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hbig));
        if (hsmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hsmall));
    }
    if (!getenv("SH3_HEADLESS") && g_sh3_config.screen_mode != SCREEN_WINDOWED) {
        rt_set_screen_mode(g_sh3_config.screen_mode, g_sh3_config.default_game_w, g_sh3_config.default_game_h);
    }
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(rt_window, &w, &h);
    g_win_w = static_cast<uint32_t>(w > 0 ? w : 1280);
    g_win_h = static_cast<uint32_t>(h > 0 ? h : 720);
    rt_log("SDL3 window opened (%ux%u, HWND=%p)", g_win_w.load(), g_win_h.load(), rt_window_hwnd());
}

void *rt_window_hwnd(void) {
    if (!rt_window) return nullptr;
    return SDL_GetPointerProperty(SDL_GetWindowProperties(rt_window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
}

bool rt_window_resized(uint32_t *out_w, uint32_t *out_h) {
    if (!g_resized.exchange(false)) return false;
    if (out_w) *out_w = g_win_w.load();
    if (out_h) *out_h = g_win_h.load();
    return true;
}

bool rt_should_quit(void) { return g_quit_posted.load(); }

static std::atomic<int> g_auto_prompt_style{PROMPT_KEYBOARD};
static std::atomic<uint32_t> g_input_device_seq{1u};
static float g_prompt_mouse_accum = 0.0f;

static void set_detected_input_device(int style) {
    if (style < PROMPT_KEYBOARD || style > PROMPT_PS) style = PROMPT_KEYBOARD;
    int prev = g_auto_prompt_style.exchange(style);
    if (prev != style) {
        g_input_device_seq.fetch_add(1u);
    }
}

int rt_get_detected_input_device(void) {
    int cur = g_auto_prompt_style.load();
    return (cur >= PROMPT_KEYBOARD && cur <= PROMPT_PS) ? cur : PROMPT_KEYBOARD;
}

uint32_t rt_get_input_device_seq(void) {
    return g_input_device_seq.load();
}

int rt_get_active_prompt_style(void) {
    if (g_sh3_config.button_prompts == PROMPT_KEYBOARD ||
        g_sh3_config.button_prompts == PROMPT_XBOX ||
        g_sh3_config.button_prompts == PROMPT_PS) {
        return g_sh3_config.button_prompts;
    }
    return rt_get_detected_input_device();
}

static int classify_gamepad_prompt_style(SDL_JoystickID which) {
    SDL_Gamepad *gp = SDL_GetGamepadFromID(which);
    SDL_GamepadType gt = gp ? SDL_GetGamepadType(gp) : SDL_GetGamepadTypeForID(which);
    if (gt == SDL_GAMEPAD_TYPE_PS3 || gt == SDL_GAMEPAD_TYPE_PS4 || gt == SDL_GAMEPAD_TYPE_PS5) {
        return PROMPT_PS;
    }
    return dinput_get_connected_gamepad_prompt_style();
}

void rt_pump_events(void) {
    if (!rt_window) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (g_imgui_sdl_ready) {
            ImGui_ImplSDL3_ProcessEvent(&e);
        }
        if (e.type == SDL_EVENT_QUIT) {
            rt_log("SDL_EVENT_QUIT received");
            sh3_save_config();
            g_quit_posted = true;
        } else if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
            g_win_focused = true;
        } else if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
            g_win_focused = false;
            rt_set_mouse_capture(false);
        } else if (e.type == SDL_EVENT_MOUSE_MOTION) {
            if (g_mouse_captured && !g_sh3_config.show_overlay) {
                g_mouse_dx += e.motion.xrel;
                g_mouse_dy += e.motion.yrel;
            }
            g_prompt_mouse_accum += fabsf(e.motion.xrel) + fabsf(e.motion.yrel);
            if (g_prompt_mouse_accum >= 24.0f) {
                g_prompt_mouse_accum = 0.0f;
                set_detected_input_device(PROMPT_KEYBOARD);
            }
        } else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            g_prompt_mouse_accum = 0.0f;
            set_detected_input_device(PROMPT_KEYBOARD);
        } else if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
            g_prompt_mouse_accum = 0.0f;
            set_detected_input_device(classify_gamepad_prompt_style(e.gbutton.which));
        } else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
            if (e.gaxis.value > 11000 || e.gaxis.value < -11000) {
                g_prompt_mouse_accum = 0.0f;
                set_detected_input_device(classify_gamepad_prompt_style(e.gaxis.which));
            }
        } else if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || e.type == SDL_EVENT_WINDOW_RESIZED) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(rt_window, &w, &h);
            if (w > 0 && h > 0) {
                g_win_w = static_cast<uint32_t>(w);
                g_win_h = static_cast<uint32_t>(h);
                g_resized = true;
            }
        } else if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) {
            g_prompt_mouse_accum = 0.0f;
            set_detected_input_device(PROMPT_KEYBOARD);
            bool no_mods = (e.key.mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI)) == 0;
            if (no_mods && e.key.scancode == SDL_SCANCODE_F2) {
                g_sh3_config.camera_mode = (g_sh3_config.camera_mode == CAM_ORIGINAL) ? CAM_OTS : CAM_ORIGINAL;
                rt_show_toast(g_sh3_config.camera_mode == CAM_OTS
                                  ? "Camera: Over-the-Shoulder [F2]"
                                  : "Camera: Original Classic [F2]");
                sh3_save_config();
            } else if (no_mods && e.key.scancode == SDL_SCANCODE_F3) {
                bool next = !g_sh3_config.modern_mode;
                sh3_apply_modern_preset(next);
                rt_show_toast(next ? "UI Style: Definitive [F3]" : "UI Style: Classic [F3]");
                sh3_save_config();
            } else if (no_mods && e.key.scancode == SDL_SCANCODE_F4) {
                g_sh3_config.modern_hud = !g_sh3_config.modern_hud;
                rt_show_toast(g_sh3_config.modern_hud ? "Aim Crosshair: ON [F4]" : "Aim Crosshair: OFF [F4]");
                sh3_save_config();
            } else if ((no_mods && e.key.scancode == SDL_SCANCODE_F11) ||
                       (e.key.scancode == SDL_SCANCODE_RETURN && (e.key.mod & SDL_KMOD_ALT))) {
                int next = (g_sh3_config.screen_mode == SCREEN_WINDOWED) ? SCREEN_BORDERLESS : SCREEN_WINDOWED;
                rt_set_screen_mode(next);
                sh3_save_config();
            }
        }
    }
}

static uint32_t call_wndproc(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    uint32_t a[4] = {hwnd, msg, w, l};
    return g_wndproc ? guest_call(g_wndproc, 4, a, 1) : 0;
}

SH3_WINAPI(u32_LoadCursorA, "LoadCursorA", 2) { return 1; }
SH3_WINAPI(u32_RegisterClassExA, "RegisterClassExA", 1) {
    g_wndproc = MEM32(ARG(0) + 8);
    return 0xC001u;
}
SH3_WINAPI(u32_CreateWindowExA, "CreateWindowExA", 12) {
    if (rt_trace) rt_log("  CreateWindowExA('%s', %dx%d)", ARG(2) ? GSTR(ARG(2)) : "", ARG(6), ARG(7));
    rt_window_open();
    return HWND_MAIN;
}
SH3_WINAPI(u32_ShowWindow, "ShowWindow", 2) { return 1; }
SH3_WINAPI(u32_UpdateWindow, "UpdateWindow", 1) { return 1; }
SH3_WINAPI(u32_DefWindowProcA, "DefWindowProcA", 4) {
    if (ARG(1) == 0x10u) call_wndproc(ARG(0), 2u, 0, 0);
    return 0;
}

static uint32_t g_posted[32][4] = {};
static int g_n_posted = 0;

SH3_WINAPI(u32_PostMessageA, "PostMessageA", 4) {
    if (g_n_posted >= 32) return 0;
    g_posted[g_n_posted][0] = ARG(0);
    g_posted[g_n_posted][1] = ARG(1);
    g_posted[g_n_posted][2] = ARG(2);
    g_posted[g_n_posted][3] = ARG(3);
    g_n_posted++;
    return 1;
}
SH3_WINAPI(u32_PostThreadMessageA, "PostThreadMessageA", 4) { return 1; }
SH3_WINAPI(u32_GetQueueStatus, "GetQueueStatus", 1) { return g_n_posted ? 0xFFFFu : 0u; }
SH3_WINAPI(u32_MsgWaitForMultipleObjects, "MsgWaitForMultipleObjects", 5) {
    rt_pump_events();
    if (g_n_posted || g_quit_posted.load()) return ARG(0);
    Sleep(1);
    return 0x102u;
}

static int next_message(uint32_t m, int remove) {
    rt_pump_events();
    if (!g_n_posted && !g_quit_posted.load()) return 0;
    memset(GPTR(m), 0, 28);
    if (g_n_posted) {
        memcpy(GPTR(m), g_posted[0], 16);
        if (remove) {
            memmove(g_posted, g_posted + 1, static_cast<size_t>(--g_n_posted) * sizeof(g_posted[0]));
        }
    } else {
        MEM32(m) = HWND_MAIN;
        MEM32(m + 4) = GUEST_WM_QUIT;
    }
    return 1;
}
SH3_WINAPI(u32_PeekMessageA, "PeekMessageA", 5) { return static_cast<uint32_t>(next_message(ARG(0), ARG(4) & 1u)); }
SH3_WINAPI(u32_GetMessageA, "GetMessageA", 4) {
    while (!next_message(ARG(0), 1)) Sleep(1);
    return MEM32(ARG(0) + 4) != GUEST_WM_QUIT ? 1u : 0u;
}
SH3_WINAPI(u32_TranslateMessage, "TranslateMessage", 1) { return 0; }
SH3_WINAPI(u32_DispatchMessageA, "DispatchMessageA", 1) {
    uint32_t m = ARG(0);
    return call_wndproc(MEM32(m), MEM32(m + 4), MEM32(m + 8), MEM32(m + 12));
}
SH3_WINAPI(u32_SendMessageA, "SendMessageA", 4) { return call_wndproc(ARG(0), ARG(1), ARG(2), ARG(3)); }
SH3_WINAPI(u32_PostQuitMessage, "PostQuitMessage", 1) { rt_log("PostQuitMessage(%d)", ARG(0)); g_quit_posted = true; return 0; }
SH3_WINAPI(u32_BeginPaint, "BeginPaint", 2) { memset(GPTR(ARG(1)), 0, 64); return 1; }
SH3_WINAPI(u32_EndPaint, "EndPaint", 2) { return 1; }
SH3_WINAPI(u32_MessageBoxA, "MessageBoxA", 4) {
    rt_log("MessageBoxA [%s]: %s", ARG(2) ? GSTR(ARG(2)) : "", ARG(1) ? GSTR(ARG(1)) : "");
    return 1;
}
SH3_WINAPI(u32_wvsprintfA, "wvsprintfA", 3) {
    char tmp[1025];
    int k = rt_format(tmp, sizeof(tmp), GSTR(ARG(1)), ARG(2));
    strcpy(static_cast<char *>(GPTR(ARG(0))), tmp);
    return static_cast<uint32_t>(k);
}
SH3_CDECL(u32_wsprintfA, "wsprintfA") {
    char tmp[1025];
    int k = rt_format(tmp, sizeof(tmp), GSTR(ARG(1)), g_esp + 12u);
    strcpy(static_cast<char *>(GPTR(ARG(0))), tmp);
    return static_cast<uint32_t>(k);
}
SH3_WINAPI(u32_DrawTextA, "DrawTextA", 5) { return 16; }
SH3_WINAPI(u32_DrawTextW, "DrawTextW", 5) { return 16; }
SH3_WINAPI(u32_KillTimer, "KillTimer", 2) { return 1; }
SH3_WINAPI(u32_RegisterWindowMessageA, "RegisterWindowMessageA", 1) {
    static uint32_t next = 0xC100u;
    return next++;
}
SH3_WINAPI(u32_AdjustWindowRectEx, "AdjustWindowRectEx", 4) { return 1; }
SH3_WINAPI(u32_InvalidateRect, "InvalidateRect", 3) { return 1; }
SH3_WINAPI(u32_RedrawWindow, "RedrawWindow", 4) { return 1; }
SH3_WINAPI(u32_ClipCursor, "ClipCursor", 1) { return 1; }
SH3_WINAPI(u32_SetForegroundWindow, "SetForegroundWindow", 1) { return 1; }
SH3_WINAPI(u32_GetForegroundWindow, "GetForegroundWindow", 0) {
    return (rt_window_focused() || rt_ui_mouse_test_active(nullptr)) ? HWND_MAIN : 0u;
}
SH3_WINAPI(u32_SetFocus, "SetFocus", 1) { return HWND_MAIN; }
SH3_WINAPI(u32_FindWindowA, "FindWindowA", 2) { return 0; }
SH3_WINAPI(u32_LoadIconA, "LoadIconA", 2) { return 1; }
SH3_WINAPI(u32_SetCursor, "SetCursor", 1) { return 0; }
SH3_WINAPI(u32_IsIconic, "IsIconic", 1) { return 0; }
SH3_WINAPI(u32_SetWindowPos, "SetWindowPos", 7) { return 1; }
SH3_WINAPI(u32_AttachThreadInput, "AttachThreadInput", 3) { return 1; }
SH3_WINAPI(u32_GetWindowThreadProcessId, "GetWindowThreadProcessId", 2) {
    if (ARG(1)) MEM32(ARG(1)) = 0x1234u;
    return 0x100u;
}
SH3_WINAPI(u32_RegisterDeviceNotificationA, "RegisterDeviceNotificationA", 3) { return 1; }
SH3_WINAPI(u32_UnregisterDeviceNotification, "UnregisterDeviceNotification", 1) { return 1; }
SH3_WINAPI(u32_ChangeDisplaySettingsA, "ChangeDisplaySettingsA", 2) { return 0; }
SH3_WINAPI(u32_SystemParametersInfoA, "SystemParametersInfoA", 4) { return 1; }
SH3_WINAPI(u32_ClientToScreen, "ClientToScreen", 2) { return 1; }
SH3_WINAPI(u32_ScreenToClient, "ScreenToClient", 2) { return 1; }
SH3_WINAPI(u32_GetCursorPos, "GetCursorPos", 1) {
    uint32_t pt_va = ARG(0);
    if (!pt_va) return 0;
    if (g_mouse_captured || g_sh3_config.show_overlay || !rt_window) {
        MEM32(pt_va) = static_cast<uint32_t>(g_last_ui_pt_x);
        MEM32(pt_va + 4u) = static_cast<uint32_t>(g_last_ui_pt_y);
        return 1;
    }

    int lw = 0, lh = 0, pw = 0, ph = 0;
    SDL_GetWindowSize(rt_window, &lw, &lh);
    SDL_GetWindowSizeInPixels(rt_window, &pw, &ph);
    if (pw <= 0 || ph <= 0) { pw = static_cast<int>(rt_res_w); ph = static_cast<int>(rt_res_h); }
    if (lw <= 0 || lh <= 0) { lw = pw; lh = ph; }

    double px = 0.0, py = 0.0;
    float test_nx = 0.5f, test_ny = 0.5f;
    if (parse_ui_mouse_test(&test_nx, &test_ny, nullptr)) {
        px = static_cast<double>(test_nx) * static_cast<double>(pw);
        py = static_cast<double>(test_ny) * static_cast<double>(ph);
    } else {
        float mx = 0.0f, my = 0.0f;
        SDL_GetMouseState(&mx, &my);
        px = static_cast<double>(mx) * (static_cast<double>(pw) / static_cast<double>(lw));
        py = static_cast<double>(my) * (static_cast<double>(ph) / static_cast<double>(lh));
    }

    uint32_t bb_w = MEM32(0x0072C780u);
    uint32_t bb_h = MEM32(0x0072C784u);
    if (bb_w < 320u || bb_h < 240u) { bb_w = rt_res_w; bb_h = rt_res_h; }

    double vp_x = 0.0, vp_y = 0.0;
    double vp_w = static_cast<double>(pw);
    double vp_h = static_cast<double>(ph);
    if (!g_sh3_config.widescreen_override && bb_w > 0u && bb_h > 0u) {
        double scale = std::min(vp_w / static_cast<double>(bb_w), vp_h / static_cast<double>(bb_h));
        vp_w = static_cast<double>(bb_w) * scale;
        vp_h = static_cast<double>(bb_h) * scale;
        vp_x = (static_cast<double>(pw) - vp_w) * 0.5;
        vp_y = (static_cast<double>(ph) - vp_h) * 0.5;
    }

    double bb_asp = static_cast<double>(bb_w) / static_cast<double>(bb_h);
    double nx = 0.5;
    if (g_sh3_config.widescreen_fix && bb_asp > 1.35) {
        double ui_w = vp_h * (4.0 / 3.0);
        double ui_x0 = vp_x + (vp_w - ui_w) * 0.5;
        nx = (ui_w > 1.0) ? ((px - ui_x0) / ui_w) : 0.5;
    } else {
        nx = (vp_w > 1.0) ? ((px - vp_x) / vp_w) : 0.5;
    }
    double ny = (vp_h > 1.0) ? ((py - vp_y) / vp_h) : 0.5;

    g_last_ui_pt_x = static_cast<int32_t>(nx * static_cast<double>(bb_w) + (nx >= 0.0 ? 0.5 : -0.5));
    g_last_ui_pt_y = static_cast<int32_t>(ny * static_cast<double>(bb_h) + (ny >= 0.0 ? 0.5 : -0.5));
    MEM32(pt_va) = static_cast<uint32_t>(g_last_ui_pt_x);
    MEM32(pt_va + 4u) = static_cast<uint32_t>(g_last_ui_pt_y);
    return 1;
}
SH3_WINAPI(u32_SetCursorPos, "SetCursorPos", 2) { return 1; }
SH3_WINAPI(u32_GetKeyState, "GetKeyState", 1) {
    uint32_t vk = ARG(0);
    if (g_mouse_captured || g_sh3_config.show_overlay || !rt_window ||
        modern_inventory_active() || modern_pause_menu_active() ||
        modern_options_active() || modern_title_active()) return 0;
    int test_mask = 0;
    bool pressed = false;
    if (rt_ui_mouse_test_active(&test_mask)) {
        if (vk == 1u) pressed = (test_mask & 1) != 0;
        else if (vk == 2u) pressed = (test_mask & 2) != 0;
        else if (vk == 4u) pressed = (test_mask & 4) != 0;
    } else if (!getenv("SH3_HEADLESS") && rt_window_focused()) {
        SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
        if (vk == 1u) pressed = (mb & SDL_BUTTON_LMASK) != 0;
        else if (vk == 2u) pressed = (mb & SDL_BUTTON_RMASK) != 0;
        else if (vk == 4u) pressed = (mb & SDL_BUTTON_MMASK) != 0;
    }
    return pressed ? 0x0000FF80u : 0u;
}
SH3_WINAPI(u32_GetSystemMetrics, "GetSystemMetrics", 1) {
    if (ARG(0) == 0) return rt_res_w;
    if (ARG(0) == 1) return rt_res_h;
    return 0;
}
SH3_WINAPI(u32_GetWindowRect, "GetWindowRect", 2) {
    uint32_t r[4] = {0, 0, rt_res_w, rt_res_h};
    memcpy(GPTR(ARG(1)), r, sizeof(r));
    return 1;
}
static uint32_t g_window_long[8] = {};
SH3_WINAPI(u32_SetWindowLongA, "SetWindowLongA", 3) {
    int32_t idx = static_cast<int32_t>(ARG(1));
    uint32_t old = (idx == -4) ? g_wndproc : g_window_long[ARG(1) & 7u];
    if (idx == -4) g_wndproc = ARG(2);
    else g_window_long[ARG(1) & 7u] = ARG(2);
    return old;
}
SH3_WINAPI(u32_GetWindowLongA, "GetWindowLongA", 2) {
    return static_cast<int32_t>(ARG(1)) == -4 ? g_wndproc : g_window_long[ARG(1) & 7u];
}
SH3_WINAPI(u32_GetClassLongA, "GetClassLongA", 2) { return 0; }
SH3_WINAPI(u32_CallWindowProcA, "CallWindowProcA", 5) {
    uint32_t a[4] = {ARG(1), ARG(2), ARG(3), ARG(4)};
    return guest_call(ARG(0), 4, a, 1);
}
SH3_WINAPI(u32_EnumDisplaySettingsA, "EnumDisplaySettingsA", 3) {
    uint32_t idx = ARG(1);
    uint32_t m = ARG(2);
    uint32_t n = 0;
    const Sh3DisplayMode *modes = rt_get_display_modes(&n);
    uint32_t w = rt_res_w, h = rt_res_h, hz = 60;
    if (idx == 0xFFFFFFFFu || idx == 0xFFFFFFFEu) {
        rt_query_desktop_res(&w, &h);
    } else if (idx < n) {
        w = modes[idx].w;
        h = modes[idx].h;
        hz = modes[idx].hz;
    } else {
        return 0;
    }
    MEM32(m + 104) = 32;
    MEM32(m + 108) = w;
    MEM32(m + 112) = h;
    MEM32(m + 120) = hz;
    return 1;
}

SH3_WINAPI(gdi_DeleteObject, "DeleteObject", 1) { return 1; }
SH3_WINAPI(gdi_GetStockObject, "GetStockObject", 1) { return 0x00020000u + ARG(0); }
SH3_WINAPI(gdi_CreateFontIndirectA, "CreateFontIndirectA", 1) { return 0x00030001u; }
SH3_WINAPI(gdi_CreateCompatibleDC, "CreateCompatibleDC", 1) { return 0x00040001u; }
SH3_WINAPI(gdi_DeleteDC, "DeleteDC", 1) { return 1; }
SH3_WINAPI(gdi_SelectObject, "SelectObject", 2) { return 0x00030001u; }
SH3_WINAPI(gdi_SetTextColor, "SetTextColor", 2) { return 0; }
SH3_WINAPI(gdi_SetBkColor, "SetBkColor", 2) { return 0; }
SH3_WINAPI(gdi_SetBkMode, "SetBkMode", 2) { return 1; }
SH3_WINAPI(gdi_GetObjectA, "GetObjectA", 3) {
    if (ARG(2)) memset(GPTR(ARG(2)), 0, ARG(1));
    return ARG(1);
}
SH3_WINAPI(gdi_CreateDIBSection, "CreateDIBSection", 6) {
    uint32_t bmi = ARG(1);
    int32_t w = bmi ? static_cast<int32_t>(MEM32(bmi + 4)) : 64;
    int32_t h = bmi ? abs(static_cast<int32_t>(MEM32(bmi + 8))) : 64;
    if (w <= 0) w = 64;
    if (h <= 0) h = 64;
    uint32_t bits = galloc(static_cast<uint32_t>(w * h * 4));
    if (ARG(3)) MEM32(ARG(3)) = bits;
    return 0x00050001u;
}

static constexpr uint32_t HKEY_SH3 = 0x53483300u;
static uint32_t reg_open(uint32_t subkey, uint32_t out) {
    if (!subkey || _stricmp(GSTR(subkey), "SOFTWARE\\KONAMI\\SILENT HILL 3") != 0) return 2;
    MEM32(out) = HKEY_SH3;
    return 0;
}
SH3_WINAPI(adv_RegOpenKeyA, "RegOpenKeyA", 3) { return reg_open(ARG(1), ARG(2)); }
SH3_WINAPI(adv_RegOpenKeyExA, "RegOpenKeyExA", 5) { return reg_open(ARG(1), ARG(4)); }
SH3_WINAPI(adv_RegQueryValueExA, "RegQueryValueExA", 6) {
    const char *name = ARG(1) ? GSTR(ARG(1)) : "";
    const char *val = nullptr;
    if (ARG(0) == HKEY_SH3) {
        if (_stricmp(name, "data") == 0 || _stricmp(name, "movie") == 0 || _stricmp(name, "sound") == 0) {
            val = "C:\\SH3\\";
        } else if (_stricmp(name, "save") == 0) {
            val = "C:\\SH3\\savedata\\";
        }
    }
    if (!val) return 2;
    uint32_t n = static_cast<uint32_t>(strlen(val) + 1);
    uint32_t room = ARG(5) ? MEM32(ARG(5)) : 0;
    if (ARG(3)) MEM32(ARG(3)) = 1;
    if (ARG(5)) MEM32(ARG(5)) = n;
    if (!ARG(4)) return 0;
    if (room < n) return 234;
    memcpy(GPTR(ARG(4)), val, n);
    return 0;
}
SH3_WINAPI(adv_RegCloseKey, "RegCloseKey", 1) { return 0; }

SH3_WINAPI(ole_CoInitialize, "CoInitialize", 1) { return 0; }
SH3_WINAPI(ole_CoUninitialize, "CoUninitialize", 0) { return 0; }
SH3_WINAPI(ole_CoFreeUnusedLibraries, "CoFreeUnusedLibraries", 0) { return 0; }
SH3_WINAPI(ole_CoTaskMemAlloc, "CoTaskMemAlloc", 1) { return galloc(ARG(0)); }
SH3_WINAPI(ole_CoTaskMemFree, "CoTaskMemFree", 1) { gfree(ARG(0)); return 0; }
SH3_WINAPI(ole_CoCreateInstance, "CoCreateInstance", 5) {
    uint32_t c = ARG(0);
    rt_log("CoCreateInstance(%08X-%04X): REGDB_E_CLASSNOTREG (DirectShow FMV skipped for now)",
           MEM32(c), *static_cast<uint16_t *>(GPTR(c + 4)));
    MEM32(ARG(4)) = 0;
    return 0x80040154u;
}
SH3_WINAPI(oleaut_SysAllocString, "OLEAUT32#2", 1) {
    uint32_t n = 0;
    while (*static_cast<uint16_t *>(GPTR(ARG(0) + 2 * n))) n++;
    uint32_t b = galloc(4 + 2 * n + 2);
    MEM32(b) = 2 * n;
    memcpy(GPTR(b + 4), GPTR(ARG(0)), 2 * n);
    return b + 4;
}
SH3_WINAPI(oleaut_SysFreeString, "OLEAUT32#6", 1) {
    if (ARG(0)) gfree(ARG(0) - 4);
    return 0;
}
SH3_WINAPI(imm_ImmGetContext, "ImmGetContext", 1) { return 0; }
SH3_WINAPI(imm_ImmAssociateContext, "ImmAssociateContext", 2) { return 0; }
