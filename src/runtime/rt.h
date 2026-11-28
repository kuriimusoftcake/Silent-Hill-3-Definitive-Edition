#pragma once

#include <windows.h>
#ifdef GPTR
#undef GPTR
#endif
#ifdef THIS
#undef THIS
#endif

#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "recomp_types.h"

#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx {
    int8_t b[8];
    uint8_t ub[8];
    int16_t w[4];
    uint16_t uw[4];
    int32_t d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#endif

extern RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;

typedef void (*recomp_func_t)(void);
int recomp_dispatch_init(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
void xbe_entry_point(void);
}

#define GPTR(va) ((va) ? reinterpret_cast<void *>(XBOX_PTR(va)) : nullptr)
static inline uint32_t GVA(const void *p) {
    return p ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p) - static_cast<uintptr_t>(g_xbox_mem_offset)) : 0u;
}
#define GSTR(va) ((va) ? reinterpret_cast<const char *>(XBOX_PTR(va)) : "")

#define ARG(n)  MEM32(g_esp + 4u + 4u * static_cast<uint32_t>(n))
#define ARGF(n) MEMF(g_esp + 4u + 4u * static_cast<uint32_t>(n))

static inline void rt_fpush(double v) {
    g_fp_top = (g_fp_top + 7) & 7;
    g_fp_stack[g_fp_top] = v;
}
static inline double rt_fpop(void) {
    double v = g_fp_stack[g_fp_top];
    g_fp_top = (g_fp_top + 1) & 7;
    return v;
}

void rt_register_bridge(const char *name, void (*fn)(void));
recomp_func_t rt_find_bridge(const char *name);

struct Sh3BridgeAutoReg {
    Sh3BridgeAutoReg(const char *name, void (*fn)(void)) {
        rt_register_bridge(name, fn);
    }
};

#define SH3_WINAPI(cname, ename, nargs)                                                     \
    static uint32_t cname##_impl(void);                                                     \
    static void cname##_thunk(void) {                                                       \
        uint32_t _ret = cname##_impl();                                                     \
        g_eax = _ret;                                                                       \
        g_esp += 4u + 4u * static_cast<uint32_t>(nargs);                                    \
    }                                                                                       \
    static Sh3BridgeAutoReg cname##_autoreg(ename, cname##_thunk);                          \
    static uint32_t cname##_impl(void)

#define SH3_CDECL(cname, ename) SH3_WINAPI(cname, ename, 0)

#define SH3_METHOD(cname, nargs)                                                            \
    static uint32_t cname##_impl(void);                                                     \
    static void cname(void) {                                                               \
        uint32_t _ret = cname##_impl();                                                     \
        g_eax = _ret;                                                                       \
        g_esp += 4u + 4u * static_cast<uint32_t>(nargs);                                    \
    }                                                                                       \
    static uint32_t cname##_impl(void)

#define THIS ARG(0)

struct ComEntry {
    const char *name;
    void (*fn)(void);
};

uint32_t com_vtable(const ComEntry *entries, int count);
uint32_t com_new(uint32_t vtable, uint32_t size);

struct HostThread;
void *host_arena_reserve(void);
void host_arena_commit(uint32_t va, uint32_t len);
HostThread *host_thread_start(void (*fn)(void *), void *arg, size_t stack_bytes);
HostThread *host_thread_adopt(void);
HostThread *host_thread_self(void);
void host_thread_pause(HostThread *t);
void host_thread_resume(HostThread *t);
[[noreturn]] void host_thread_exit(void);
void host_use_single_core(int core);
void host_crash_handlers(void (*on_crash)(uintptr_t fault_addr, uint32_t exc_code, void *rip));
void host_backtrace(FILE *out);

void rt_log(const char *fmt, ...);
[[noreturn]] void rt_fatal(const char *fmt, ...);
void rt_dump_thread(FILE *out);
const char *rt_recent_logs(void);

extern int rt_frame;
extern int rt_trace;
extern char rt_game_dir[512];
extern uint32_t rt_res_w;
extern uint32_t rt_res_h;

uint32_t galloc(uint32_t size);
void gfree(uint32_t va);
uint32_t grealloc(uint32_t va, uint32_t size);
uint32_t gsize(uint32_t va);
uint32_t gstrdup(const char *s);
uint32_t rt_heap_used(void);

recomp_func_t rt_resolve(uint32_t va);
uint32_t guest_call(uint32_t va, int nargs, const uint32_t *args, int stdcall);
uint32_t rt_host_fn(const char *name, void (*fn)(void));

void rt_thread_init_main(uint32_t stack_size);
void rt_spawn(void (*fn)(void *), void *arg, uint32_t stack_size);
const char *rt_path(const char *guest, char *out, size_t n);
void rt_set_last_error(uint32_t e);
void rt_signal_event(uint32_t handle);

int rt_format(char *out, size_t n, const char *fmt, uint32_t args);

struct Sh3DisplayMode {
    uint32_t w;
    uint32_t h;
    uint32_t hz;
};
const Sh3DisplayMode *rt_get_display_modes(uint32_t *out_count);
void rt_query_desktop_res(uint32_t *out_w, uint32_t *out_h);
void rt_set_screen_mode(int mode, uint32_t w = 0, uint32_t h = 0);

struct SDL_Window;
extern SDL_Window *rt_window;
void rt_window_open(void);
void *rt_window_hwnd(void);
void rt_pump_events(void);
bool rt_window_resized(uint32_t *out_w, uint32_t *out_h);
bool rt_should_quit(void);

void rt_set_mouse_capture(bool capture);
bool rt_is_mouse_captured(void);
void rt_consume_mouse_delta(float *out_dx, float *out_dy);
bool rt_mouse_button_down(int button);
bool rt_window_focused(void);
void rt_show_toast(const char *msg);
bool rt_get_toast(char *out_buf, size_t out_size, float *out_alpha);
double rt_elapsed_sec(void);
void rt_notify_game_cursor_drawn(void);
void rt_update_cursor_visibility(void);
bool rt_ui_mouse_test_active(int *out_btn_mask);
bool rt_get_ui_mouse_norm(float *out_nx, float *out_ny, bool *out_lmb, bool *out_rmb);
int rt_get_active_prompt_style(void);
int rt_get_detected_input_device(void);
uint32_t rt_get_input_device_seq(void);

void dinput_rumble_stop(void);
void dinput_get_left_stick(float *out_x, float *out_y);
void dinput_get_right_stick(float *out_x, float *out_y);
uint32_t dinput_pad_menu_mask(void);
bool dinput_pad_bind_down(uint8_t pad_btn);
int dinput_pad_poll_any_pressed(void);
int dinput_get_connected_gamepad_prompt_style(void);
bool dinput_key_down(int sdl_scancode);
void dsound_set_world_audio_paused(bool paused);
void d3d12_init_bridges(void);
void d3d12_shutdown(void);
void dx_prepare_rt_resize(uint32_t *out_prev_rt, uint32_t *out_prev_ds, uint32_t *out_prev_flag);
void dx_finish_rt_resize(uint32_t prev_rt, uint32_t prev_ds, uint32_t prev_flag);
void game_init(void);
bool game_in_options_menu(void);

void sh3_link_kernel32(void);
void sh3_link_user32(void);
void sh3_link_dinput(void);
void sh3_link_dsound(void);
void sh3_link_d3d12(void);
