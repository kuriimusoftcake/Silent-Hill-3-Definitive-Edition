#include "../runtime/rt.h"
#include "../game/game_config.h"
#include "../game/definitive_edition.h"
#include "../game/definitive_ui.h"

#include <SDL3/SDL.h>
#include "imgui.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

void sh3_link_dinput(void) {}

enum DiDevKind { DEV_KEYBOARD = 1, DEV_MOUSE = 2, DEV_PAD = 3 };

#define DEV_KIND(o)   MEM32((o) + 4)
#define DEV_SIZE(o)   MEM32((o) + 8)
#define DEV_MIN(o)    MEM32((o) + 12)
#define DEV_MAX(o)    MEM32((o) + 16)
#define DEV_FORMAT(o) MEM32((o) + 20)

static SDL_Gamepad *g_pad = nullptr;

static SDL_Gamepad *get_pad(void) {
    if (g_pad && !SDL_GamepadConnected(g_pad)) {
        SDL_CloseGamepad(g_pad);
        g_pad = nullptr;
    }
    if (!g_pad) {
        int count = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        if (ids && count > 0) {
            g_pad = SDL_OpenGamepad(ids[0]);
        }
        SDL_free(ids);
    }
    return g_pad;
}

static void fill_device_instance(uint32_t di, int kind) {
    memset(GPTR(di), 0, 580);
    MEM32(di) = 580;
    MEM32(di + 4) = 0x53480000u + static_cast<uint32_t>(kind);
    MEM32(di + 20) = 0x53480000u + static_cast<uint32_t>(kind);
    MEM32(di + 36) = (kind == DEV_PAD) ? 0x10215u : (kind == DEV_KEYBOARD ? 0x13u : 0x12u);
    const char *name = (kind == DEV_PAD) ? "Gamepad" : (kind == DEV_KEYBOARD ? "Keyboard" : "Mouse");
    strcpy(static_cast<char *>(GPTR(di + 40)), name);
    strcpy(static_cast<char *>(GPTR(di + 300)), name);
}

struct PadObj {
    uint32_t guid, ofs, type;
    const char *name;
};
static const PadObj kPadObjs[] = {
    {0xA36D02E0u, 0, 0x002, "X Axis"},     {0xA36D02E1u, 4, 0x102, "Y Axis"},
    {0xA36D02E2u, 8, 0x202, "Z Axis"},     {0xA36D02E3u, 20, 0x502, "Z Rotation"},
    {0xA36D02F2u, 32, 0x010, "Hat Switch"},
    {0xA36D02F0u, 48, 0x004, "Button 0"},  {0xA36D02F0u, 49, 0x104, "Button 1"},
    {0xA36D02F0u, 50, 0x204, "Button 2"},  {0xA36D02F0u, 51, 0x304, "Button 3"},
    {0xA36D02F0u, 52, 0x404, "Button 4"},  {0xA36D02F0u, 53, 0x504, "Button 5"},
    {0xA36D02F0u, 54, 0x604, "Button 6"},  {0xA36D02F0u, 55, 0x704, "Button 7"},
    {0xA36D02F0u, 56, 0x804, "Button 8"},  {0xA36D02F0u, 57, 0x904, "Button 9"},
    {0xA36D02F0u, 58, 0xA04, "Button 10"}, {0xA36D02F0u, 59, 0xB04, "Button 11"},
};

static void pad_obj_fill(uint32_t inst, const PadObj &o) {
    memset(GPTR(inst), 0, 316);
    MEM32(inst) = 316;
    MEM32(inst + 4) = o.guid;
    *static_cast<uint16_t *>(GPTR(inst + 8)) = 0xC9F3u;
    *static_cast<uint16_t *>(GPTR(inst + 10)) = 0x11CFu;
    memcpy(GPTR(inst + 12), "\xBF\xC7\x44\x45\x53\x54\x00\x00", 8);
    MEM32(inst + 20) = o.ofs;
    MEM32(inst + 24) = o.type;
    snprintf(static_cast<char *>(GPTR(inst + 32)), 260, "%s", o.name);
}

#define EFF_GUID(o) MEM32((o) + 4)
#define EFF_MAG(o)  MEM32((o) + 8)
#define EFF_DUR(o)  MEM32((o) + 12)
#define EFF_ON(o)   MEM32((o) + 16)
static bool g_ff_muted = false;

static void do_rumble(uint32_t mag, uint32_t dur_us) {
    SDL_Gamepad *c = get_pad();
    if (!c) return;
    if (g_ff_muted) mag = 0;
    uint32_t ms = (dur_us == 0xFFFFFFFFu || dur_us == 0) ? 10000u : (dur_us + 999u) / 1000u;
    if (ms > 10000u) ms = 10000u;
    uint16_t v = static_cast<uint16_t>(mag > 10000u ? 0xFFFFu : (mag * 0xFFFFu / 10000u));
    SDL_RumbleGamepad(c, v, v, mag ? ms : 0u);
}

void dinput_rumble_stop(void) { do_rumble(0, 0); }

static void apply_radial_deadzone(float raw_x, float raw_y, float dz, float curve_mix,
                                  float *out_x, float *out_y) {
    float mag = sqrtf(raw_x * raw_x + raw_y * raw_y);
    if (mag <= dz || mag < 1e-5f) {
        if (out_x) *out_x = 0.0f;
        if (out_y) *out_y = 0.0f;
        return;
    }
    float scaled = std::min(1.0f, (mag - dz) / (1.0f - dz));
    if (curve_mix > 0.0f) {
        scaled = scaled * ((1.0f - curve_mix) + curve_mix * scaled);
    }
    if (out_x) *out_x = (raw_x / mag) * scaled;
    if (out_y) *out_y = (raw_y / mag) * scaled;
}

void dinput_get_left_stick(float *out_x, float *out_y) {
    float lx = 0.0f, ly = 0.0f;
    SDL_Gamepad *c = get_pad();
    if (c && rt_window_focused()) {
        float rx = static_cast<float>(SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFTX)) / 32767.0f;
        float ry = static_cast<float>(SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFTY)) / 32767.0f;
        apply_radial_deadzone(rx, ry, 0.16f, 0.0f, &lx, &ly);
    }
    if (out_x) *out_x = lx;
    if (out_y) *out_y = ly;
}

void dinput_get_right_stick(float *out_x, float *out_y) {
    float rx = 0.0f, ry = 0.0f;
    SDL_Gamepad *c = get_pad();
    if (c && rt_window_focused()) {
        float raw_x = static_cast<float>(SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_RIGHTX)) / 32767.0f;
        float raw_y = static_cast<float>(SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_RIGHTY)) / 32767.0f;
        apply_radial_deadzone(raw_x, raw_y, 0.16f, 0.55f, &rx, &ry);
    }
    if (out_x) *out_x = rx;
    if (out_y) *out_y = ry;
}

uint32_t dinput_pad_menu_mask(void) {
    static uint32_t s_stick_dir = 0u;
    SDL_Gamepad *c = get_pad();
    if (!c || !rt_window_focused()) {
        s_stick_dir = 0u;
        return 0u;
    }
    int16_t lx = SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFTX);
    int16_t ly = SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFTY);
    int32_t ax = (lx < 0) ? -static_cast<int32_t>(lx) : static_cast<int32_t>(lx);
    int32_t ay = (ly < 0) ? -static_cast<int32_t>(ly) : static_cast<int32_t>(ly);

    static constexpr int32_t kEngage  = 20500;
    static constexpr int32_t kRelease = 11500;
    bool stick_up    = (s_stick_dir & 1u) ? (ly < -kRelease) : (ly < -kEngage && ay * 10 >= ax * 7);
    bool stick_down  = (s_stick_dir & 2u) ? (ly >  kRelease) : (ly >  kEngage && ay * 10 >= ax * 7);
    bool stick_left  = (s_stick_dir & 4u) ? (lx < -kRelease) : (lx < -kEngage && ax * 10 >= ay * 7);
    bool stick_right = (s_stick_dir & 8u) ? (lx >  kRelease) : (lx >  kEngage && ax * 10 >= ay * 7);
    if (stick_up && stick_down)     { stick_up = (ly < 0); stick_down = !stick_up; }
    if (stick_left && stick_right)  { stick_left = (lx < 0); stick_right = !stick_left; }
    s_stick_dir = (stick_up ? 1u : 0u) | (stick_down ? 2u : 0u) |
                  (stick_left ? 4u : 0u) | (stick_right ? 8u : 0u);

    uint32_t m = 0u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_UP)    || stick_up)    m |= 1u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_DOWN)  || stick_down)  m |= 2u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_LEFT)  || stick_left)  m |= 4u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || stick_right) m |= 8u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_SOUTH))                     m |= 16u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_EAST) ||
        SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_START))                     m |= 32u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))             m |= 64u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER))            m |= 128u;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_WEST))                      m |= 256u;
    return m;
}

bool dinput_pad_bind_down(uint8_t pad_btn) {
    SDL_Gamepad *c = get_pad();
    if (!c || !rt_window_focused()) return false;
    switch (pad_btn) {
    case PAD_SOUTH:      return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_SOUTH);
    case PAD_EAST:       return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_EAST);
    case PAD_WEST:       return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_WEST);
    case PAD_NORTH:      return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_NORTH);
    case PAD_LB:         return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    case PAD_RB:         return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    case PAD_LT:         return SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)  > 14000;
    case PAD_RT:         return SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 14000;
    case PAD_BACK:       return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_BACK) ||
                                SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_TOUCHPAD);
    case PAD_START:      return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_START);
    case PAD_L3:         return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_LEFT_STICK);
    case PAD_R3:         return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    case PAD_DPAD_UP:    return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_UP);
    case PAD_DPAD_DOWN:  return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    case PAD_DPAD_LEFT:  return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    case PAD_DPAD_RIGHT: return SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    default: return false;
    }
}

int dinput_pad_poll_any_pressed(void) {
    for (uint8_t b = 0; b < PAD_BTN_COUNT; b++) {
        if (dinput_pad_bind_down(b)) return static_cast<int>(b);
    }
    return -1;
}

int dinput_get_connected_gamepad_prompt_style(void) {
    SDL_Gamepad *c = get_pad();
    if (!c) return PROMPT_XBOX;
    SDL_GamepadType gt = SDL_GetGamepadType(c);
    if (gt == SDL_GAMEPAD_TYPE_PS3 || gt == SDL_GAMEPAD_TYPE_PS4 || gt == SDL_GAMEPAD_TYPE_PS5) {
        return PROMPT_PS;
    }
    return PROMPT_XBOX;
}

static void eff_read(uint32_t e, uint32_t p, uint32_t flags) {
    if (!p) return;
    if (flags & 1u) EFF_DUR(e) = MEM32(p + 8);
    uint32_t gain = (flags & 4u) ? MEM32(p + 16) : 10000u;
    if (gain > 10000u || !(flags & 4u)) gain = 10000u;
    uint32_t cb = MEM32(p + 44), ts = MEM32(p + 48);
    if ((flags & 0x200u) && ts && cb >= 4) {
        int32_t m = static_cast<int32_t>(MEM32(ts));
        if (EFF_GUID(e) == 0x13541C21u && cb >= 8) {
            int32_t b = static_cast<int32_t>(MEM32(ts + 4));
            if (abs(b) > abs(m)) m = b;
        }
        EFF_MAG(e) = static_cast<uint32_t>(abs(m)) * gain / 10000u;
    }
}

SH3_METHOD(eff_AddRef, 1) { return 1; }
SH3_METHOD(eff_Release, 1) { if (EFF_ON(THIS)) do_rumble(0, 0); return 0; }
SH3_METHOD(eff_Initialize, 4) { return 0; }
SH3_METHOD(eff_GetEffectGuid, 2) { memset(GPTR(ARG(1)), 0, 16); MEM32(ARG(1)) = EFF_GUID(THIS); return 0; }
SH3_METHOD(eff_GetParameters, 3) { return 0; }
SH3_METHOD(eff_SetParameters, 3) {
    eff_read(THIS, ARG(1), ARG(2));
    if (EFF_ON(THIS) || (ARG(2) & 0x20000000u)) {
        EFF_ON(THIS) = 1;
        do_rumble(EFF_MAG(THIS), EFF_DUR(THIS));
    }
    return 0;
}
SH3_METHOD(eff_Start, 3) { EFF_ON(THIS) = 1; do_rumble(EFF_MAG(THIS), EFF_DUR(THIS)); return 0; }
SH3_METHOD(eff_Stop, 1) { EFF_ON(THIS) = 0; do_rumble(0, 0); return 0; }
SH3_METHOD(eff_GetEffectStatus, 2) { MEM32(ARG(1)) = EFF_ON(THIS) ? 1u : 0u; return 0; }
SH3_METHOD(eff_Download, 1) { return 0; }
SH3_METHOD(eff_Unload, 1) { return 0; }
SH3_METHOD(eff_Escape, 2) { return 0x80004001u; }

static const ComEntry kEffVt[] = {
    {"IDirectInputEffect::QueryInterface", nullptr}, {"IDirectInputEffect::AddRef", eff_AddRef},
    {"IDirectInputEffect::Release", eff_Release}, {"IDirectInputEffect::Initialize", eff_Initialize},
    {"IDirectInputEffect::GetEffectGuid", eff_GetEffectGuid}, {"IDirectInputEffect::GetParameters", eff_GetParameters},
    {"IDirectInputEffect::SetParameters", eff_SetParameters}, {"IDirectInputEffect::Start", eff_Start},
    {"IDirectInputEffect::Stop", eff_Stop}, {"IDirectInputEffect::GetEffectStatus", eff_GetEffectStatus},
    {"IDirectInputEffect::Download", eff_Download}, {"IDirectInputEffect::Unload", eff_Unload},
    {"IDirectInputEffect::Escape", eff_Escape},
};

static uint8_t scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_ESCAPE: return 0x01;
    case SDL_SCANCODE_1: return 0x02; case SDL_SCANCODE_2: return 0x03; case SDL_SCANCODE_3: return 0x04;
    case SDL_SCANCODE_4: return 0x05; case SDL_SCANCODE_5: return 0x06; case SDL_SCANCODE_6: return 0x07;
    case SDL_SCANCODE_7: return 0x08; case SDL_SCANCODE_8: return 0x09; case SDL_SCANCODE_9: return 0x0A;
    case SDL_SCANCODE_0: return 0x0B; case SDL_SCANCODE_MINUS: return 0x0C; case SDL_SCANCODE_EQUALS: return 0x0D;
    case SDL_SCANCODE_BACKSPACE: return 0x0E; case SDL_SCANCODE_TAB: return 0x0F;
    case SDL_SCANCODE_Q: return 0x10; case SDL_SCANCODE_W: return 0x11; case SDL_SCANCODE_E: return 0x12;
    case SDL_SCANCODE_R: return 0x13; case SDL_SCANCODE_T: return 0x14; case SDL_SCANCODE_Y: return 0x15;
    case SDL_SCANCODE_U: return 0x16; case SDL_SCANCODE_I: return 0x17; case SDL_SCANCODE_O: return 0x18;
    case SDL_SCANCODE_P: return 0x19; case SDL_SCANCODE_LEFTBRACKET: return 0x1A; case SDL_SCANCODE_RIGHTBRACKET: return 0x1B;
    case SDL_SCANCODE_RETURN: return 0x1C; case SDL_SCANCODE_LCTRL: return 0x1D;
    case SDL_SCANCODE_A: return 0x1E; case SDL_SCANCODE_S: return 0x1F; case SDL_SCANCODE_D: return 0x20;
    case SDL_SCANCODE_F: return 0x21; case SDL_SCANCODE_G: return 0x22; case SDL_SCANCODE_H: return 0x23;
    case SDL_SCANCODE_J: return 0x24; case SDL_SCANCODE_K: return 0x25; case SDL_SCANCODE_L: return 0x26;
    case SDL_SCANCODE_SEMICOLON: return 0x27; case SDL_SCANCODE_APOSTROPHE: return 0x28; case SDL_SCANCODE_GRAVE: return 0x29;
    case SDL_SCANCODE_LSHIFT: return 0x2A; case SDL_SCANCODE_BACKSLASH: return 0x2B;
    case SDL_SCANCODE_Z: return 0x2C; case SDL_SCANCODE_X: return 0x2D; case SDL_SCANCODE_C: return 0x2E;
    case SDL_SCANCODE_V: return 0x2F; case SDL_SCANCODE_B: return 0x30; case SDL_SCANCODE_N: return 0x31;
    case SDL_SCANCODE_M: return 0x32; case SDL_SCANCODE_COMMA: return 0x33; case SDL_SCANCODE_PERIOD: return 0x34;
    case SDL_SCANCODE_SLASH: return 0x35; case SDL_SCANCODE_RSHIFT: return 0x36; case SDL_SCANCODE_KP_MULTIPLY: return 0x37;
    case SDL_SCANCODE_LALT: return 0x38; case SDL_SCANCODE_SPACE: return 0x39; case SDL_SCANCODE_CAPSLOCK: return 0x3A;
    case SDL_SCANCODE_F1: return 0x3B; case SDL_SCANCODE_F2: return 0x3C; case SDL_SCANCODE_F3: return 0x3D;
    case SDL_SCANCODE_F4: return 0x3E; case SDL_SCANCODE_F5: return 0x3F; case SDL_SCANCODE_F6: return 0x40;
    case SDL_SCANCODE_F7: return 0x41; case SDL_SCANCODE_F8: return 0x42; case SDL_SCANCODE_F9: return 0x43;
    case SDL_SCANCODE_F10: return 0x44;
    case SDL_SCANCODE_KP_7: return 0x47; case SDL_SCANCODE_KP_8: return 0x48; case SDL_SCANCODE_KP_9: return 0x49;
    case SDL_SCANCODE_KP_MINUS: return 0x4A; case SDL_SCANCODE_KP_4: return 0x4B; case SDL_SCANCODE_KP_5: return 0x4C;
    case SDL_SCANCODE_KP_6: return 0x4D; case SDL_SCANCODE_KP_PLUS: return 0x4E; case SDL_SCANCODE_KP_1: return 0x4F;
    case SDL_SCANCODE_KP_2: return 0x50; case SDL_SCANCODE_KP_3: return 0x51; case SDL_SCANCODE_KP_0: return 0x52;
    case SDL_SCANCODE_KP_PERIOD: return 0x53; case SDL_SCANCODE_F11: return 0x57; case SDL_SCANCODE_F12: return 0x58;
    case SDL_SCANCODE_KP_ENTER: return 0x9C; case SDL_SCANCODE_RCTRL: return 0x9D; case SDL_SCANCODE_KP_DIVIDE: return 0xB5;
    case SDL_SCANCODE_RALT: return 0xB8; case SDL_SCANCODE_HOME: return 0xC7; case SDL_SCANCODE_UP: return 0xC8;
    case SDL_SCANCODE_PAGEUP: return 0xC9; case SDL_SCANCODE_LEFT: return 0xCB; case SDL_SCANCODE_RIGHT: return 0xCD;
    case SDL_SCANCODE_END: return 0xCF; case SDL_SCANCODE_DOWN: return 0xD0; case SDL_SCANCODE_PAGEDOWN: return 0xD1;
    case SDL_SCANCODE_INSERT: return 0xD2; case SDL_SCANCODE_DELETE: return 0xD3;
    default: return 0;
    }
}

static uint32_t map_axis(uint32_t dev, int v) {
    int32_t lo = static_cast<int32_t>(DEV_MIN(dev)), hi = static_cast<int32_t>(DEV_MAX(dev));
    return static_cast<uint32_t>(lo + static_cast<int32_t>((static_cast<int64_t>(v) + 32768) * (hi - lo) / 65535));
}

static int32_t read_pad_axis(SDL_Gamepad *c, uint32_t dev, int i) {
    static const SDL_GamepadAxis ax[4] = {
        SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY,
        SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY
    };
    return static_cast<int32_t>(map_axis(dev, c ? SDL_GetGamepadAxis(c, ax[i]) : 0));
}

static int read_pad_button(SDL_Gamepad *c, int i) {
    static const SDL_GamepadButton bt[12] = {
        SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_NORTH,
        SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
        SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_BUTTON_INVALID,
        SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START,
        SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK
    };
    if (!c || i < 0 || i >= 12) return 0;
    if (i == 6) return SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000 ? 1 : 0;
    if (i == 7) return SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000 ? 1 : 0;
    return SDL_GetGamepadButton(c, bt[i]) ? 1 : 0;
}

static uint32_t read_pad_pov(SDL_Gamepad *c) {
    if (!c) return 0xFFFFFFFFu;
    int dx = (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) ? 1 : 0) -
             (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_LEFT) ? 1 : 0);
    int dy = (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_DOWN) ? 1 : 0) -
             (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_UP) ? 1 : 0);
    static const int pov[3][3] = {{31500, 0, 4500}, {27000, -1, 9000}, {22500, 18000, 13500}};
    return (dx || dy) ? static_cast<uint32_t>(pov[dy + 1][dx + 1]) : 0xFFFFFFFFu;
}

static void fill_pad_state(uint32_t dev, uint32_t out, uint32_t size, bool force_neutral = false) {
    SDL_Gamepad *c = (force_neutral || !rt_window_focused()) ? nullptr : get_pad();
    memset(GPTR(out), 0, size);
    uint32_t fmt = DEV_FORMAT(dev);
    uint32_t n = fmt ? MEM32(fmt + 16) : 0;
    uint32_t objs = fmt ? MEM32(fmt + 20) : 0;
    static const uint32_t axis_guid[4] = {0xA36D02E0u, 0xA36D02E1u, 0xA36D02E2u, 0xA36D02E3u};
    int next[3] = {0, 0, 0};
    for (uint32_t i = 0; i < n; i++) {
        uint32_t o = objs + 16u * i;
        uint32_t guid = MEM32(o) ? MEM32(MEM32(o)) : 0;
        uint32_t ofs = MEM32(o + 4), type = MEM32(o + 8);
        int kind = -1, inst = 0;
        for (int a = 0; a < 4; a++) {
            if (guid == axis_guid[a]) { kind = 0; inst = a; }
        }
        if (kind < 0) {
            if (guid == 0xA36D02F0u || (!guid && (type & 0xCu))) kind = 1;
            else if (guid == 0xA36D02F2u || (!guid && (type & 0x10u))) kind = 2;
            else if (!guid && (type & 0x3u)) kind = 0;
            else {
                if (ofs + 4 <= size && (type & 0x3u)) MEM32(out + ofs) = map_axis(dev, 0);
                continue;
            }
            inst = ((type & 0xFFFF00u) == 0xFFFF00u) ? next[kind]++ : static_cast<int>((type >> 8) & 0xFFFFu);
        }
        if (ofs + 4 > size && kind != 1) continue;
        if (ofs >= size) continue;
        if (kind == 0) MEM32(out + ofs) = (inst < 4) ? static_cast<uint32_t>(read_pad_axis(c, dev, inst)) : map_axis(dev, 0);
        else if (kind == 1) *static_cast<uint8_t *>(GPTR(out + ofs)) = read_pad_button(c, inst) ? 0x80u : 0u;
        else MEM32(out + ofs) = (inst == 0) ? read_pad_pov(c) : 0xFFFFFFFFu;
    }
}

static bool scripted_key(SDL_Scancode sc) {
    const char *k = getenv("SH3_KEYS");
    double now = rt_elapsed_sec();
    while (k && *k) {
        char name[32] = "";
        double at = 0.0, hold = 0.2;
        int n = 0;
        if (sscanf(k, "%lf:%31[^,+]%n", &at, name, &n) < 2) break;
        k += n;
        if (*k == '+' && sscanf(k, "+%lf%n", &hold, &n) == 1) k += n;
        if (SDL_GetScancodeFromName(name) == sc && now >= at && now < at + hold) return true;
        if (*k == ',') k++;
    }
    return false;
}

bool dinput_key_down(int sdl_scancode) {
    bool overlay_capture = g_sh3_config.show_overlay && ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureKeyboard;
    if (overlay_capture) return false;
    SDL_Scancode sc = static_cast<SDL_Scancode>(sdl_scancode);
    if (getenv("SH3_KEYS") != nullptr) {
        return scripted_key(sc);
    }
    if (!rt_window_focused()) return false;
    int n = 0;
    const bool *keys = SDL_GetKeyboardState(&n);
    return (sdl_scancode >= 0 && sdl_scancode < n) ? keys[sdl_scancode] : false;
}

SH3_METHOD(di_dev_AddRef, 1) { return 1; }
SH3_METHOD(di_dev_Release, 1) { return 0; }
SH3_METHOD(di_dev_GetCapabilities, 2) {
    uint32_t c = ARG(1), kind = DEV_KIND(THIS);
    MEM32(c + 4) = 1u | (kind == DEV_PAD ? 0x100u : 0u);
    MEM32(c + 8) = (kind == DEV_PAD) ? 0x10215u : 0x13u;
    MEM32(c + 12) = (kind == DEV_PAD) ? 4u : 0u;
    MEM32(c + 16) = (kind == DEV_PAD) ? 12u : 256u;
    MEM32(c + 20) = (kind == DEV_PAD) ? 1u : 0u;
    return 0;
}
SH3_METHOD(di_dev_EnumObjects, 4) {
    if (DEV_KIND(THIS) != DEV_PAD) return 0;
    uint32_t want = ARG(3) & 0xFFu;
    uint32_t inst = galloc(316);
    for (const auto &o : kPadObjs) {
        if (want && !(o.type & want & 0x1Fu)) continue;
        pad_obj_fill(inst, o);
        uint32_t a[2] = {inst, ARG(2)};
        if (!guest_call(ARG(1), 2, a, 1)) break;
    }
    gfree(inst);
    return 0;
}
SH3_METHOD(di_dev_GetObjectInfo, 4) {
    uint32_t obj = ARG(2), how = ARG(3);
    if (DEV_KIND(THIS) == DEV_KEYBOARD) {
        if (how != 1 || obj > 255) return 0x80070002u;
        PadObj ko{0x55728220u, obj, 0x0Cu | (obj << 8), ""};
        pad_obj_fill(ARG(1), ko);
        return 0;
    }
    if (DEV_KIND(THIS) == DEV_PAD) {
        for (const auto &o : kPadObjs) {
            bool match = (how == 1) ? (o.ofs == obj)
                                    : (how == 2 && ((o.type ^ obj) & 0xFFFF00u) == 0 && (o.type & obj & 0x1Fu));
            if (match) {
                pad_obj_fill(ARG(1), o);
                return 0;
            }
        }
    }
    return 0x80070002u;
}
SH3_METHOD(di_dev_GetProperty, 3) {
    uint32_t p = ARG(2);
    switch (ARG(1)) {
    case 4: MEM32(p + 16) = DEV_MIN(THIS); MEM32(p + 20) = DEV_MAX(THIS); return 0;
    case 5: MEM32(p + 16) = 0; return 0;
    case 6: MEM32(p + 16) = 10000; return 0;
    case 2: MEM32(p + 16) = 0; return 0;
    case 1: MEM32(p + 16) = 0; return 0;
    }
    return 0x80004001u;
}
SH3_METHOD(di_dev_SetProperty, 3) {
    if (ARG(1) == 4) {
        DEV_MIN(THIS) = MEM32(ARG(2) + 16);
        DEV_MAX(THIS) = MEM32(ARG(2) + 20);
    }
    return 0;
}
SH3_METHOD(di_dev_Acquire, 1) { return 0; }
SH3_METHOD(di_dev_Unacquire, 1) { return 0; }
SH3_METHOD(di_dev_SetDataFormat, 2) {
    DEV_SIZE(THIS) = MEM32(ARG(1) + 12);
    DEV_FORMAT(THIS) = ARG(1);
    return 0;
}
SH3_METHOD(di_dev_SetEventNotification, 2) { return 0; }
SH3_METHOD(di_dev_SetCooperativeLevel, 3) { return 0; }
SH3_METHOD(di_dev_GetDeviceInfo, 2) { fill_device_instance(ARG(1), static_cast<int>(DEV_KIND(THIS))); return 0; }
SH3_METHOD(di_dev_Poll, 1) { return 0; }
SH3_METHOD(di_dev_GetDeviceData, 5) { MEM32(ARG(3)) = 0; return 0; }
SH3_METHOD(di_dev_CreateEffect, 5) {
    static uint32_t vt = 0;
    if (DEV_KIND(THIS) != DEV_PAD) return 0x80004001u;
    if (!vt) vt = com_vtable(kEffVt, static_cast<int>(sizeof(kEffVt) / sizeof(kEffVt[0])));
    uint32_t e = com_new(vt, 32);
    EFF_GUID(e) = ARG(1) ? MEM32(ARG(1)) : 0x13541C20u;
    EFF_MAG(e) = 10000;
    EFF_DUR(e) = 0xFFFFFFFFu;
    eff_read(e, ARG(2), 0xFFFFFFFFu & ~0x20000000u);
    MEM32(ARG(3)) = e;
    return 0;
}
SH3_METHOD(di_dev_EnumEffects, 4) {
    static const struct { uint32_t guid, type; const char *name; } fx[] = {
        {0x13541C20u, 1, "Constant Force"}, {0x13541C21u, 2, "Ramp Force"},
        {0x13541C22u, 3, "Square"}, {0x13541C23u, 3, "Sine"}, {0x13541C24u, 3, "Triangle"},
    };
    if (DEV_KIND(THIS) != DEV_PAD || !get_pad()) return 0;
    uint32_t want = ARG(3) & 0xFFu, info = galloc(296);
    for (const auto &f : fx) {
        if (want && want != f.type) continue;
        memset(GPTR(info), 0, 296);
        MEM32(info) = 296;
        MEM32(info + 4) = f.guid;
        *static_cast<uint16_t *>(GPTR(info + 8)) = 0x8E33u;
        *static_cast<uint16_t *>(GPTR(info + 10)) = 0x11D0u;
        memcpy(GPTR(info + 12), "\x9A\xD0\x00\xA0\xC9\xA0\x6E\x35", 8);
        MEM32(info + 20) = f.type;
        MEM32(info + 24) = 0x205u;
        MEM32(info + 28) = 0x205u;
        snprintf(static_cast<char *>(GPTR(info + 32)), 260, "%s", f.name);
        uint32_t a[2] = {info, ARG(2)};
        if (!guest_call(ARG(1), 2, a, 1)) break;
    }
    gfree(info);
    return 0;
}
SH3_METHOD(di_dev_EnumCreatedEffectObjects, 4) { return 0; }
SH3_METHOD(di_dev_SendForceFeedbackCommand, 2) {
    if (ARG(1) == 0x01u || ARG(1) == 0x10u) g_ff_muted = false;
    else if (ARG(1) == 0x02u || ARG(1) == 0x20u) { do_rumble(0, 0); g_ff_muted = (ARG(1) == 0x20u); }
    return 0;
}
SH3_METHOD(di_dev_GetForceFeedbackState, 2) { MEM32(ARG(1)) = g_ff_muted ? 0x20u : 0x10u; return 0; }
SH3_METHOD(di_dev_Escape, 2) { return 0x80004001u; }

SH3_METHOD(di_dev_GetDeviceState, 3) {
    uint32_t kind = DEV_KIND(THIS), size = ARG(1), out = ARG(2);
    rt_pump_events();
    if (kind == DEV_KEYBOARD) {
        int n = 0;
        const bool *keys = SDL_GetKeyboardState(&n);
        memset(GPTR(out), 0, size);
        bool scripted = getenv("SH3_KEYS") != nullptr;
        bool overlay_capture = g_sh3_config.show_overlay && ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureKeyboard;
        bool modern_ui_kb = modern_options_active() || modern_title_active() || modern_saveload_active() || classic_definitive_options_active();
        bool modern_keys = modern_keys_active();
        bool modern_cam = modern_camera_active();
        bool want_2d = modern_want_2d_movement();
        bool aiming = modern_is_aiming();
        if (!overlay_capture && !modern_ui_kb) {
            const uint8_t k_fwd   = g_sh3_config.key_forward;
            const uint8_t k_back  = g_sh3_config.key_backward;
            const uint8_t k_left  = g_sh3_config.key_left;
            const uint8_t k_right = g_sh3_config.key_right;
            const uint8_t k_act   = g_sh3_config.key_interact;
            const uint8_t k_aim   = g_sh3_config.key_aim;
            const uint8_t k_fire  = g_sh3_config.key_fire;
            const uint8_t k_light = g_sh3_config.key_flashlight;
            const uint8_t k_inv   = g_sh3_config.key_inventory;
            const uint8_t k_rel   = g_sh3_config.key_reload;
            const uint8_t k_run   = g_sh3_config.key_run;
            const uint8_t k_map   = g_sh3_config.key_map;
            const uint8_t k_look  = g_sh3_config.key_free_look;
            const uint8_t k_qs    = g_sh3_config.key_quicksave;
            const uint8_t k_ql    = g_sh3_config.key_quickload;

            bool in_gameplay_kb = modern_in_active_gameplay();
            auto is_bound_kb = [&](uint8_t dik) -> bool {
                return dik == k_fwd || dik == k_back || dik == k_left || dik == k_right ||
                       dik == k_act || dik == k_aim || dik == k_fire || dik == k_light ||
                       dik == k_inv || dik == k_rel || dik == k_run || dik == k_map ||
                       dik == k_look || dik == k_qs || dik == k_ql;
            };

            for (int i = 0; i < n; i++) {
                uint8_t d = scancode_to_dik(static_cast<SDL_Scancode>(i));
                if (!d || d >= size) continue;
                bool pressed = scripted ? scripted_key(static_cast<SDL_Scancode>(i)) : keys[i];
                if (!pressed) continue;
                if (modern_keys) {
                    if (d == k_act) {
                        if (!aiming) {
                            if (0x39u < size) *static_cast<uint8_t *>(GPTR(out + 0x39u)) = 0x80u;
                            if (!modern_cam && 0x1Cu < size) *static_cast<uint8_t *>(GPTR(out + 0x1Cu)) = 0x80u;
                        }
                        continue;
                    }
                    if (d == k_light) {
                        if (0x26u < size) *static_cast<uint8_t *>(GPTR(out + 0x26u)) = 0x80u;
                        continue;
                    }
                    if (d == k_inv) {
                        if (0x17u < size) *static_cast<uint8_t *>(GPTR(out + 0x17u)) = 0x80u;
                        continue;
                    }
                    if (d == k_run) {
                        if (0x2Au < size) *static_cast<uint8_t *>(GPTR(out + 0x2Au)) = 0x80u;
                        continue;
                    }
                    if (d == k_map) {
                        if (0x32u < size) *static_cast<uint8_t *>(GPTR(out + 0x32u)) = 0x80u;
                        continue;
                    }
                    if (d == k_qs) {
                        if (0x3Fu < size) *static_cast<uint8_t *>(GPTR(out + 0x3Fu)) = 0x80u;
                        continue;
                    }
                    if (d == k_ql) {
                        if (0x43u < size) *static_cast<uint8_t *>(GPTR(out + 0x43u)) = 0x80u;
                        continue;
                    }
                    if (d == k_rel) continue;
                    if (d == k_look || (k_look == 0x38u && d == 0xB8u)) {
                        if (!modern_cam && 0x0Fu < size) *static_cast<uint8_t *>(GPTR(out + 0x0Fu)) = 0x80u;
                        continue;
                    }
                    if (d == k_aim) {
                        if (!modern_cam && 0x30u < size) *static_cast<uint8_t *>(GPTR(out + 0x30u)) = 0x80u;
                        continue;
                    }
                    if (d == k_fire) {
                        if (!modern_cam && 0x39u < size) *static_cast<uint8_t *>(GPTR(out + 0x39u)) = 0x80u;
                        continue;
                    }
                    if (d == k_fwd) {
                        if (0x11u < size) *static_cast<uint8_t *>(GPTR(out + 0x11u)) = 0x80u;
                        if (!modern_cam && 0xC8u < size) *static_cast<uint8_t *>(GPTR(out + 0xC8u)) = 0x80u;
                        continue;
                    }
                    if (d == k_back) {
                        if (0x1Fu < size) *static_cast<uint8_t *>(GPTR(out + 0x1Fu)) = 0x80u;
                        if (!modern_cam && 0xD0u < size) *static_cast<uint8_t *>(GPTR(out + 0xD0u)) = 0x80u;
                        continue;
                    }
                    if (d == k_left) {
                        if (want_2d) {
                            if (0x10u < size) *static_cast<uint8_t *>(GPTR(out + 0x10u)) = 0x80u;
                        } else if (modern_cam) {
                            if (0x1Eu < size) *static_cast<uint8_t *>(GPTR(out + 0x1Eu)) = 0x80u;
                        } else {
                            if (0xCBu < size) *static_cast<uint8_t *>(GPTR(out + 0xCBu)) = 0x80u;
                            if (0x10u < size) *static_cast<uint8_t *>(GPTR(out + 0x10u)) = 0x80u;
                        }
                        continue;
                    }
                    if (d == k_right) {
                        if (want_2d) {
                            if (0x12u < size) *static_cast<uint8_t *>(GPTR(out + 0x12u)) = 0x80u;
                        } else if (modern_cam) {
                            if (0x20u < size) *static_cast<uint8_t *>(GPTR(out + 0x20u)) = 0x80u;
                        } else {
                            if (0xCDu < size) *static_cast<uint8_t *>(GPTR(out + 0xCDu)) = 0x80u;
                            if (0x12u < size) *static_cast<uint8_t *>(GPTR(out + 0x12u)) = 0x80u;
                        }
                        continue;
                    }
                    if (!modern_cam && in_gameplay_kb) {
                        if (d == 0xC8u && 0x11u < size) *static_cast<uint8_t *>(GPTR(out + 0x11u)) = 0x80u;
                        if (d == 0xD0u && 0x1Fu < size) *static_cast<uint8_t *>(GPTR(out + 0x1Fu)) = 0x80u;
                        if (d == 0xCBu && 0x10u < size) *static_cast<uint8_t *>(GPTR(out + 0x10u)) = 0x80u;
                        if (d == 0xCDu && 0x12u < size) *static_cast<uint8_t *>(GPTR(out + 0x12u)) = 0x80u;
                        if (d == 0x10u && !is_bound_kb(0x10u)) {
                            if (0x1Eu < size) *static_cast<uint8_t *>(GPTR(out + 0x1Eu)) = 0x80u;
                            continue;
                        }
                        if (d == 0x2Eu && !is_bound_kb(0x2Eu)) {
                            if (0x20u < size) *static_cast<uint8_t *>(GPTR(out + 0x20u)) = 0x80u;
                            continue;
                        }
                    }
                    if (!modern_cam && d == 0x39u && !is_bound_kb(0x39u)) {
                        if (0x39u < size) *static_cast<uint8_t *>(GPTR(out + 0x39u)) = 0x80u;
                        continue;
                    }
                    if (d == 0x10u || d == 0x30u || d == 0x39u || d == 0x26u || d == 0x17u ||
                        d == 0x0Fu || d == 0x12u || d == 0x21u || d == 0x11u || d == 0x1Fu ||
                        d == 0x1Eu || d == 0x20u || d == 0x2Au || d == 0x32u || d == 0x3Fu || d == 0x43u) {
                        continue;
                    }
                    if (modern_cam && (d == 0x38u || d == 0xB8u)) continue;
                }
                *static_cast<uint8_t *>(GPTR(out + d)) = 0x80u;
            }
            auto inject_dik = [&](uint8_t target) {
                if (target < size) *static_cast<uint8_t *>(GPTR(out + target)) = 0x80u;
            };
            if (modern_keys) {
                auto mouse_bound_down = [&](uint8_t code) -> bool {
                    return (code >= kBindMouseLMB && code <= kBindMouseX2) && modern_kb_mouse_bind_down(code);
                };
                if (mouse_bound_down(k_act)) {
                    if (!aiming) inject_dik(0x39u);
                }
                if (!modern_cam && in_gameplay_kb && mouse_bound_down(k_aim))  inject_dik(0x30u);
                if (!modern_cam && in_gameplay_kb && mouse_bound_down(k_fire)) inject_dik(0x39u);
                if (mouse_bound_down(k_light)) inject_dik(0x26u);
                if (mouse_bound_down(k_inv))   inject_dik(0x17u);
                if (mouse_bound_down(k_run))   inject_dik(0x2Au);
                if (mouse_bound_down(k_map))   inject_dik(0x32u);
                if (mouse_bound_down(k_qs))    inject_dik(0x3Fu);
                if (mouse_bound_down(k_ql))    inject_dik(0x43u);
                if (!modern_cam && mouse_bound_down(k_look)) inject_dik(0x0Fu);
            }
            if (!modern_pause_menu_active() && !classic_definitive_options_active()) {
                bool in_gameplay = modern_in_active_gameplay();
                bool sub_active = modern_subtitle_active();
                bool choice_active = modern_choice_prompt_active();
                auto pad_btn_is_bound = [&](uint8_t btn) -> bool {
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
                };
                if (choice_active) {
                } else if (modern_cam) {
                    if (!aiming && !sub_active && dinput_pad_bind_down(g_sh3_config.pad_interact)) inject_dik(0x39u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_flashlight))          inject_dik(0x26u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_inventory))           inject_dik(0x17u);
                    if (modern_pad_sprint_active())                                 inject_dik(0x2Au);
                    if (dinput_pad_bind_down(g_sh3_config.pad_map))                 inject_dik(0x32u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_pause))               inject_dik(0x01u);
                    if (!sub_active && dinput_pad_bind_down(g_sh3_config.pad_cancel)) inject_dik(0x0Eu);
                    if (aiming) {
                        float lx = 0.0f, ly = 0.0f;
                        dinput_get_left_stick(&lx, &ly);
                        float ax = fabsf(lx), ay = fabsf(ly);
                        if (ax > 0.22f && ax > ay) {
                            if (lx < 0.0f) inject_dik(0x1Eu);
                            else           inject_dik(0x20u);
                        } else if (ay > 0.22f) {
                            if (ly < 0.0f) inject_dik(0x11u);
                            else           inject_dik(0x1Fu);
                        }
                    }
                } else if (in_gameplay) {
                    bool orig_aiming = dinput_pad_bind_down(g_sh3_config.pad_aim);
                    if (!pad_btn_is_bound(PAD_DPAD_UP)    && dinput_pad_bind_down(PAD_DPAD_UP))    inject_dik(0x11u);
                    if (!pad_btn_is_bound(PAD_DPAD_DOWN)  && dinput_pad_bind_down(PAD_DPAD_DOWN))  inject_dik(0x1Fu);
                    if (!pad_btn_is_bound(PAD_DPAD_LEFT)  && dinput_pad_bind_down(PAD_DPAD_LEFT))  inject_dik(0x10u);
                    if (!pad_btn_is_bound(PAD_DPAD_RIGHT) && dinput_pad_bind_down(PAD_DPAD_RIGHT)) inject_dik(0x12u);
                    if (orig_aiming)                                       inject_dik(0x30u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_fire) ||
                        (!sub_active && dinput_pad_bind_down(g_sh3_config.pad_interact))) inject_dik(0x39u);
                    if (modern_pad_sprint_active())                        inject_dik(0x2Au);
                    if (dinput_pad_bind_down(g_sh3_config.pad_flashlight)) inject_dik(0x26u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_inventory))  inject_dik(0x17u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_map))        inject_dik(0x32u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_pause))      inject_dik(0x01u);
                    if (dinput_pad_bind_down(g_sh3_config.pad_free_look) ||
                        (!pad_btn_is_bound(PAD_LB) && dinput_pad_bind_down(PAD_LB))) inject_dik(0x0Fu);
                    if (!sub_active && dinput_pad_bind_down(g_sh3_config.pad_cancel)) inject_dik(0x0Eu);
                } else {
                    uint32_t pm = dinput_pad_menu_mask();
                    if (pm & 1u) { inject_dik(0xC8u); inject_dik(0x11u); }
                    if (pm & 2u) { inject_dik(0xD0u); inject_dik(0x1Fu); }
                    if (pm & 4u) { inject_dik(0xCBu); inject_dik(0x10u); }
                    if (pm & 8u) { inject_dik(0xCDu); inject_dik(0x12u); }
                    if (!sub_active && (pm & 16u)) { inject_dik(0x1Cu); inject_dik(0x39u); }
                    if (!sub_active && dinput_pad_bind_down(PAD_EAST)) {
                        inject_dik(0x01u);
                        inject_dik(0x0Eu);
                    }
                    if (modern_inventory_active()) {
                        if (dinput_pad_bind_down(g_sh3_config.pad_inventory)) inject_dik(0x17u);
                    } else {
                        if (dinput_pad_bind_down(g_sh3_config.pad_map)) inject_dik(0x32u);
                        if (dinput_pad_bind_down(PAD_START)) {
                            if (MEM32(0x00BCC660u) == 5u) inject_dik(0x01u);
                            else inject_dik(0x1Cu);
                        }
                    }
                }
            }
        }
    } else if (kind == DEV_PAD) {
        fill_pad_state(THIS, out, size, true);
    } else if (kind == DEV_MOUSE) {
        memset(GPTR(out), 0, size);
        bool overlay_capture = g_sh3_config.show_overlay && ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse;
        bool modern_ui_mouse = modern_inventory_active() || modern_pause_menu_active() || modern_options_active() || modern_title_active() || modern_saveload_active() || modern_choice_prompt_active() || classic_definitive_options_active();
        bool modern_cam = modern_camera_active();
        bool suppress_rmb = modern_cam || (modern_in_active_gameplay() && g_sh3_config.key_aim == kBindMouseRMB);
        int ui_btn_mask = 0;
        if (!overlay_capture && !modern_ui_mouse && size >= 16u) {
            if (rt_ui_mouse_test_active(&ui_btn_mask)) {
                if (ui_btn_mask & 1) MEM8(out + 12u) = 0x80u;
                if (!suppress_rmb && (ui_btn_mask & 2)) MEM8(out + 13u) = 0x80u;
                if (ui_btn_mask & 4) MEM8(out + 14u) = 0x80u;
            } else if (!getenv("SH3_HEADLESS") && rt_window_focused()) {
                SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
                if (mb & SDL_BUTTON_LMASK) MEM8(out + 12u) = 0x80u;
                if (!suppress_rmb && (mb & SDL_BUTTON_RMASK)) MEM8(out + 13u) = 0x80u;
                if (mb & SDL_BUTTON_MMASK) MEM8(out + 14u) = 0x80u;
            }
        }
    } else {
        memset(GPTR(out), 0, size);
    }
    return 0;
}

static const ComEntry kDiDevVt[] = {
    {"IDirectInputDevice8::QueryInterface", nullptr}, {"IDirectInputDevice8::AddRef", di_dev_AddRef},
    {"IDirectInputDevice8::Release", di_dev_Release}, {"IDirectInputDevice8::GetCapabilities", di_dev_GetCapabilities},
    {"IDirectInputDevice8::EnumObjects", di_dev_EnumObjects}, {"IDirectInputDevice8::GetProperty", di_dev_GetProperty},
    {"IDirectInputDevice8::SetProperty", di_dev_SetProperty}, {"IDirectInputDevice8::Acquire", di_dev_Acquire},
    {"IDirectInputDevice8::Unacquire", di_dev_Unacquire}, {"IDirectInputDevice8::GetDeviceState", di_dev_GetDeviceState},
    {"IDirectInputDevice8::GetDeviceData", di_dev_GetDeviceData}, {"IDirectInputDevice8::SetDataFormat", di_dev_SetDataFormat},
    {"IDirectInputDevice8::SetEventNotification", di_dev_SetEventNotification},
    {"IDirectInputDevice8::SetCooperativeLevel", di_dev_SetCooperativeLevel},
    {"IDirectInputDevice8::GetObjectInfo", di_dev_GetObjectInfo}, {"IDirectInputDevice8::GetDeviceInfo", di_dev_GetDeviceInfo},
    {"IDirectInputDevice8::RunControlPanel", nullptr}, {"IDirectInputDevice8::Initialize", nullptr},
    {"IDirectInputDevice8::CreateEffect", di_dev_CreateEffect}, {"IDirectInputDevice8::EnumEffects", di_dev_EnumEffects},
    {"IDirectInputDevice8::GetEffectInfo", nullptr}, {"IDirectInputDevice8::GetForceFeedbackState", di_dev_GetForceFeedbackState},
    {"IDirectInputDevice8::SendForceFeedbackCommand", di_dev_SendForceFeedbackCommand},
    {"IDirectInputDevice8::EnumCreatedEffectObjects", di_dev_EnumCreatedEffectObjects},
    {"IDirectInputDevice8::Escape", di_dev_Escape}, {"IDirectInputDevice8::Poll", di_dev_Poll},
    {"IDirectInputDevice8::SendDeviceData", nullptr}, {"IDirectInputDevice8::EnumEffectsInFile", nullptr},
    {"IDirectInputDevice8::WriteEffectToFile", nullptr}, {"IDirectInputDevice8::BuildActionMap", nullptr},
    {"IDirectInputDevice8::SetActionMap", nullptr}, {"IDirectInputDevice8::GetImageInfo", nullptr},
};

static uint32_t g_di_dev_vt = 0;

SH3_METHOD(di_AddRef, 1) { return 1; }
SH3_METHOD(di_Release, 1) { return 0; }
SH3_METHOD(di_CreateDevice, 4) {
    uint32_t data1 = MEM32(ARG(1));
    int kind = (data1 == 0x6F1D2B61u) ? DEV_KEYBOARD : (data1 == 0x6F1D2B60u ? DEV_MOUSE : DEV_PAD);
    if (!g_di_dev_vt) g_di_dev_vt = com_vtable(kDiDevVt, static_cast<int>(sizeof(kDiDevVt) / sizeof(kDiDevVt[0])));
    uint32_t d = com_new(g_di_dev_vt, 32);
    DEV_KIND(d) = static_cast<uint32_t>(kind);
    DEV_MAX(d) = 65535;
    MEM32(ARG(2)) = d;
    return 0;
}
SH3_METHOD(di_EnumDevices, 5) {
    uint32_t type = ARG(1) & 0xFFu;
    if (type == 0 || type == 4 || type == 0x14 || type == 0x15) {
        uint32_t di = galloc(580);
        fill_device_instance(di, DEV_PAD);
        uint32_t a[2] = {di, ARG(3)};
        guest_call(ARG(2), 2, a, 1);
        gfree(di);
    }
    return 0;
}
SH3_METHOD(di_GetDeviceStatus, 2) { return 0; }

static const ComEntry kDiVt[] = {
    {"IDirectInput8::QueryInterface", nullptr}, {"IDirectInput8::AddRef", di_AddRef},
    {"IDirectInput8::Release", di_Release}, {"IDirectInput8::CreateDevice", di_CreateDevice},
    {"IDirectInput8::EnumDevices", di_EnumDevices}, {"IDirectInput8::GetDeviceStatus", di_GetDeviceStatus},
    {"IDirectInput8::RunControlPanel", nullptr}, {"IDirectInput8::Initialize", nullptr},
    {"IDirectInput8::FindDevice", nullptr}, {"IDirectInput8::EnumDevicesBySemantics", nullptr},
    {"IDirectInput8::ConfigureDevices", nullptr},
};

SH3_WINAPI(di_DirectInput8Create, "DirectInput8Create", 5) {
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    SDL_AddGamepadMappingsFromFile("gamecontrollerdb.txt");
    SDL_PumpEvents();
    SDL_UpdateGamepads();
    MEM32(ARG(3)) = com_new(com_vtable(kDiVt, static_cast<int>(sizeof(kDiVt) / sizeof(kDiVt[0]))), 8);
    return 0;
}
