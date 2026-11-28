#include "rt.h"

#include <windows.h>
#include <dbghelp.h>
#include <atomic>
#include <cstdio>

struct HostThread {
    void (*fn)(void *) = nullptr;
    void *arg = nullptr;
    HANDLE handle = nullptr;
    DWORD win_tid = 0;
    CRITICAL_SECTION cs{};
    CONDITION_VARIABLE cv{};
    int wakes = 0;
    int remote_paused = 0;
};

static thread_local HostThread *g_self_thread = nullptr;
static uint8_t *g_arena_base = nullptr;
static std::atomic<int> g_single_core{-1};
static void (*g_crash_cb)(uintptr_t, uint32_t, void *) = nullptr;
static std::atomic<bool> g_in_crash{false};

static void apply_affinity(HANDLE h) {
    int core = g_single_core.load(std::memory_order_relaxed);
    if (core >= 0 && core < 64) {
        SetThreadAffinityMask(h, (DWORD_PTR)1ULL << core);
    }
}

void host_use_single_core(int core) {
    g_single_core.store(core, std::memory_order_relaxed);
    if (core >= 0) {
        apply_affinity(GetCurrentThread());
    }
}

HostThread *host_thread_self(void) {
    return g_self_thread;
}

static DWORD WINAPI win32_thread_trampoline(LPVOID param) {
    HostThread *t = static_cast<HostThread *>(param);
    g_self_thread = t;
    t->win_tid = GetCurrentThreadId();
    apply_affinity(GetCurrentThread());
    t->fn(t->arg);
    return 0;
}

static HostThread *alloc_host_thread(void) {
    HostThread *t = new HostThread();
    InitializeCriticalSection(&t->cs);
    InitializeConditionVariable(&t->cv);
    return t;
}

HostThread *host_thread_start(void (*fn)(void *), void *arg, size_t stack_bytes) {
    HostThread *t = alloc_host_thread();
    t->fn = fn;
    t->arg = arg;
    SIZE_T stack = stack_bytes ? static_cast<SIZE_T>(stack_bytes) : (8ULL << 20);
    t->handle = CreateThread(nullptr, stack, win32_thread_trampoline, t, STACK_SIZE_PARAM_IS_A_RESERVATION, &t->win_tid);
    if (!t->handle) {
        rt_fatal("CreateThread failed (err=%lu)", GetLastError());
    }
    return t;
}

HostThread *host_thread_adopt(void) {
    HostThread *t = alloc_host_thread();
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    t->win_tid = GetCurrentThreadId();
    g_self_thread = t;
    apply_affinity(GetCurrentThread());
    return t;
}

[[noreturn]] void host_thread_exit(void) {
    ExitThread(0);
}

void host_thread_pause(HostThread *t) {
    if (!t) return;
    EnterCriticalSection(&t->cs);
    if (t == g_self_thread) {
        while (t->wakes <= 0) {
            SleepConditionVariableCS(&t->cv, &t->cs, INFINITE);
        }
        t->wakes--;
        LeaveCriticalSection(&t->cs);
        return;
    }
    if (t->wakes > 0) {
        t->wakes--;
        LeaveCriticalSection(&t->cs);
        return;
    }
    t->remote_paused = 1;
    HANDLE h = t->handle;
    LeaveCriticalSection(&t->cs);
    if (h) SuspendThread(h);
}

void host_thread_resume(HostThread *t) {
    if (!t) return;
    EnterCriticalSection(&t->cs);
    if (t->remote_paused) {
        t->remote_paused = 0;
        HANDLE h = t->handle;
        LeaveCriticalSection(&t->cs);
        if (h) ResumeThread(h);
        return;
    }
    t->wakes++;
    WakeConditionVariable(&t->cv);
    LeaveCriticalSection(&t->cs);
}

void *host_arena_reserve(void) {
    constexpr SIZE_T kFourGiB = 1ULL << 32;
    void *p = VirtualAlloc(nullptr, kFourGiB, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) {
        rt_fatal("VirtualAlloc(4 GiB MEM_RESERVE) failed (err=%lu)", GetLastError());
    }
    g_arena_base = static_cast<uint8_t *>(p);
    return g_arena_base;
}

void host_arena_commit(uint32_t va, uint32_t len) {
    if (!len) return;
    uint32_t lo = va & ~0xFFFu;
    uint64_t hi = (static_cast<uint64_t>(va) + len + 0xFFFu) & ~0xFFFULL;
    if (hi > (1ULL << 32)) hi = 1ULL << 32;
    SIZE_T bytes = static_cast<SIZE_T>(hi - lo);
    void *res = VirtualAlloc(g_arena_base + lo, bytes, MEM_COMMIT, PAGE_READWRITE);
    if (!res) {
        rt_fatal("VirtualAlloc(MEM_COMMIT va=%08X len=%X) failed (err=%lu)", lo, (unsigned)bytes, GetLastError());
    }
}

void host_backtrace(FILE *out) {
    if (!out) return;
    void *frames[32];
    USHORT n = CaptureStackBackTrace(1, 32, frames, nullptr);
    HANDLE proc = GetCurrentProcess();
    static bool sym_init = false;
    if (!sym_init) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        SymInitialize(proc, nullptr, TRUE);
        sym_init = true;
    }
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = reinterpret_cast<SYMBOL_INFO *>(buf);
    sym->MaxNameLen = 255;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);

    fprintf(out, "host stack trace (%u frames):\n", n);
    for (USHORT i = 0; i < n; i++) {
        DWORD64 addr = reinterpret_cast<DWORD64>(frames[i]);
        DWORD64 disp = 0;
        if (SymFromAddr(proc, addr, &disp, sym)) {
            fprintf(out, "  [%2u] %s + 0x%llX (0x%llX)\n", i, sym->Name, (unsigned long long)disp, (unsigned long long)addr);
        } else {
            fprintf(out, "  [%2u] 0x%llX\n", i, (unsigned long long)addr);
        }
    }
}

static LONG CALLBACK veh_handler(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == 0x406D1388u || code == DBG_PRINTEXCEPTION_C || code == DBG_PRINTEXCEPTION_WIDE_C ||
        code == 0xE06D7363u || code == EXCEPTION_BREAKPOINT || code == EXCEPTION_SINGLE_STEP) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_PRIV_INSTRUCTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (g_in_crash.exchange(true)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    uintptr_t fault = 0;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        fault = static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]);
    }
    void *rip = reinterpret_cast<void *>(ep->ContextRecord->Rip);
    if (g_crash_cb) {
        g_crash_cb(fault, static_cast<uint32_t>(code), rip);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void host_crash_handlers(void (*on_crash)(uintptr_t fault_addr, uint32_t exc_code, void *rip)) {
    g_crash_cb = on_crash;
    AddVectoredExceptionHandler(1, veh_handler);
}
