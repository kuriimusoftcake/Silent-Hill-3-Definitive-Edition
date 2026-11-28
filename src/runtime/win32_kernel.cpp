#include "rt.h"

#include <windows.h>
#include <timeapi.h>
#include <io.h>
#include <direct.h>
#include <sys/stat.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>

void sh3_link_kernel32(void) {}

static constexpr uint32_t GUEST_INVALID_HANDLE = 0xFFFFFFFFu;
static constexpr uint32_t GUEST_ERROR_FILE_NOT_FOUND = 2u;
static constexpr uint32_t GUEST_ERROR_NO_MORE_FILES = 18u;
static constexpr uint32_t GUEST_WAIT_TIMEOUT = 0x102u;

static thread_local uint32_t g_last_error = 0;
void rt_set_last_error(uint32_t e) { g_last_error = e; }

const char *rt_path(const char *guest, char *out, size_t n) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", guest ? guest : "");
    for (char *c = tmp; *c; c++) {
        if (*c == '/') *c = '\\';
    }
    const char *p = tmp;
    char cd_buf[512];
    if ((p[0] == 'd' || p[0] == 'D') && p[1] == ':' && _strnicmp(p + 2, "\\movie\\", 7) == 0) {
        snprintf(cd_buf, sizeof(cd_buf), "data%s", p + 2);
        p = cd_buf;
    }
    if (p[0] && p[1] == ':') p += 2;
    if (_strnicmp(p, "\\SH3\\", 5) == 0) p += 5;
    while (*p == '\\') p++;
    if (p[0] == '.' && p[1] == '\\') p += 2;
    snprintf(out, n, "%s", *p ? p : ".");
    return out;
}

enum HandleType {
    H_NONE = 0,
    H_FILE,
    H_EVENT,
    H_MUTEX,
    H_THREAD,
    H_FIND,
    H_MAPPING,
    H_SEM,
};

struct KernelObj {
    HandleType type = H_NONE;
    FILE *f = nullptr;
    int signaled = 0;
    int manual = 0;
    int count = 0;
    int max_count = 0;
    int waiters = 0;
    int pulsed = 0;
    uint32_t pulse_gen = 0;
    HostThread *owner = nullptr;
    HostThread *thread = nullptr;
    uint32_t exit_code = 0;
    uint32_t tid = 0;
    uint32_t suspended = 0;
    int started = 0;
    HANDLE find_handle = INVALID_HANDLE_VALUE;
    WIN32_FIND_DATAA first_find{};
    int has_first = 0;
    uint32_t map_file = 0;
};

static std::mutex g_obj_mx;
static std::condition_variable g_obj_cv;
static KernelObj *g_objs[4096] = {};
static thread_local uint32_t g_self_thread_handle = 0;

static uint32_t new_handle(HandleType type) {
    std::lock_guard<std::mutex> lock(g_obj_mx);
    for (int i = 1; i < 4096; i++) {
        if (!g_objs[i]) {
            g_objs[i] = new KernelObj();
            g_objs[i]->type = type;
            return 0x1000u + static_cast<uint32_t>(i) * 4u;
        }
    }
    rt_fatal("out of guest kernel handles");
}

static KernelObj *get_obj(uint32_t h) {
    if (h == 0xFFFFFFFEu) h = g_self_thread_handle;
    if (h < 0x1000u) return nullptr;
    uint32_t i = (h - 0x1000u) / 4u;
    return i < 4096u ? g_objs[i] : nullptr;
}

static int close_handle(uint32_t h) {
    KernelObj *o = get_obj(h);
    if (!o) return 0;
    if (o->f) {
        fclose(o->f);
        o->f = nullptr;
    }
    if (o->find_handle != INVALID_HANDLE_VALUE) {
        FindClose(o->find_handle);
        o->find_handle = INVALID_HANDLE_VALUE;
    }
    if (o->type != H_THREAD) {
        std::lock_guard<std::mutex> lock(g_obj_mx);
        g_objs[(h - 0x1000u) / 4u] = nullptr;
        delete o;
    }
    return 1;
}

SH3_WINAPI(k32_CloseHandle, "CloseHandle", 1) { return static_cast<uint32_t>(close_handle(ARG(0))); }

static bool is_ready_locked(KernelObj *o) {
    if (o->type == H_MUTEX) return o->count == 0 || o->owner == host_thread_self();
    if (o->type == H_SEM) return o->count > 0;
    return o->signaled != 0;
}

static void acquire_locked(KernelObj *o) {
    if (o->type == H_MUTEX) {
        o->owner = host_thread_self();
        o->count++;
    } else if (o->type == H_EVENT && !o->manual) {
        o->signaled = 0;
    } else if (o->type == H_SEM) {
        o->count--;
    }
}

static uint32_t wait_one(uint32_t h, uint32_t ms) {
    KernelObj *o = get_obj(h);
    if (!o) return 0xFFFFFFFFu;
    std::unique_lock<std::mutex> lock(g_obj_mx);
    uint32_t pulse = o->pulse_gen;
    o->waiters++;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!is_ready_locked(o) && !(o->pulse_gen != pulse && o->pulsed > 0)) {
        if (ms == 0) {
            o->waiters--;
            return GUEST_WAIT_TIMEOUT;
        }
        if (ms == 0xFFFFFFFFu) {
            g_obj_cv.wait(lock);
        } else {
            if (g_obj_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
                if (!is_ready_locked(o) && !(o->pulse_gen != pulse && o->pulsed > 0)) {
                    o->waiters--;
                    return GUEST_WAIT_TIMEOUT;
                }
            }
        }
    }
    if (is_ready_locked(o)) acquire_locked(o);
    else o->pulsed--;
    o->waiters--;
    return 0;
}

static void signal_obj(KernelObj *o, int state) {
    std::lock_guard<std::mutex> lock(g_obj_mx);
    o->signaled = state;
    g_obj_cv.notify_all();
}

void rt_signal_event(uint32_t h) {
    KernelObj *o = get_obj(h);
    if (o) signal_obj(o, 1);
}

SH3_WINAPI(k32_WaitForSingleObject, "WaitForSingleObject", 2) { return wait_one(ARG(0), ARG(1)); }

SH3_WINAPI(k32_WaitForMultipleObjects, "WaitForMultipleObjects", 4) {
    uint32_t n = ARG(0), hs = ARG(1), wait_all = ARG(2), ms = ARG(3);
    std::unique_lock<std::mutex> lock(g_obj_mx);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        uint32_t hit = 0xFFFFFFFFu, n_ready = 0;
        for (uint32_t i = 0; i < n; i++) {
            KernelObj *o = get_obj(MEM32(hs + 4u * i));
            if (o && is_ready_locked(o)) {
                n_ready++;
                if (hit == 0xFFFFFFFFu) hit = i;
            }
        }
        if (wait_all ? (n_ready == n) : (hit != 0xFFFFFFFFu)) {
            uint32_t lo = wait_all ? 0u : hit;
            uint32_t hi = wait_all ? n : (hit + 1u);
            for (uint32_t i = lo; i < hi; i++) {
                KernelObj *o = get_obj(MEM32(hs + 4u * i));
                if (o) acquire_locked(o);
            }
            return wait_all ? 0u : hit;
        }
        if (ms == 0) return GUEST_WAIT_TIMEOUT;
        if (ms == 0xFFFFFFFFu) {
            g_obj_cv.wait(lock);
        } else if (g_obj_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
            return GUEST_WAIT_TIMEOUT;
        }
    }
}

SH3_WINAPI(k32_CreateSemaphoreA, "CreateSemaphoreA", 4) {
    uint32_t h = new_handle(H_SEM);
    KernelObj *o = get_obj(h);
    o->count = static_cast<int>(ARG(1));
    o->max_count = static_cast<int>(ARG(2));
    return h;
}

SH3_WINAPI(k32_ReleaseSemaphore, "ReleaseSemaphore", 3) {
    KernelObj *o = get_obj(ARG(0));
    if (!o) return 0;
    std::lock_guard<std::mutex> lock(g_obj_mx);
    if (ARG(2)) MEM32(ARG(2)) = static_cast<uint32_t>(o->count);
    int ok = (o->count + static_cast<int>(ARG(1)) <= o->max_count) ? 1 : 0;
    if (ok) o->count += static_cast<int>(ARG(1));
    g_obj_cv.notify_all();
    return static_cast<uint32_t>(ok);
}

SH3_WINAPI(k32_CreateEventA, "CreateEventA", 4) {
    uint32_t h = new_handle(H_EVENT);
    KernelObj *o = get_obj(h);
    o->manual = static_cast<int>(ARG(1));
    o->signaled = static_cast<int>(ARG(2));
    return h;
}

SH3_WINAPI(k32_SetEvent, "SetEvent", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (o) signal_obj(o, 1);
    return o ? 1u : 0u;
}

SH3_WINAPI(k32_ResetEvent, "ResetEvent", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (o) signal_obj(o, 0);
    return o ? 1u : 0u;
}

SH3_WINAPI(k32_PulseEvent, "PulseEvent", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (!o) return 0;
    std::lock_guard<std::mutex> lock(g_obj_mx);
    if (o->waiters > 0) {
        o->pulse_gen++;
        o->pulsed = o->manual ? o->waiters : 1;
        g_obj_cv.notify_all();
    }
    o->signaled = 0;
    return 1;
}

SH3_WINAPI(k32_CreateMutexA, "CreateMutexA", 3) {
    uint32_t h = new_handle(H_MUTEX);
    if (ARG(1)) {
        KernelObj *o = get_obj(h);
        o->owner = host_thread_self();
        o->count = 1;
    }
    return h;
}

SH3_WINAPI(k32_ReleaseMutex, "ReleaseMutex", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (!o) return 0;
    std::lock_guard<std::mutex> lock(g_obj_mx);
    if (o->count <= 0) return 0;
    o->count--;
    if (o->count == 0) o->owner = nullptr;
    g_obj_cv.notify_all();
    return 1;
}

static CRITICAL_SECTION g_cs_pool[2048];
static uint32_t g_n_cs = 0;

static CRITICAL_SECTION *cs_get(uint32_t cs_va) {
    uint32_t idx = MEM32(cs_va);
    if (!idx) {
        std::lock_guard<std::mutex> lock(g_obj_mx);
        idx = MEM32(cs_va);
        if (!idx) {
            if (g_n_cs >= 2048u) rt_fatal("too many guest critical sections");
            InitializeCriticalSection(&g_cs_pool[g_n_cs]);
            idx = ++g_n_cs;
            MEM32(cs_va) = idx;
        }
    }
    return &g_cs_pool[idx - 1u];
}

SH3_WINAPI(k32_InitializeCriticalSection, "InitializeCriticalSection", 1) { MEM32(ARG(0)) = 0; cs_get(ARG(0)); return 0; }
SH3_WINAPI(k32_InitializeCriticalSectionAndSpinCount, "InitializeCriticalSectionAndSpinCount", 2) { MEM32(ARG(0)) = 0; cs_get(ARG(0)); return 1; }
SH3_WINAPI(k32_DeleteCriticalSection, "DeleteCriticalSection", 1) { return 0; }
SH3_WINAPI(k32_EnterCriticalSection, "EnterCriticalSection", 1) { EnterCriticalSection(cs_get(ARG(0))); return 0; }
SH3_WINAPI(k32_LeaveCriticalSection, "LeaveCriticalSection", 1) { LeaveCriticalSection(cs_get(ARG(0))); return 0; }

SH3_WINAPI(k32_InterlockedExchange, "InterlockedExchange", 2) {
    return static_cast<uint32_t>(_InterlockedExchange(static_cast<volatile long *>(GPTR(ARG(0))), static_cast<long>(ARG(1))));
}
SH3_WINAPI(k32_InterlockedIncrement, "InterlockedIncrement", 1) {
    return static_cast<uint32_t>(_InterlockedIncrement(static_cast<volatile long *>(GPTR(ARG(0)))));
}
SH3_WINAPI(k32_InterlockedDecrement, "InterlockedDecrement", 1) {
    return static_cast<uint32_t>(_InterlockedDecrement(static_cast<volatile long *>(GPTR(ARG(0)))));
}
SH3_WINAPI(k32_InterlockedExchangeAdd, "InterlockedExchangeAdd", 2) {
    return static_cast<uint32_t>(_InterlockedExchangeAdd(static_cast<volatile long *>(GPTR(ARG(0))), static_cast<long>(ARG(1))));
}
SH3_WINAPI(k32_InterlockedCompareExchange, "InterlockedCompareExchange", 3) {
    return static_cast<uint32_t>(_InterlockedCompareExchange(
        static_cast<volatile long *>(GPTR(ARG(0))), static_cast<long>(ARG(1)), static_cast<long>(ARG(2))));
}

static std::atomic<uint32_t> g_next_tid{0x100u};

static void setup_guest_thread(uint32_t stack_size, uint32_t tid) {
    uint32_t stack = galloc(stack_size);
    uint32_t tib = galloc(0x1000u);
    MEM32(tib + 0x00) = 0xFFFFFFFFu;
    MEM32(tib + 0x04) = stack + stack_size;
    MEM32(tib + 0x08) = stack;
    MEM32(tib + 0x18) = tib;
    MEM32(tib + 0x20) = 0x1234u;
    MEM32(tib + 0x24) = tid;
    g_fs_base = tib;
    g_esp = stack + stack_size - 64u;
    g_fp_top = 0;
    g_fp_control_word = 0x027Fu;
}

void rt_thread_init_main(uint32_t stack_size) {
    uint32_t tid = g_next_tid.fetch_add(1);
    setup_guest_thread(stack_size, tid);
    g_self_thread_handle = new_handle(H_THREAD);
    KernelObj *o = get_obj(g_self_thread_handle);
    o->tid = tid;
    o->thread = host_thread_self();
    o->started = 1;
}

struct SpawnCtx {
    void (*fn)(void *);
    void *arg;
    uint32_t stack_size;
    uint32_t handle;
};

static void spawn_trampoline(void *p) {
    SpawnCtx s = *static_cast<SpawnCtx *>(p);
    delete static_cast<SpawnCtx *>(p);
    KernelObj *o = get_obj(s.handle);
    g_self_thread_handle = s.handle;
    setup_guest_thread(s.stack_size, o->tid);
    {
        std::unique_lock<std::mutex> lock(g_obj_mx);
        while (o->suspended) {
            g_obj_cv.wait(lock);
        }
        o->thread = host_thread_self();
        o->started = 1;
    }
    s.fn(s.arg);
    signal_obj(o, 1);
}

static uint32_t spawn_thread(void (*fn)(void *), void *arg, uint32_t stack_size, int suspended) {
    uint32_t h = new_handle(H_THREAD);
    KernelObj *o = get_obj(h);
    o->tid = g_next_tid.fetch_add(1);
    o->suspended = static_cast<uint32_t>(suspended);
    o->exit_code = 0x103u;
    SpawnCtx *ctx = new SpawnCtx{fn, arg, stack_size ? stack_size : (1u << 20), h};
    host_thread_start(spawn_trampoline, ctx, 8ULL << 20);
    return h;
}

void rt_spawn(void (*fn)(void *), void *arg, uint32_t stack_size) {
    spawn_thread(fn, arg, stack_size, 0);
}

struct GuestThreadStart {
    uint32_t entry;
    uint32_t param;
};

static void guest_thread_entry(void *p) {
    GuestThreadStart g = *static_cast<GuestThreadStart *>(p);
    delete static_cast<GuestThreadStart *>(p);
    uint32_t code = guest_call(g.entry, 1, &g.param, 1);
    KernelObj *o = get_obj(g_self_thread_handle);
    if (o) o->exit_code = code;
}

SH3_WINAPI(k32_CreateThread, "CreateThread", 6) {
    auto *g = new GuestThreadStart{ARG(2), ARG(3)};
    uint32_t h = spawn_thread(guest_thread_entry, g, ARG(1), (ARG(4) & 4u) != 0);
    if (ARG(5)) MEM32(ARG(5)) = get_obj(h)->tid;
    return h;
}

SH3_WINAPI(k32_ExitThread, "ExitThread", 1) {
    KernelObj *o = get_obj(g_self_thread_handle);
    if (o) {
        o->exit_code = ARG(0);
        signal_obj(o, 1);
    }
    host_thread_exit();
}

SH3_WINAPI(k32_GetExitCodeThread, "GetExitCodeThread", 2) {
    KernelObj *o = get_obj(ARG(0));
    if (!o) return 0;
    MEM32(ARG(1)) = o->signaled ? o->exit_code : 0x103u;
    return 1;
}

SH3_WINAPI(k32_ResumeThread, "ResumeThread", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (!o) return 0xFFFFFFFFu;
    uint32_t prev = 0;
    HostThread *to_wake = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_obj_mx);
        prev = o->suspended;
        if (prev > 0 && --o->suspended == 0 && o->started) {
            to_wake = o->thread;
        }
        g_obj_cv.notify_all();
    }
    if (to_wake) host_thread_resume(to_wake);
    return prev;
}

SH3_WINAPI(k32_SuspendThread, "SuspendThread", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (!o) return 0xFFFFFFFFu;
    uint32_t prev = 0;
    HostThread *to_park = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_obj_mx);
        prev = o->suspended++;
        if (prev == 0 && o->started && !o->signaled) {
            to_park = o->thread;
        }
    }
    if (to_park) host_thread_pause(to_park);
    return prev;
}

SH3_WINAPI(k32_GetCurrentThread, "GetCurrentThread", 0) { return 0xFFFFFFFEu; }
SH3_WINAPI(k32_GetCurrentThreadId, "GetCurrentThreadId", 0) { return MEM32(g_fs_base + 0x24); }
SH3_WINAPI(k32_GetCurrentProcessId, "GetCurrentProcessId", 0) { return 0x1234u; }
SH3_WINAPI(k32_GetCurrentProcess, "GetCurrentProcess", 0) { return 0xFFFFFFFFu; }
SH3_WINAPI(k32_SetThreadPriority, "SetThreadPriority", 2) { return 1; }
SH3_WINAPI(k32_GetThreadPriority, "GetThreadPriority", 1) { return 0; }
SH3_WINAPI(k32_SetThreadPriorityBoost, "SetThreadPriorityBoost", 2) { return 1; }
SH3_WINAPI(k32_SetThreadAffinityMask, "SetThreadAffinityMask", 2) { return 1; }
SH3_WINAPI(k32_SetPriorityClass, "SetPriorityClass", 2) { return 1; }
SH3_WINAPI(k32_DuplicateHandle, "DuplicateHandle", 7) {
    MEM32(ARG(3)) = (ARG(1) == 0xFFFFFFFEu) ? g_self_thread_handle : ARG(1);
    return 1;
}

static thread_local uint32_t g_tls_slots[64] = {};
static std::atomic<uint64_t> g_tls_used{0};

SH3_WINAPI(k32_TlsAlloc, "TlsAlloc", 0) {
    for (uint32_t i = 0; i < 64; i++) {
        uint64_t bit = 1ULL << i;
        if ((g_tls_used.fetch_or(bit) & bit) == 0) return i;
    }
    return 0xFFFFFFFFu;
}
SH3_WINAPI(k32_TlsFree, "TlsFree", 1) { g_tls_used.fetch_and(~(1ULL << (ARG(0) & 63u))); return 1; }
SH3_WINAPI(k32_TlsGetValue, "TlsGetValue", 1) { g_last_error = 0; return g_tls_slots[ARG(0) & 63u]; }
SH3_WINAPI(k32_TlsSetValue, "TlsSetValue", 2) { g_tls_slots[ARG(0) & 63u] = ARG(1); return 1; }

SH3_WINAPI(k32_Sleep, "Sleep", 1) {
    uint32_t ms = ARG(0);
    Sleep(ms ? ms : 1u);
    return 0;
}

static uint64_t now_ns(void) {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>((static_cast<double>(now.QuadPart) * 1e9) / static_cast<double>(freq.QuadPart));
}

SH3_WINAPI(k32_GetTickCount, "GetTickCount", 0) { return static_cast<uint32_t>(now_ns() / 1000000ULL); }
SH3_WINAPI(mm_timeGetTime, "timeGetTime", 0) { return static_cast<uint32_t>(now_ns() / 1000000ULL); }
SH3_WINAPI(mm_timeBeginPeriod, "timeBeginPeriod", 1) { return timeBeginPeriod(ARG(0)); }
SH3_WINAPI(mm_timeEndPeriod, "timeEndPeriod", 1) { return timeEndPeriod(ARG(0)); }

SH3_WINAPI(k32_QueryPerformanceFrequency, "QueryPerformanceFrequency", 1) {
    MEM32(ARG(0)) = 1000000000u;
    MEM32(ARG(0) + 4) = 0;
    return 1;
}
SH3_WINAPI(k32_QueryPerformanceCounter, "QueryPerformanceCounter", 1) {
    uint64_t t = now_ns();
    MEM32(ARG(0)) = static_cast<uint32_t>(t);
    MEM32(ARG(0) + 4) = static_cast<uint32_t>(t >> 32);
    return 1;
}

SH3_WINAPI(k32_GetSystemTimeAsFileTime, "GetSystemTimeAsFileTime", 1) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    MEM32(ARG(0)) = ft.dwLowDateTime;
    MEM32(ARG(0) + 4) = ft.dwHighDateTime;
    return 0;
}
SH3_WINAPI(k32_GetLocalTime, "GetLocalTime", 1) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    memcpy(GPTR(ARG(0)), &st, sizeof(st));
    return 0;
}
SH3_WINAPI(k32_FileTimeToSystemTime, "FileTimeToSystemTime", 2) {
    FILETIME ft{MEM32(ARG(0)), MEM32(ARG(0) + 4)};
    SYSTEMTIME st{};
    BOOL ok = FileTimeToSystemTime(&ft, &st);
    if (ok) memcpy(GPTR(ARG(1)), &st, sizeof(st));
    return static_cast<uint32_t>(ok);
}
SH3_WINAPI(k32_FileTimeToLocalFileTime, "FileTimeToLocalFileTime", 2) {
    FILETIME ft{MEM32(ARG(0)), MEM32(ARG(0) + 4)}, lft{};
    BOOL ok = FileTimeToLocalFileTime(&ft, &lft);
    if (ok) {
        MEM32(ARG(1)) = lft.dwLowDateTime;
        MEM32(ARG(1) + 4) = lft.dwHighDateTime;
    }
    return static_cast<uint32_t>(ok);
}
SH3_WINAPI(k32_SystemTimeToFileTime, "SystemTimeToFileTime", 2) {
    SYSTEMTIME st{};
    memcpy(&st, GPTR(ARG(0)), sizeof(st));
    FILETIME ft{};
    BOOL ok = SystemTimeToFileTime(&st, &ft);
    if (ok) {
        MEM32(ARG(1)) = ft.dwLowDateTime;
        MEM32(ARG(1) + 4) = ft.dwHighDateTime;
    }
    return static_cast<uint32_t>(ok);
}

struct MmTimer {
    uint32_t delay = 0;
    uint32_t proc = 0;
    uint32_t user = 0;
    uint32_t periodic = 0;
    uint64_t due_ns = 0;
    int live = 0;
};
static MmTimer g_mm_timers[64];
static std::mutex g_mm_mx;
static std::condition_variable g_mm_cv;
static bool g_mm_thread_up = false;

static void mm_timer_thread(void *) {
    std::unique_lock<std::mutex> lock(g_mm_mx);
    for (;;) {
        uint64_t now = now_ns();
        uint64_t next = now + 50000000ULL;
        for (uint32_t i = 1; i < 64; i++) {
            MmTimer &t = g_mm_timers[i];
            if (!t.live) continue;
            if (t.due_ns <= now) {
                uint32_t args[5] = {i, 0, t.user, 0, 0};
                uint32_t proc = t.proc;
                if (t.periodic) t.due_ns += static_cast<uint64_t>(t.delay) * 1000000ULL;
                else t.live = 0;
                lock.unlock();
                guest_call(proc, 5, args, 1);
                lock.lock();
                now = now_ns();
            }
            if (t.live && t.due_ns < next) next = t.due_ns;
        }
        uint64_t wait_ns = (next > now) ? (next - now) : 0;
        if (wait_ns > 0) {
            g_mm_cv.wait_for(lock, std::chrono::nanoseconds(wait_ns));
        }
    }
}

SH3_WINAPI(mm_timeSetEvent, "timeSetEvent", 5) {
    std::lock_guard<std::mutex> lock(g_mm_mx);
    if (!g_mm_thread_up) {
        g_mm_thread_up = true;
        rt_spawn(mm_timer_thread, nullptr, 256u << 10);
    }
    uint32_t id = 0;
    for (uint32_t i = 1; i < 64 && !id; i++) {
        if (!g_mm_timers[i].live) {
            uint32_t d = ARG(0) ? ARG(0) : 1u;
            g_mm_timers[i] = {d, ARG(2), ARG(3), ARG(4) & 1u, now_ns() + static_cast<uint64_t>(d) * 1000000ULL, 1};
            id = i;
        }
    }
    g_mm_cv.notify_one();
    return id;
}

SH3_WINAPI(mm_timeKillEvent, "timeKillEvent", 1) {
    std::lock_guard<std::mutex> lock(g_mm_mx);
    uint32_t id = ARG(0);
    if (id && id < 64 && g_mm_timers[id].live) {
        g_mm_timers[id].live = 0;
        return 0;
    }
    return 97u;
}

static uint32_t open_guest_file(const char *guest, uint32_t access, uint32_t disposition) {
    char path[512];
    rt_path(guest, path, sizeof(path));
    bool write = (access & 0x40000000u) != 0;
    struct _stat64 st{};
    bool exists = (_stat64(path, &st) == 0);

    size_t plen = strlen(path);
    if (exists && st.st_size == 0 && !write && plen >= 8 && _stricmp(path + plen - 8, "disp.ini") == 0) {
        g_last_error = GUEST_ERROR_FILE_NOT_FOUND;
        return GUEST_INVALID_HANDLE;
    }
    if (exists && (st.st_mode & _S_IFDIR)) {
        g_last_error = 5;
        return GUEST_INVALID_HANDLE;
    }

    const char *mode = write ? "r+b" : "rb";
    switch (disposition) {
    case 1: if (exists) { g_last_error = 80; return GUEST_INVALID_HANDLE; } mode = "w+b"; break;
    case 2: mode = "w+b"; break;
    case 4: if (!exists) mode = "w+b"; break;
    case 5: mode = "w+b"; break;
    }
    FILE *f = fopen(path, mode);
    if (rt_trace) rt_log("  open '%s' -> '%s' (%s)", guest, path, f ? "ok" : "FAIL");
    if (!f) {
        g_last_error = GUEST_ERROR_FILE_NOT_FOUND;
        return GUEST_INVALID_HANDLE;
    }
    uint32_t h = new_handle(H_FILE);
    get_obj(h)->f = f;
    return h;
}

SH3_WINAPI(k32_CreateFileA, "CreateFileA", 7) { return open_guest_file(GSTR(ARG(0)), ARG(1), ARG(4)); }
SH3_WINAPI(k32_CreateFileW, "CreateFileW", 7) {
    char s[512];
    const uint16_t *w = static_cast<const uint16_t *>(GPTR(ARG(0)));
    size_t i = 0;
    while (w && w[i] && i < sizeof(s) - 1) { s[i] = static_cast<char>(w[i]); i++; }
    s[i] = '\0';
    return open_guest_file(s, ARG(1), ARG(4));
}

static uint32_t guest_file_io(bool is_write) {
    KernelObj *o = get_obj(ARG(0));
    uint32_t ov = ARG(4);
    if (!o || !o->f) { g_last_error = 6; return 0; }
    if (ov) {
        int64_t pos = static_cast<int64_t>(MEM32(ov + 8) | (static_cast<uint64_t>(MEM32(ov + 12)) << 32));
        _fseeki64(o->f, pos, SEEK_SET);
    }
    int64_t at = _ftelli64(o->f);
    size_t n = 0;
    if (is_write) {
        n = fwrite(GPTR(ARG(1)), 1, ARG(2), o->f);
        fflush(o->f);
    } else {
        _fseeki64(o->f, 0, SEEK_END);
        int64_t end = _ftelli64(o->f);
        _fseeki64(o->f, at, SEEK_SET);
        size_t want = ARG(2);
        if (at >= end) want = 0;
        else if (static_cast<uint64_t>(end - at) < want) want = static_cast<size_t>(end - at);
        n = want ? fread(GPTR(ARG(1)), 1, want, o->f) : 0;
    }
    if (ARG(3)) MEM32(ARG(3)) = static_cast<uint32_t>(n);
    if (ov) {
        MEM32(ov + 0) = 0;
        MEM32(ov + 4) = static_cast<uint32_t>(n);
        if (KernelObj *ev = get_obj(MEM32(ov + 16))) signal_obj(ev, 1);
    }
    return 1;
}

SH3_WINAPI(k32_ReadFile, "ReadFile", 5) { return guest_file_io(false); }
SH3_WINAPI(k32_WriteFile, "WriteFile", 5) { return guest_file_io(true); }
SH3_WINAPI(k32_GetOverlappedResult, "GetOverlappedResult", 4) { MEM32(ARG(2)) = MEM32(ARG(1) + 4); return 1; }

SH3_WINAPI(k32_SetFilePointer, "SetFilePointer", 4) {
    KernelObj *o = get_obj(ARG(0));
    if (!o || !o->f) return 0xFFFFFFFFu;
    int64_t off = static_cast<int32_t>(ARG(1));
    if (ARG(2)) off = static_cast<int64_t>(ARG(1) | (static_cast<uint64_t>(MEM32(ARG(2))) << 32));
    int origin = (ARG(3) == 0) ? SEEK_SET : (ARG(3) == 1 ? SEEK_CUR : SEEK_END);
    _fseeki64(o->f, off, origin);
    int64_t pos = _ftelli64(o->f);
    if (ARG(2)) MEM32(ARG(2)) = static_cast<uint32_t>(static_cast<uint64_t>(pos) >> 32);
    return static_cast<uint32_t>(pos);
}

SH3_WINAPI(k32_SetEndOfFile, "SetEndOfFile", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (!o || !o->f) return 0;
    fflush(o->f);
    return _chsize_s(_fileno(o->f), _ftelli64(o->f)) == 0 ? 1u : 0u;
}
SH3_WINAPI(k32_FlushFileBuffers, "FlushFileBuffers", 1) {
    KernelObj *o = get_obj(ARG(0));
    if (o && o->f) fflush(o->f);
    return 1;
}
SH3_WINAPI(k32_GetFileAttributesA, "GetFileAttributesA", 1) {
    char p[512];
    DWORD a = GetFileAttributesA(rt_path(GSTR(ARG(0)), p, sizeof(p)));
    if (a == INVALID_FILE_ATTRIBUTES) { g_last_error = GUEST_ERROR_FILE_NOT_FOUND; return 0xFFFFFFFFu; }
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? 0x10u : 0x80u;
}
SH3_WINAPI(k32_GetFileSize, "GetFileSize", 2) {
    KernelObj *o = get_obj(ARG(0));
    if (!o || !o->f) return 0xFFFFFFFFu;
    struct _stat64 st{};
    _fstat64(_fileno(o->f), &st);
    if (ARG(1)) MEM32(ARG(1)) = static_cast<uint32_t>(static_cast<uint64_t>(st.st_size) >> 32);
    return static_cast<uint32_t>(st.st_size);
}
SH3_WINAPI(k32_DeleteFileA, "DeleteFileA", 1) { char p[512]; return DeleteFileA(rt_path(GSTR(ARG(0)), p, sizeof(p))) ? 1u : 0u; }
SH3_WINAPI(k32_RemoveDirectoryA, "RemoveDirectoryA", 1) { char p[512]; return RemoveDirectoryA(rt_path(GSTR(ARG(0)), p, sizeof(p))) ? 1u : 0u; }
SH3_WINAPI(k32_CreateDirectoryA, "CreateDirectoryA", 2) { char p[512]; return CreateDirectoryA(rt_path(GSTR(ARG(0)), p, sizeof(p)), nullptr) ? 1u : 0u; }
SH3_WINAPI(k32_SetFileAttributesA, "SetFileAttributesA", 2) { return 1; }
SH3_WINAPI(k32_CopyFileA, "CopyFileA", 3) {
    char a[512], b[512];
    return CopyFileA(rt_path(GSTR(ARG(0)), a, sizeof(a)), rt_path(GSTR(ARG(1)), b, sizeof(b)), ARG(2) != 0) ? 1u : 0u;
}

SH3_WINAPI(k32_GetFullPathNameA, "GetFullPathNameA", 4) {
    const char *in = GSTR(ARG(0));
    char full[512];
    if (in[0] && in[1] == ':') snprintf(full, sizeof(full), "%s", in);
    else snprintf(full, sizeof(full), "C:\\SH3\\%s", in + (in[0] == '\\' ? 1 : 0));
    uint32_t n = static_cast<uint32_t>(strlen(full));
    if (n + 1 > ARG(1)) return n + 1;
    strcpy(static_cast<char *>(GPTR(ARG(2))), full);
    if (ARG(3)) {
        char *slash = strrchr(static_cast<char *>(GPTR(ARG(2))), '\\');
        MEM32(ARG(3)) = slash ? GVA(slash + 1) : ARG(2);
    }
    return n;
}

SH3_WINAPI(k32_GetDriveTypeA, "GetDriveTypeA", 1) {
    const char *d = ARG(0) ? GSTR(ARG(0)) : "C";
    return (d[0] == 'd' || d[0] == 'D') ? 5u : 3u;
}
SH3_WINAPI(k32_GetLogicalDrives, "GetLogicalDrives", 0) { return 0x4u | 0x8u; }
SH3_WINAPI(k32_GetVolumeInformationA, "GetVolumeInformationA", 8) {
    if (ARG(1) && ARG(2)) snprintf(static_cast<char *>(GPTR(ARG(1))), ARG(2), "SH3");
    if (ARG(3)) MEM32(ARG(3)) = 0x53483300u;
    if (ARG(4)) MEM32(ARG(4)) = 255u;
    if (ARG(5)) MEM32(ARG(5)) = 0;
    if (ARG(6) && ARG(7)) snprintf(static_cast<char *>(GPTR(ARG(6))), ARG(7), "NTFS");
    return 1;
}
SH3_WINAPI(k32_GetDiskFreeSpaceExA, "GetDiskFreeSpaceExA", 4) {
    for (int i = 1; i <= 3; i++) {
        if (ARG(i)) { MEM32(ARG(i)) = 0x40000000u; MEM32(ARG(i) + 4) = 0; }
    }
    return 1;
}

static void copy_find_data(uint32_t dst_va, const WIN32_FIND_DATAA &fd) {
    static_assert(sizeof(WIN32_FIND_DATAA) == 320, "WIN32_FIND_DATAA size check");
    memcpy(GPTR(dst_va), &fd, 320);
}

SH3_WINAPI(k32_FindFirstFileA, "FindFirstFileA", 2) {
    char p[512];
    rt_path(GSTR(ARG(0)), p, sizeof(p));
    WIN32_FIND_DATAA fd{};
    HANDLE fh = FindFirstFileA(p, &fd);
    if (fh == INVALID_HANDLE_VALUE) {
        g_last_error = GUEST_ERROR_FILE_NOT_FOUND;
        return GUEST_INVALID_HANDLE;
    }
    copy_find_data(ARG(1), fd);
    uint32_t h = new_handle(H_FIND);
    get_obj(h)->find_handle = fh;
    return h;
}

SH3_WINAPI(k32_FindNextFileA, "FindNextFileA", 2) {
    KernelObj *o = get_obj(ARG(0));
    if (!o || o->find_handle == INVALID_HANDLE_VALUE) return 0;
    WIN32_FIND_DATAA fd{};
    if (!FindNextFileA(o->find_handle, &fd)) {
        g_last_error = GUEST_ERROR_NO_MORE_FILES;
        return 0;
    }
    copy_find_data(ARG(1), fd);
    return 1;
}
SH3_WINAPI(k32_FindClose, "FindClose", 1) { return static_cast<uint32_t>(close_handle(ARG(0))); }

SH3_WINAPI(k32_CreateFileMappingA, "CreateFileMappingA", 6) {
    uint32_t h = new_handle(H_MAPPING);
    get_obj(h)->map_file = ARG(0);
    return h;
}
SH3_WINAPI(k32_MapViewOfFile, "MapViewOfFile", 5) {
    KernelObj *m = get_obj(ARG(0));
    KernelObj *f = m ? get_obj(m->map_file) : nullptr;
    if (!f || !f->f) return 0;
    struct _stat64 st{};
    _fstat64(_fileno(f->f), &st);
    int64_t off = static_cast<int64_t>(ARG(3) | (static_cast<uint64_t>(ARG(2)) << 32));
    uint32_t n = ARG(4) ? ARG(4) : static_cast<uint32_t>(st.st_size - off);
    uint32_t va = galloc(n);
    _fseeki64(f->f, off, SEEK_SET);
    (void)fread(GPTR(va), 1, n, f->f);
    return va;
}
SH3_WINAPI(k32_UnmapViewOfFile, "UnmapViewOfFile", 1) { gfree(ARG(0)); return 1; }

struct MmioObj {
    uint32_t base = 0, size = 0, pos = 0, owned = 0;
};
static MmioObj g_mmios[64];
static MmioObj *mmio_of(uint32_t h) { return (h && h < 64 && g_mmios[h].base) ? &g_mmios[h] : nullptr; }

SH3_WINAPI(mm_mmioOpenA, "mmioOpenA", 3) {
    uint32_t info = ARG(1), base = 0, size = 0, owned = 0;
    if (info && MEM32(info + 4) == 0x204D454Du) {
        size = MEM32(info + 20);
        base = MEM32(info + 24);
    } else if (ARG(0)) {
        char p[512];
        FILE *f = fopen(rt_path(GSTR(ARG(0)), p, sizeof(p)), "rb");
        if (!f) { if (info) MEM32(info + 12) = 257; return 0; }
        _fseeki64(f, 0, SEEK_END);
        size = static_cast<uint32_t>(_ftelli64(f));
        _fseeki64(f, 0, SEEK_SET);
        base = galloc(size ? size : 1u);
        owned = 1;
        (void)fread(GPTR(base), 1, size, f);
        fclose(f);
    }
    for (uint32_t h = 1; base && h < 64; h++) {
        if (!g_mmios[h].base) {
            g_mmios[h] = {base, size, 0, owned};
            return h;
        }
    }
    if (owned) gfree(base);
    return 0;
}
SH3_WINAPI(mm_mmioClose, "mmioClose", 2) {
    if (MmioObj *m = mmio_of(ARG(0))) {
        if (m->owned) gfree(m->base);
        m->base = 0;
    }
    return 0;
}
SH3_WINAPI(mm_mmioRead, "mmioRead", 3) {
    MmioObj *m = mmio_of(ARG(0));
    if (!m) return 0xFFFFFFFFu;
    uint32_t n = (ARG(2) < m->size - m->pos) ? ARG(2) : (m->size - m->pos);
    memcpy(GPTR(ARG(1)), GPTR(m->base + m->pos), n);
    m->pos += n;
    return n;
}
SH3_WINAPI(mm_mmioWrite, "mmioWrite", 3) { return 0xFFFFFFFFu; }
SH3_WINAPI(mm_mmioCreateChunk, "mmioCreateChunk", 3) { return 265u; }
SH3_WINAPI(mm_mmioSeek, "mmioSeek", 3) {
    MmioObj *m = mmio_of(ARG(0));
    if (!m) return 0xFFFFFFFFu;
    int64_t to = static_cast<int32_t>(ARG(1)) + (ARG(2) == 1 ? static_cast<int64_t>(m->pos) : ARG(2) == 2 ? static_cast<int64_t>(m->size) : 0);
    if (to < 0 || to > m->size) return 0xFFFFFFFFu;
    return m->pos = static_cast<uint32_t>(to);
}
SH3_WINAPI(mm_mmioDescend, "mmioDescend", 4) {
    MmioObj *m = mmio_of(ARG(0));
    if (!m) return 5u;
    uint32_t ck = ARG(1), parent = ARG(2), flags = ARG(3);
    uint32_t end = parent ? (MEM32(parent + 12) + MEM32(parent + 4)) : m->size;
    uint32_t want = MEM32(ck), want_type = MEM32(ck + 8);
    for (uint32_t pos = m->pos; pos + 8 <= end && pos + 8 <= m->size;) {
        uint32_t id = MEM32(m->base + pos);
        uint32_t sz = MEM32(m->base + pos + 4);
        bool is_list = (id == 0x46464952u || id == 0x5453494Cu);
        uint32_t type = (is_list && pos + 12 <= m->size) ? MEM32(m->base + pos + 8) : 0;
        bool hit = (flags & 0x20) ? (id == 0x46464952u && type == want_type)
                 : (flags & 0x40) ? (id == 0x5453494Cu && type == want_type)
                 : (flags & 0x10) ? (id == want) : true;
        if (hit) {
            MEM32(ck + 0) = id;
            MEM32(ck + 4) = sz;
            MEM32(ck + 8) = type;
            MEM32(ck + 12) = pos + 8;
            MEM32(ck + 16) = 0;
            m->pos = pos + 8 + (is_list ? 4u : 0u);
            return 0;
        }
        pos += 8 + sz + (sz & 1u);
    }
    return 265u;
}
SH3_WINAPI(mm_mmioAscend, "mmioAscend", 3) {
    MmioObj *m = mmio_of(ARG(0));
    if (!m) return 5u;
    uint32_t end = MEM32(ARG(1) + 12) + MEM32(ARG(1) + 4);
    uint32_t aligned = end + (end & 1u);
    m->pos = aligned < m->size ? aligned : m->size;
    return 0;
}
SH3_WINAPI(mm_mmioGetInfo, "mmioGetInfo", 3) {
    MmioObj *m = mmio_of(ARG(0));
    if (!m) return 5u;
    uint32_t i = ARG(1);
    memset(GPTR(i), 0, 72);
    MEM32(i + 20) = m->size;
    MEM32(i + 24) = m->base;
    MEM32(i + 28) = m->base + m->pos;
    MEM32(i + 32) = MEM32(i + 36) = m->base + m->size;
    MEM32(i + 44) = m->size;
    MEM32(i + 68) = ARG(0);
    return 0;
}
SH3_WINAPI(mm_mmioSetInfo, "mmioSetInfo", 3) {
    MmioObj *m = mmio_of(ARG(0));
    if (!m) return 5u;
    m->pos = MEM32(ARG(1) + 28) - m->base;
    return 0;
}
SH3_WINAPI(mm_mmioAdvance, "mmioAdvance", 3) { return mmio_of(ARG(0)) ? 0u : 5u; }

SH3_WINAPI(k32_HeapCreate, "HeapCreate", 3) { return 0x00F00000u; }
SH3_WINAPI(k32_HeapDestroy, "HeapDestroy", 1) { return 1; }
SH3_WINAPI(k32_HeapAlloc, "HeapAlloc", 3) { return galloc(ARG(2)); }
SH3_WINAPI(k32_HeapFree, "HeapFree", 3) { gfree(ARG(2)); return 1; }
SH3_WINAPI(k32_HeapReAlloc, "HeapReAlloc", 4) { return grealloc(ARG(2), ARG(3)); }
SH3_WINAPI(k32_HeapSize, "HeapSize", 3) { return gsize(ARG(2)); }
SH3_WINAPI(k32_GetProcessHeap, "GetProcessHeap", 0) { return 0x00F00000u; }

static uint32_t g_va_blocks[1024][2] = {};
SH3_WINAPI(k32_VirtualAlloc, "VirtualAlloc", 4) {
    if (ARG(0)) return ARG(0) & ~0xFFFu;
    uint32_t raw = galloc(ARG(1) + 0x1000u);
    uint32_t va = (raw + 0xFFFu) & ~0xFFFu;
    std::lock_guard<std::mutex> lock(g_obj_mx);
    for (int i = 0; i < 1024; i++) {
        if (!g_va_blocks[i][0]) { g_va_blocks[i][0] = va; g_va_blocks[i][1] = raw; break; }
    }
    return va;
}
SH3_WINAPI(k32_VirtualFree, "VirtualFree", 3) {
    if (!(ARG(2) & 0x8000u)) return 1;
    std::lock_guard<std::mutex> lock(g_obj_mx);
    for (int i = 0; i < 1024; i++) {
        if (g_va_blocks[i][0] == ARG(0)) { gfree(g_va_blocks[i][1]); g_va_blocks[i][0] = 0; break; }
    }
    return 1;
}
SH3_WINAPI(k32_VirtualQuery, "VirtualQuery", 3) {
    uint32_t page = ARG(0) & ~0xFFFu;
    uint32_t v[7] = {page, page, 4, 0x1000, 0x1000, 4, 0x20000};
    memcpy(GPTR(ARG(1)), v, sizeof(v));
    return sizeof(v);
}
SH3_WINAPI(k32_VirtualProtect, "VirtualProtect", 4) { if (ARG(3)) MEM32(ARG(3)) = 4; return 1; }
SH3_WINAPI(k32_IsBadReadPtr, "IsBadReadPtr", 2) { return ARG(0) < 0x10000u ? 1u : 0u; }
SH3_WINAPI(k32_IsBadWritePtr, "IsBadWritePtr", 2) { return ARG(0) < 0x10000u ? 1u : 0u; }
SH3_WINAPI(k32_IsBadCodePtr, "IsBadCodePtr", 1) { return ARG(0) < 0x10000u ? 1u : 0u; }
SH3_WINAPI(k32_GetSystemInfo, "GetSystemInfo", 1) {
    uint32_t v[9] = {0, 0x1000, 0x10000, 0x7FFEFFFF, 1, 1, 586, 0x10000, 6u | (0x0801u << 16)};
    memcpy(GPTR(ARG(0)), v, sizeof(v));
    return 0;
}
SH3_WINAPI(k32_GlobalMemoryStatus, "GlobalMemoryStatus", 1) {
    uint32_t v[8] = {32, 10, 512u << 20, 384u << 20, 1024u << 20, 900u << 20, 2047u << 20, 1800u << 20};
    memcpy(GPTR(ARG(0)), v, sizeof(v));
    return 0;
}

SH3_WINAPI(k32_GetLastError, "GetLastError", 0) { return g_last_error; }
SH3_WINAPI(k32_SetLastError, "SetLastError", 1) { g_last_error = ARG(0); return 0; }
SH3_WINAPI(k32_TerminateProcess, "TerminateProcess", 2) { rt_log("TerminateProcess(%u)", ARG(1)); d3d12_shutdown(); ExitProcess(ARG(1)); }
SH3_WINAPI(k32_ExitProcess, "ExitProcess", 1) { rt_log("ExitProcess(%u)", ARG(0)); d3d12_shutdown(); ExitProcess(ARG(0)); }
SH3_WINAPI(k32_FatalAppExitA, "FatalAppExitA", 2) { rt_fatal("FatalAppExitA: %s", GSTR(ARG(1))); }
SH3_WINAPI(k32_SetUnhandledExceptionFilter, "SetUnhandledExceptionFilter", 1) { return 0; }
SH3_WINAPI(k32_UnhandledExceptionFilter, "UnhandledExceptionFilter", 1) { return 1; }
SH3_WINAPI(k32_SetConsoleCtrlHandler, "SetConsoleCtrlHandler", 2) { return 1; }
SH3_WINAPI(k32_SetErrorMode, "SetErrorMode", 1) { return 0; }
SH3_WINAPI(k32_FreeLibrary, "FreeLibrary", 1) { return 1; }

SH3_WINAPI(k32_GetCommandLineA, "GetCommandLineA", 0) {
    static uint32_t s = 0;
    if (!s) s = gstrdup("sh3.exe");
    return s;
}
SH3_WINAPI(k32_GetEnvironmentStrings, "GetEnvironmentStrings", 0) { return galloc(4); }
SH3_WINAPI(k32_GetEnvironmentStringsW, "GetEnvironmentStringsW", 0) { return galloc(4); }
SH3_WINAPI(k32_FreeEnvironmentStringsA, "FreeEnvironmentStringsA", 1) { return 1; }
SH3_WINAPI(k32_FreeEnvironmentStringsW, "FreeEnvironmentStringsW", 1) { return 1; }
SH3_WINAPI(k32_SetEnvironmentVariableA, "SetEnvironmentVariableA", 2) { return 1; }
SH3_WINAPI(k32_GetStdHandle, "GetStdHandle", 1) { return 0xFFFFFFFFu; }
SH3_WINAPI(k32_SetStdHandle, "SetStdHandle", 2) { return 1; }
SH3_WINAPI(k32_GetFileType, "GetFileType", 1) { KernelObj *o = get_obj(ARG(0)); return (o && o->f) ? 1u : 0u; }
SH3_WINAPI(k32_SetHandleCount, "SetHandleCount", 1) { return ARG(0); }
SH3_WINAPI(k32_GetModuleFileNameA, "GetModuleFileNameA", 3) {
    snprintf(static_cast<char *>(GPTR(ARG(1))), ARG(2), "C:\\SH3\\sh3.exe");
    return static_cast<uint32_t>(strlen(GSTR(ARG(1))));
}
SH3_WINAPI(k32_GetCurrentDirectoryA, "GetCurrentDirectoryA", 2) {
    if (ARG(0) < 8) return 8;
    strcpy(static_cast<char *>(GPTR(ARG(1))), "C:\\SH3");
    return 6;
}
SH3_WINAPI(k32_SetCurrentDirectoryA, "SetCurrentDirectoryA", 1) { return 1; }
SH3_WINAPI(k32_OutputDebugStringA, "OutputDebugStringA", 1) { rt_log("OutputDebugString: %s", GSTR(ARG(0))); return 0; }
SH3_WINAPI(k32_IsProcessorFeaturePresent, "IsProcessorFeaturePresent", 1) { return 0; }
SH3_WINAPI(k32_GetStartupInfoA, "GetStartupInfoA", 1) {
    memset(GPTR(ARG(0)), 0, 68);
    MEM32(ARG(0)) = 68;
    return 0;
}
SH3_WINAPI(k32_GetVersionExA, "GetVersionExA", 1) {
    uint32_t v = ARG(0);
    MEM32(v + 4) = 5;
    MEM32(v + 8) = 1;
    MEM32(v + 12) = 2600;
    MEM32(v + 16) = 2;
    *static_cast<char *>(GPTR(v + 20)) = '\0';
    return 1;
}
SH3_WINAPI(k32_GetModuleHandleA, "GetModuleHandleA", 1) { return ARG(0) ? 0x0F000000u : 0x00400000u; }
SH3_WINAPI(k32_LoadLibraryA, "LoadLibraryA", 1) {
    if (rt_trace) rt_log("  LoadLibraryA(%s)", GSTR(ARG(0)));
    return 0x0F000000u;
}
SH3_WINAPI(k32_GetProcAddress, "GetProcAddress", 2) {
    if (ARG(1) < 0x10000u) return 0;
    const char *name = GSTR(ARG(1));
    if (recomp_func_t fn = rt_find_bridge(name)) {
        return rt_host_fn(_strdup(name), fn);
    }
    if (rt_trace) rt_log("  GetProcAddress(%s): not bridged", name);
    return 0;
}

static int res_ch(uint32_t s, int i, int wide) {
    return wide ? *static_cast<uint16_t *>(GPTR(s + 2 * i)) : *static_cast<uint8_t *>(GPTR(s + i));
}
static int res_id_matches(uint32_t entry, uint32_t rsrc, uint32_t want, int wide) {
    uint32_t id = MEM32(entry);
    if (want < 0x10000u) return !(id & 0x80000000u) && id == want;
    if (!(id & 0x80000000u)) return 0;
    uint32_t s = rsrc + (id & 0x7FFFFFFFu);
    uint16_t len = *static_cast<uint16_t *>(GPTR(s));
    for (uint32_t i = 0; i <= len; i++) {
        int a = (i < len) ? *static_cast<uint16_t *>(GPTR(s + 2 + 2 * i)) : 0;
        int b = res_ch(want, static_cast<int>(i), wide);
        if ((a < 128 ? tolower(a) : a) != (b < 128 ? tolower(b) : b)) return 0;
    }
    return 1;
}
static uint32_t res_find(uint32_t dir, uint32_t rsrc, uint32_t want, int wide) {
    if (want >= 0x10000u && want != 0xFFFFFFFFu && res_ch(want, 0, wide) == '#') {
        uint32_t v = 0;
        for (int i = 1, c; (c = res_ch(want, i, wide)) >= '0' && c <= '9'; i++) v = v * 10 + (c - '0');
        want = v;
    }
    uint32_t n = *static_cast<uint16_t *>(GPTR(dir + 12)) + *static_cast<uint16_t *>(GPTR(dir + 14));
    for (uint32_t i = 0, e = dir + 16; i < n; i++, e += 8) {
        if (want == 0xFFFFFFFFu || res_id_matches(e, rsrc, want, wide)) return MEM32(e + 4);
    }
    return 0;
}
static uint32_t find_pe_resource(uint32_t name, uint32_t type, int wide) {
    uint32_t rsrc = 0x400000u + MEM32(0x400000u + MEM32(0x40003Cu) + 24 + 96 + 16);
    uint32_t sub = res_find(rsrc, rsrc, type, wide);
    if (!sub || !(sub & 0x80000000u)) return 0;
    sub = res_find(rsrc + (sub & 0x7FFFFFFFu), rsrc, name, wide);
    if (!sub || !(sub & 0x80000000u)) return 0;
    sub = res_find(rsrc + (sub & 0x7FFFFFFFu), rsrc, 0xFFFFFFFFu, wide);
    if (!sub || (sub & 0x80000000u)) return 0;
    return rsrc + sub;
}
SH3_WINAPI(k32_FindResourceA, "FindResourceA", 3) { return find_pe_resource(ARG(1), ARG(2), 0); }
SH3_WINAPI(k32_FindResourceW, "FindResourceW", 3) { return find_pe_resource(ARG(1), ARG(2), 1); }
SH3_WINAPI(k32_LoadResource, "LoadResource", 2) { return ARG(1) ? (0x400000u + MEM32(ARG(1))) : 0; }
SH3_WINAPI(k32_LockResource, "LockResource", 1) { return ARG(0); }
SH3_WINAPI(k32_SizeofResource, "SizeofResource", 2) { return ARG(1) ? MEM32(ARG(1) + 4) : 0; }
SH3_WINAPI(u32_LoadStringA, "LoadStringA", 4) {
    uint32_t e = find_pe_resource(ARG(1) / 16u + 1u, 6u, 0);
    if (!e || !ARG(3)) return 0;
    uint32_t p = 0x400000u + MEM32(e);
    for (uint32_t i = 0; i < ARG(1) % 16u; i++) p += 2u + 2u * (*static_cast<uint16_t *>(GPTR(p)));
    uint32_t len = *static_cast<uint16_t *>(GPTR(p)), n = 0;
    for (; n < len && n + 1 < ARG(3); n++) {
        *static_cast<uint8_t *>(GPTR(ARG(2) + n)) = static_cast<uint8_t>(*static_cast<uint16_t *>(GPTR(p + 2 + 2 * n)));
    }
    *static_cast<uint8_t *>(GPTR(ARG(2) + n)) = 0;
    return n;
}
SH3_WINAPI(k32_RaiseException, "RaiseException", 4) {
    rt_fatal("RaiseException(0x%08X, flags=%X, nargs=%u) from 0x%08X", ARG(0), ARG(1), ARG(2), MEM32(g_esp));
}
SH3_WINAPI(k32_RtlUnwind, "RtlUnwind", 4) { return 0; }

SH3_WINAPI(k32_lstrlenA, "lstrlenA", 1) { return ARG(0) ? static_cast<uint32_t>(strlen(GSTR(ARG(0)))) : 0; }
SH3_WINAPI(k32_lstrcpyA, "lstrcpyA", 2) { strcpy(static_cast<char *>(GPTR(ARG(0))), GSTR(ARG(1))); return ARG(0); }
SH3_WINAPI(k32_lstrcatA, "lstrcatA", 2) { strcat(static_cast<char *>(GPTR(ARG(0))), GSTR(ARG(1))); return ARG(0); }
SH3_WINAPI(k32_lstrcmpiA, "lstrcmpiA", 2) { return static_cast<uint32_t>(_stricmp(GSTR(ARG(0)), GSTR(ARG(1)))); }
SH3_WINAPI(k32_GetACP, "GetACP", 0) { return 1252; }
SH3_WINAPI(k32_GetOEMCP, "GetOEMCP", 0) { return 437; }
SH3_WINAPI(k32_IsValidCodePage, "IsValidCodePage", 1) { return 1; }
SH3_WINAPI(k32_IsValidLocale, "IsValidLocale", 2) { return 1; }
SH3_WINAPI(k32_GetUserDefaultLCID, "GetUserDefaultLCID", 0) { return 0x409; }
SH3_WINAPI(k32_GetUserDefaultLangID, "GetUserDefaultLangID", 0) { return 0x409; }
SH3_WINAPI(k32_GetThreadLocale, "GetThreadLocale", 0) { return 0x409; }
SH3_WINAPI(k32_EnumSystemLocalesA, "EnumSystemLocalesA", 2) { return 1; }
SH3_WINAPI(k32_GetTimeZoneInformation, "GetTimeZoneInformation", 1) {
    TIME_ZONE_INFORMATION tzi{};
    DWORD r = GetTimeZoneInformation(&tzi);
    memcpy(GPTR(ARG(0)), &tzi, sizeof(tzi));
    return r;
}
SH3_WINAPI(k32_GetDateFormatA, "GetDateFormatA", 6) {
    const SYSTEMTIME *st = ARG(2) ? static_cast<const SYSTEMTIME *>(GPTR(ARG(2))) : nullptr;
    return static_cast<uint32_t>(GetDateFormatA(ARG(0), ARG(1), st, ARG(3) ? GSTR(ARG(3)) : nullptr,
                                                ARG(4) ? static_cast<LPSTR>(GPTR(ARG(4))) : nullptr, static_cast<int>(ARG(5))));
}
SH3_WINAPI(k32_GetTimeFormatA, "GetTimeFormatA", 6) {
    const SYSTEMTIME *st = ARG(2) ? static_cast<const SYSTEMTIME *>(GPTR(ARG(2))) : nullptr;
    return static_cast<uint32_t>(GetTimeFormatA(ARG(0), ARG(1), st, ARG(3) ? GSTR(ARG(3)) : nullptr,
                                                ARG(4) ? static_cast<LPSTR>(GPTR(ARG(4))) : nullptr, static_cast<int>(ARG(5))));
}
SH3_WINAPI(k32_GetCPInfo, "GetCPInfo", 2) {
    memset(GPTR(ARG(1)), 0, 20);
    MEM32(ARG(1)) = 1;
    *static_cast<uint8_t *>(GPTR(ARG(1) + 4)) = '?';
    return 1;
}
SH3_WINAPI(k32_MulDiv, "MulDiv", 3) {
    return static_cast<uint32_t>(MulDiv(static_cast<int>(ARG(0)), static_cast<int>(ARG(1)), static_cast<int>(ARG(2))));
}
SH3_WINAPI(k32_GetStringTypeA, "GetStringTypeA", 5) {
    return static_cast<uint32_t>(GetStringTypeA(ARG(0), ARG(1), GSTR(ARG(2)), static_cast<int>(ARG(3)), static_cast<LPWORD>(GPTR(ARG(4)))));
}
SH3_WINAPI(k32_GetStringTypeW, "GetStringTypeW", 4) {
    return static_cast<uint32_t>(GetStringTypeW(ARG(0), static_cast<LPCWCH>(GPTR(ARG(1))), static_cast<int>(ARG(2)), static_cast<LPWORD>(GPTR(ARG(3)))));
}
SH3_WINAPI(k32_LCMapStringA, "LCMapStringA", 6) {
    return static_cast<uint32_t>(LCMapStringA(ARG(0), ARG(1), GSTR(ARG(2)), static_cast<int>(ARG(3)),
                                              ARG(4) ? static_cast<LPSTR>(GPTR(ARG(4))) : nullptr, static_cast<int>(ARG(5))));
}
SH3_WINAPI(k32_LCMapStringW, "LCMapStringW", 6) {
    return static_cast<uint32_t>(LCMapStringW(ARG(0), ARG(1), static_cast<LPCWSTR>(GPTR(ARG(2))), static_cast<int>(ARG(3)),
                                              ARG(4) ? static_cast<LPWSTR>(GPTR(ARG(4))) : nullptr, static_cast<int>(ARG(5))));
}
SH3_WINAPI(k32_CompareStringA, "CompareStringA", 6) {
    return static_cast<uint32_t>(CompareStringA(ARG(0), ARG(1), GSTR(ARG(2)), static_cast<int>(ARG(3)), GSTR(ARG(4)), static_cast<int>(ARG(5))));
}
SH3_WINAPI(k32_CompareStringW, "CompareStringW", 6) {
    return static_cast<uint32_t>(CompareStringW(ARG(0), ARG(1), static_cast<LPCWSTR>(GPTR(ARG(2))), static_cast<int>(ARG(3)),
                                                static_cast<LPCWSTR>(GPTR(ARG(4))), static_cast<int>(ARG(5))));
}
SH3_WINAPI(k32_GetLocaleInfoA, "GetLocaleInfoA", 4) {
    return static_cast<uint32_t>(GetLocaleInfoA(ARG(0), ARG(1), ARG(2) ? static_cast<LPSTR>(GPTR(ARG(2))) : nullptr, static_cast<int>(ARG(3))));
}
SH3_WINAPI(k32_GetLocaleInfoW, "GetLocaleInfoW", 4) {
    return static_cast<uint32_t>(GetLocaleInfoW(ARG(0), ARG(1), ARG(2) ? static_cast<LPWSTR>(GPTR(ARG(2))) : nullptr, static_cast<int>(ARG(3))));
}
SH3_WINAPI(k32_MultiByteToWideChar, "MultiByteToWideChar", 6) {
    return static_cast<uint32_t>(MultiByteToWideChar(ARG(0), ARG(1), GSTR(ARG(2)), static_cast<int>(ARG(3)),
                                                     ARG(4) ? static_cast<LPWSTR>(GPTR(ARG(4))) : nullptr, static_cast<int>(ARG(5))));
}
SH3_WINAPI(k32_WideCharToMultiByte, "WideCharToMultiByte", 8) {
    BOOL used_def = FALSE;
    int r = WideCharToMultiByte(ARG(0), ARG(1), static_cast<LPCWSTR>(GPTR(ARG(2))), static_cast<int>(ARG(3)),
                                ARG(4) ? static_cast<LPSTR>(GPTR(ARG(4))) : nullptr, static_cast<int>(ARG(5)),
                                ARG(6) ? GSTR(ARG(6)) : nullptr, ARG(7) ? &used_def : nullptr);
    if (ARG(7)) MEM32(ARG(7)) = static_cast<uint32_t>(used_def);
    return static_cast<uint32_t>(r);
}
