#include "rt.h"
#include "../game/game_config.h"

#include <windows.h>
#include <cstdarg>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

Sh3Config g_sh3_config;

extern "C" {
ptrdiff_t g_xbox_mem_offset = 0;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;
int g_force_return = 0;

RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0, g_ebp = 0;
RECOMP_TLS uint32_t g_fs_base = 0, g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8] = {};
RECOMP_TLS int g_fp_top = 0, g_fp_cmp = 0, g_df = 0;
RECOMP_TLS uint16_t g_fp_control_word = 0x027Fu, g_fp_cc = 0;
RECOMP_TLS RecompXmm g_xmm0 = {}, g_xmm1 = {}, g_xmm2 = {}, g_xmm3 = {};
RECOMP_TLS RecompXmm g_xmm4 = {}, g_xmm5 = {}, g_xmm6 = {}, g_xmm7 = {};
RECOMP_TLS RecompMmx g_mm0 = {}, g_mm1 = {}, g_mm2 = {}, g_mm3 = {};
RECOMP_TLS RecompMmx g_mm4 = {}, g_mm5 = {}, g_mm6 = {}, g_mm7 = {};
RECOMP_TLS volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE] = {};
RECOMP_TLS volatile uint32_t g_icall_trace_idx = 0;
RECOMP_TLS volatile uint64_t g_icall_count = 0;
}

int rt_frame = 0;
int rt_trace = 0;
char rt_game_dir[512] = "S:\\game";
uint32_t rt_res_w = 1280;
uint32_t rt_res_h = 720;

static std::mutex g_log_mx;
static FILE *g_log_file = nullptr;
static char g_log_ring[16384];
static size_t g_log_ring_len = 0;

void rt_log(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= static_cast<int>(sizeof(line) - 2)) n = static_cast<int>(sizeof(line) - 2);
    line[n++] = '\n';
    line[n] = '\0';

    std::lock_guard<std::mutex> lock(g_log_mx);
    fputs(line, stderr);
    fflush(stderr);
    if (!g_log_file) {
        g_log_file = fopen("sh3de.log", "w");
    }
    if (g_log_file) {
        fputs(line, g_log_file);
        fflush(g_log_file);
    }
    if (static_cast<size_t>(n) + g_log_ring_len >= sizeof(g_log_ring) - 1) {
        size_t keep = sizeof(g_log_ring) / 2;
        if (g_log_ring_len > keep) {
            memmove(g_log_ring, g_log_ring + (g_log_ring_len - keep), keep);
            g_log_ring_len = keep;
        } else {
            g_log_ring_len = 0;
        }
    }
    memcpy(g_log_ring + g_log_ring_len, line, static_cast<size_t>(n));
    g_log_ring_len += static_cast<size_t>(n);
    g_log_ring[g_log_ring_len] = '\0';
}

const char *rt_recent_logs(void) {
    return g_log_ring;
}

static void dump_icall_trace(FILE *f) {
    fprintf(f, "last indirect calls:");
    for (int i = 0; i < ICALL_TRACE_SIZE; i++) {
        fprintf(f, " %08X", g_icall_trace[(g_icall_trace_idx + i) & (ICALL_TRACE_SIZE - 1)]);
    }
    fprintf(f, "\nregs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X esp=%08X ebp=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp, g_ebp);
}

static void dump_guest_stack(FILE *f) {
    fprintf(f, "guest stack code addresses:");
    if (g_esp >= 0x10000u && g_esp < 0xF0000000u) {
        for (uint32_t a = g_esp, n = 0; n < 24 && a < g_esp + 0x2000u; a += 4) {
            uint32_t v = MEM32(a);
            if (v >= g_xbox_code_lo && v < g_xbox_code_hi) {
                fprintf(f, " %08X", v);
                n++;
            }
        }
    }
    fputc('\n', f);
}

void rt_dump_thread(FILE *out) {
    dump_icall_trace(out);
    dump_guest_stack(out);
    host_backtrace(out);
}

[[noreturn]] void rt_fatal(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    FILE *crash = fopen("sh3-crash.log", "w");
    FILE *outs[2] = {stderr, crash};
    for (int i = 0; i < 2; i++) {
        if (!outs[i]) continue;
        fprintf(outs[i], "FATAL: %s\n", msg);
        dump_icall_trace(outs[i]);
        dump_guest_stack(outs[i]);
        host_backtrace(outs[i]);
        fflush(outs[i]);
    }
    if (crash) fclose(crash);
    TerminateProcess(GetCurrentProcess(), 1);
    std::abort();
}

static void on_crash(uintptr_t fault_addr, uint32_t exc_code, void *rip) {
    uintptr_t base = static_cast<uintptr_t>(g_xbox_mem_offset);
    if (fault_addr >= base && fault_addr - base < 0x100000000ULL) {
        rt_fatal("exception 0x%08X at RIP=%p accessing guest VA 0x%08X",
                 exc_code, rip, static_cast<uint32_t>(fault_addr - base));
    }
    rt_fatal("exception 0x%08X at RIP=%p fault=%p", exc_code, rip, reinterpret_cast<void *>(fault_addr));
}

static std::unordered_map<std::string, recomp_func_t> &bridge_map(void) {
    static std::unordered_map<std::string, recomp_func_t> map;
    return map;
}

void rt_register_bridge(const char *name, void (*fn)(void)) {
    bridge_map()[name] = fn;
}

recomp_func_t rt_find_bridge(const char *name) {
    auto &m = bridge_map();
    auto it = m.find(name);
    return (it != m.end()) ? it->second : nullptr;
}

static constexpr uint32_t HEAP_LO = 0x10000000u;
static constexpr uint32_t HEAP_HI = 0xF0000000u;
static constexpr uint32_t HOSTFN_BASE = 0xFE000000u;
static constexpr uint32_t HOSTFN_STRIDE = 16u;
static constexpr uint32_t BLOCK_MAGIC = 0x53483348u;
static constexpr uint32_t HEAP_COMMIT_STEP = 16u << 20;
static constexpr uint32_t QUARANTINE_BYTES = 64u << 20;
static constexpr uint32_t QUARANTINE_SLOTS = 4096u;

struct BlockHdr {
    uint32_t cls;
    uint32_t req;
    uint32_t magic;
    uint32_t next_free;
};

static std::mutex g_heap_mx;
static uint32_t g_heap_top = HEAP_LO;
static uint32_t g_heap_committed = HEAP_LO;
static uint32_t g_free_head[33] = {};
static uint32_t g_quarantine[QUARANTINE_SLOTS] = {};
static uint32_t g_q_head = 0, g_q_count = 0, g_q_bytes = 0;

uint32_t galloc(uint32_t size) {
    uint32_t cls = 5;
    while ((1ULL << cls) < static_cast<uint64_t>(size) + sizeof(BlockHdr)) cls++;

    uint32_t blk = 0;
    {
        std::lock_guard<std::mutex> lock(g_heap_mx);
        if (g_free_head[cls]) {
            blk = g_free_head[cls];
            g_free_head[cls] = static_cast<BlockHdr *>(GPTR(blk))->next_free;
        } else {
            if (static_cast<uint64_t>(g_heap_top) + (1ULL << cls) > HEAP_HI) {
                rt_fatal("guest heap exhausted allocating %u bytes", size);
            }
            blk = g_heap_top;
            g_heap_top += 1u << cls;
            if (g_heap_top > g_heap_committed) {
                uint32_t to = (g_heap_top + HEAP_COMMIT_STEP - 1u) & ~(HEAP_COMMIT_STEP - 1u);
                if (to > HEAP_HI) to = HEAP_HI;
                host_arena_commit(g_heap_committed, to - g_heap_committed);
                g_heap_committed = to;
            }
        }
    }
    BlockHdr *h = static_cast<BlockHdr *>(GPTR(blk));
    h->cls = cls;
    h->req = size;
    h->magic = BLOCK_MAGIC;
    h->next_free = 0;
    if (size) memset(h + 1, 0, size);
    return blk + static_cast<uint32_t>(sizeof(BlockHdr));
}

static BlockHdr *block_hdr(uint32_t va) {
    if (va < HEAP_LO + sizeof(BlockHdr)) {
        rt_fatal("bad guest heap pointer 0x%08X", va);
    }
    BlockHdr *h = static_cast<BlockHdr *>(GPTR(va - static_cast<uint32_t>(sizeof(BlockHdr))));
    if (h->magic != BLOCK_MAGIC) {
        rt_fatal("corrupt/double-free guest heap pointer 0x%08X (magic=%08X)", va, h->magic);
    }
    return h;
}

static void release_block_locked(uint32_t blk) {
    BlockHdr *h = static_cast<BlockHdr *>(GPTR(blk));
    h->next_free = g_free_head[h->cls];
    g_free_head[h->cls] = blk;
}

void gfree(uint32_t va) {
    if (!va) return;
    BlockHdr *h = block_hdr(va);
    uint32_t blk = va - static_cast<uint32_t>(sizeof(BlockHdr));
    uint32_t sz = 1u << h->cls;
    std::lock_guard<std::mutex> lock(g_heap_mx);
    h->magic = 0;
    while (g_q_count && (g_q_count == QUARANTINE_SLOTS || g_q_bytes + sz > QUARANTINE_BYTES)) {
        uint32_t old = g_quarantine[g_q_head];
        g_q_head = (g_q_head + 1u) % QUARANTINE_SLOTS;
        g_q_count--;
        g_q_bytes -= 1u << static_cast<BlockHdr *>(GPTR(old))->cls;
        release_block_locked(old);
    }
    if (g_q_bytes + sz > QUARANTINE_BYTES) {
        release_block_locked(blk);
    } else {
        g_quarantine[(g_q_head + g_q_count++) % QUARANTINE_SLOTS] = blk;
        g_q_bytes += sz;
    }
}

uint32_t gsize(uint32_t va) {
    return block_hdr(va)->req;
}

uint32_t rt_heap_used(void) {
    return g_heap_top - HEAP_LO;
}

uint32_t grealloc(uint32_t va, uint32_t size) {
    if (!va) return galloc(size);
    BlockHdr *h = block_hdr(va);
    if (static_cast<uint64_t>(size) + sizeof(BlockHdr) <= (1ULL << h->cls)) {
        if (size > h->req) {
            memset(static_cast<uint8_t *>(GPTR(va)) + h->req, 0, size - h->req);
        }
        h->req = size;
        return va;
    }
    uint32_t nva = galloc(size);
    memcpy(GPTR(nva), GPTR(va), h->req);
    gfree(va);
    return nva;
}

uint32_t gstrdup(const char *s) {
    size_t len = strlen(s) + 1;
    uint32_t va = galloc(static_cast<uint32_t>(len));
    memcpy(GPTR(va), s, len);
    return va;
}

struct HostFn {
    const char *name;
    recomp_func_t fn;
};
static HostFn g_hostfns[8192];
static std::atomic<uint32_t> g_n_hostfns{0};

uint32_t rt_host_fn(const char *name, void (*fn)(void)) {
    uint32_t idx = g_n_hostfns.fetch_add(1, std::memory_order_relaxed);
    if (idx >= 8192u) rt_fatal("host function table full");
    g_hostfns[idx] = {name, fn};
    return HOSTFN_BASE + HOSTFN_STRIDE * idx;
}

uint32_t com_vtable(const ComEntry *entries, int count) {
    uint32_t vt = galloc(4u * static_cast<uint32_t>(count));
    for (int i = 0; i < count; i++) {
        MEM32(vt + 4u * static_cast<uint32_t>(i)) = rt_host_fn(entries[i].name, entries[i].fn);
    }
    return vt;
}

uint32_t com_new(uint32_t vtable, uint32_t size) {
    uint32_t o = galloc(size);
    MEM32(o) = vtable;
    return o;
}

extern "C" {

recomp_func_t recomp_lookup_kernel(uint32_t va) {
    if (va < HOSTFN_BASE) return nullptr;
    uint32_t i = (va - HOSTFN_BASE) / HOSTFN_STRIDE;
    if (i >= g_n_hostfns.load(std::memory_order_relaxed)) return nullptr;
    if (!g_hostfns[i].fn) {
        rt_fatal("unimplemented import/COM method: %s (caller=0x%08X)", g_hostfns[i].name, MEM32(g_esp));
    }
    if (rt_trace) {
        rt_log("[%x] %s(%08X, %08X, %08X, %08X) <- %08X",
               g_fs_base ? MEM32(g_fs_base + 0x24) : 0u,
               g_hostfns[i].name,
               MEM32(g_esp + 4), MEM32(g_esp + 8), MEM32(g_esp + 12), MEM32(g_esp + 16),
               MEM32(g_esp));
    }
    return g_hostfns[i].fn;
}

static constexpr int JMP_SLOTS = 32;
struct JmpSlot {
    uint32_t buf_va;
    jmp_buf native;
};
static thread_local JmpSlot g_jmp_slots[JMP_SLOTS];
static thread_local int g_jmp_used = 0;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va) {
    for (int i = 0; i < g_jmp_used; i++) {
        if (g_jmp_slots[i].buf_va == buf_va) {
            g_jmp_used = i + 1;
            return &g_jmp_slots[i].native;
        }
    }
    if (g_jmp_used == JMP_SLOTS) g_jmp_used--;
    g_jmp_slots[g_jmp_used].buf_va = buf_va;
    return &g_jmp_slots[g_jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value) {
    for (int i = g_jmp_used - 1; i >= 0; i--) {
        if (g_jmp_slots[i].buf_va != buf_va) continue;
        g_ebx = MEM32(buf_va + 4);
        g_edi = MEM32(buf_va + 8);
        g_esi = MEM32(buf_va + 12);
        g_esp = MEM32(buf_va + 16) + 4;
        g_seh_ebp = g_ebp = MEM32(buf_va);
        MEM32(g_fs_base) = MEM32(buf_va + 24);
        g_jmp_used = i + 1;
        longjmp(g_jmp_slots[i].native, value ? static_cast<int>(value) : 1);
    }
    return 0;
}

void recomp_icall_fail_log(uint32_t va) {
    rt_fatal("indirect call to untranslated address 0x%08X (ret=0x%08X)", va, MEM32(g_esp));
}

void recomp_icall_not_code_log(uint32_t va) {
    rt_fatal("indirect call to non-code address 0x%08X (ret=0x%08X)", va, MEM32(g_esp));
}

void recomp_unimpl(const char *text, uint32_t va) {
    static std::atomic<int> count{0};
    if (count.fetch_add(1) < 64) {
        rt_log("unimplemented instruction '%s' at 0x%08X", text, va);
    }
}

void recomp_debug_service(uint32_t service, uint32_t arg_va) {
    rt_log("recomp_debug_service(%u, 0x%08X)", service, arg_va);
}

void recomp_cpuid(void) {
    uint32_t leaf = g_eax;
    g_eax = g_ebx = g_ecx = g_edx = 0;
    if (leaf == 0) {
        g_eax = 1;
        g_ebx = 0x756E6547u;
        g_edx = 0x49656E69u;
        g_ecx = 0x6C65746Eu;
    } else if (leaf == 1) {
        g_eax = 0x00000683u;
        g_edx = 0x00008111u;
    } else if (leaf == 0x80000000u) {
        g_eax = 0x80000000u;
    }
}

uint64_t xbox_ReadTimeStampCounter(void) {
    LARGE_INTEGER qpc, freq;
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    return static_cast<uint64_t>((static_cast<double>(qpc.QuadPart) / static_cast<double>(freq.QuadPart)) * 733333333.0);
}

void recomp_trace_enter(const char *, uint32_t) {}
void recomp_trace_exit(const char *, uint32_t) {}
void recomp_trace_esp(const char *, const char *) {}

}

recomp_func_t rt_resolve(uint32_t va) {
    recomp_func_t fn = recomp_lookup_manual(va);
    if (!fn) fn = recomp_lookup(va);
    if (!fn) fn = recomp_lookup_kernel(va);
    if (!fn) rt_fatal("no code at guest address 0x%08X", va);
    return fn;
}

uint32_t guest_call(uint32_t va, int nargs, const uint32_t *args, int stdcall) {
    recomp_func_t fn = rt_resolve(va);
    for (int i = nargs - 1; i >= 0; i--) {
        PUSH32(g_esp, args[i]);
    }
    PUSH32(g_esp, 0xFFFFFFF0u);
    fn();
    if (!stdcall) g_esp += 4u * static_cast<uint32_t>(nargs);
    return g_eax;
}

static uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static uint32_t load_pe_image(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) rt_fatal("cannot open %s (cwd=%s)", path, rt_game_dir);
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    if (fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        rt_fatal("failed to read %s", path);
    }
    fclose(f);

    const uint8_t *d = buf.data();
    const uint8_t *pe = d + rd32(d + 0x3C);
    const uint8_t *opt = pe + 24;
    uint32_t base = rd32(opt + 28);
    uint32_t entry = base + rd32(opt + 16);
    uint32_t size_image = rd32(opt + 56);

    host_arena_commit(base, size_image);
    memcpy(GPTR(base), d, 0x1000);

    uint16_t nsec = static_cast<uint16_t>(pe[6] | (pe[7] << 8));
    uint16_t optsz = static_cast<uint16_t>(pe[20] | (pe[21] << 8));
    const uint8_t *sec = opt + optsz;
    for (uint16_t i = 0; i < nsec; i++, sec += 40) {
        uint32_t vs = rd32(sec + 8);
        uint32_t va = base + rd32(sec + 12);
        uint32_t rs = rd32(sec + 16);
        uint32_t ro = rd32(sec + 20);
        uint32_t copy_n = rs < vs ? rs : vs;
        if (copy_n) memcpy(GPTR(va), d + ro, copy_n);
        if (memcmp(sec, ".text", 6) == 0) {
            g_xbox_code_lo = va;
            g_xbox_code_hi = va + vs;
        }
    }

    uint32_t imp_rva = MEM32(base + MEM32(base + 0x3C) + 24 + 104);
    uint32_t total_imp = 0, missing_imp = 0;
    for (uint32_t desc = base + imp_rva; MEM32(desc + 12); desc += 20) {
        const char *dll = GSTR(base + MEM32(desc + 12));
        uint32_t ilt = base + (MEM32(desc) ? MEM32(desc) : MEM32(desc + 16));
        uint32_t iat = base + MEM32(desc + 16);
        for (; MEM32(ilt); ilt += 4, iat += 4) {
            uint32_t e = MEM32(ilt);
            char name[128];
            if (e & 0x80000000u) {
                snprintf(name, sizeof(name), "%.*s#%u", static_cast<int>(strcspn(dll, ".")), dll, e & 0xFFFFu);
            } else {
                snprintf(name, sizeof(name), "%s", GSTR(base + e + 2));
            }
            recomp_func_t fn = rt_find_bridge(name);
            total_imp++;
            if (!fn) {
                missing_imp++;
                rt_log("  [iat] unbridged import: %s!%s (slot 0x%08X)", dll, name, iat);
            }
            MEM32(iat) = rt_host_fn(_strdup(name), fn);
        }
    }
    rt_log("Loaded %s: base=0x%08X entry=0x%08X code=[0x%08X..0x%08X] imports=%u (missing=%u)",
           path, base, entry, g_xbox_code_lo, g_xbox_code_hi, total_imp, missing_imp);
    return entry;
}

void sh3_apply_modern_preset(bool enable) {
    g_sh3_config.modern_mode = enable;
}

void sh3_reset_default_keybinds(void) {
    g_sh3_config.key_forward    = 0x11u;
    g_sh3_config.key_backward   = 0x1Fu;
    g_sh3_config.key_left       = 0x1Eu;
    g_sh3_config.key_right      = 0x20u;
    g_sh3_config.key_aim        = kBindMouseRMB;
    g_sh3_config.key_fire       = kBindMouseLMB;
    g_sh3_config.key_interact   = 0x12u;
    g_sh3_config.key_flashlight = 0x21u;
    g_sh3_config.key_inventory  = 0x0Fu;
    g_sh3_config.key_reload     = 0x13u;
    g_sh3_config.key_run        = 0x2Au;
    g_sh3_config.key_map        = 0x32u;
    g_sh3_config.key_free_look  = 0x38u;
    g_sh3_config.key_quicksave  = 0x3Fu;
    g_sh3_config.key_quickload  = 0x43u;
}

void sh3_reset_default_pad_binds(void) {
    g_sh3_config.pad_aim        = PAD_LT;
    g_sh3_config.pad_fire       = PAD_RT;
    g_sh3_config.pad_interact   = PAD_SOUTH;
    g_sh3_config.pad_run        = PAD_L3;
    g_sh3_config.pad_reload     = PAD_WEST;
    g_sh3_config.pad_flashlight = PAD_RB;
    g_sh3_config.pad_inventory  = PAD_NORTH;
    g_sh3_config.pad_map        = PAD_BACK;
    g_sh3_config.pad_pause      = PAD_START;
    g_sh3_config.pad_free_look  = PAD_R3;
    g_sh3_config.pad_cancel     = PAD_EAST;
}

static char g_active_ini_name[64] = "sh3_definitive.ini";

static void build_config_path(char *out, size_t cap, const char *filename) {
    if (rt_game_dir[0] != '\0') {
        snprintf(out, cap, "%s\\%s", rt_game_dir, filename);
    } else {
        snprintf(out, cap, "%s", filename);
    }
}

void sh3_save_config(void) {
    char cfg_path[MAX_PATH];
    build_config_path(cfg_path, sizeof(cfg_path), g_active_ini_name);
    FILE *f = fopen(cfg_path, "w");
    if (!f) return;
    static const char *kModeNames[3] = {"windowed", "borderless", "fullscreen"};
    int sm = g_sh3_config.screen_mode;
    if (sm < 0 || sm > 2) sm = SCREEN_BORDERLESS;
    fprintf(f, "resolution=%ux%u\n", g_sh3_config.default_game_w, g_sh3_config.default_game_h);
    uint32_t save_rw = g_sh3_config.user_render_res_w ? g_sh3_config.user_render_res_w : g_sh3_config.render_res_w;
    uint32_t save_rh = g_sh3_config.user_render_res_h ? g_sh3_config.user_render_res_h : g_sh3_config.render_res_h;
    fprintf(f, "render_resolution=%ux%u\n", save_rw, save_rh);
    fprintf(f, "screen_mode=%s\n", kModeNames[sm]);
    fprintf(f, "vsync=%d\n", g_sh3_config.vsync ? 1 : 0);
    fprintf(f, "fps_cap=%d\n", g_sh3_config.fps_cap);
    fprintf(f, "widescreen_fix=%d\n", g_sh3_config.widescreen_fix ? 1 : 0);
    fprintf(f, "modern_ui_widescreen=%d\n", g_sh3_config.modern_ui_widescreen ? 1 : 0);
    fprintf(f, "stretch_fill=%d\n", g_sh3_config.widescreen_override ? 1 : 0);
    fprintf(f, "overlay=0\n");
    fprintf(f, "modern_mode=%d\n", g_sh3_config.modern_mode ? 1 : 0);
    fprintf(f, "camera_mode=%d\n", g_sh3_config.camera_mode);
    fprintf(f, "free_aim=%d\n", g_sh3_config.free_aim ? 1 : 0);
    fprintf(f, "modern_hud=%d\n", g_sh3_config.modern_hud ? 1 : 0);
    fprintf(f, "mouse_sensitivity=%.3f\n", g_sh3_config.mouse_sensitivity);
    fprintf(f, "controller_sensitivity=%.3f\n", g_sh3_config.controller_sensitivity);
    fprintf(f, "invert_y=%d\n", g_sh3_config.invert_y ? 1 : 0);
    fprintf(f, "fov_ots=%.1f\n", g_sh3_config.fov_ots);
    fprintf(f, "fov_aim=%.1f\n", g_sh3_config.fov_aim);
    fprintf(f, "dx12_aniso_16x=%d\n", g_sh3_config.dx12_aniso_16x ? 1 : 0);
    fprintf(f, "dx12_postprocess=%d\n", g_sh3_config.dx12_postprocess ? 1 : 0);
    fprintf(f, "dx12_exposure=%.3f\n", g_sh3_config.dx12_exposure);
    fprintf(f, "dx12_contrast=%.3f\n", g_sh3_config.dx12_contrast);
    fprintf(f, "dx12_saturation=%.3f\n", g_sh3_config.dx12_saturation);
    fprintf(f, "dx12_sharpen=%.3f\n", g_sh3_config.dx12_sharpen);
    fprintf(f, "dx12_vignette=%.3f\n", g_sh3_config.dx12_vignette);
    fprintf(f, "dx12_flashlight_boost=%.3f\n", g_sh3_config.dx12_flashlight_boost);
    fprintf(f, "dx12_gamma=%.3f\n", g_sh3_config.dx12_gamma);
    fprintf(f, "dx12_mvec_enable=%d\n", g_sh3_config.dx12_mvec_enable ? 1 : 0);
    fprintf(f, "dx12_upscaler=%d\n", g_sh3_config.dx12_upscaler);
    fprintf(f, "dx12_upscale_quality=%d\n", g_sh3_config.dx12_upscale_quality);
    fprintf(f, "dx12_frame_gen=%d\n", g_sh3_config.dx12_frame_gen ? 1 : 0);
    fprintf(f, "dx12_fg_backend=%d\n", g_sh3_config.dx12_fg_backend);
    fprintf(f, "dx12_reflex=%d\n", g_sh3_config.dx12_reflex);
    fprintf(f, "dx12_aa_mode=%d\n", g_sh3_config.dx12_aa_mode);
    fprintf(f, "dx12_rt_shadows=%d\n", g_sh3_config.dx12_rt_shadows ? 1 : 0);
    fprintf(f, "dx12_rt_ao=%d\n", g_sh3_config.dx12_rt_ao ? 1 : 0);
    fprintf(f, "dx12_rt_reflections=%d\n", g_sh3_config.dx12_rt_reflections ? 1 : 0);
    fprintf(f, "dx12_rt_pathtracing=%d\n", g_sh3_config.dx12_rt_pathtracing ? 1 : 0);
    fprintf(f, "dx12_rt_shadow_strength=%.3f\n", g_sh3_config.dx12_rt_shadow_strength);
    fprintf(f, "dx12_rt_ao_strength=%.3f\n", g_sh3_config.dx12_rt_ao_strength);
    fprintf(f, "dx12_rt_refl_strength=%.3f\n", g_sh3_config.dx12_rt_refl_strength);
    fprintf(f, "master_volume=%.3f\n", g_sh3_config.master_volume);
    fprintf(f, "control_scheme=%d\n", g_sh3_config.control_scheme);
    fprintf(f, "button_prompts=%d\n", g_sh3_config.button_prompts);
    fprintf(f, "key_forward=%u\n", static_cast<unsigned>(g_sh3_config.key_forward));
    fprintf(f, "key_backward=%u\n", static_cast<unsigned>(g_sh3_config.key_backward));
    fprintf(f, "key_left=%u\n", static_cast<unsigned>(g_sh3_config.key_left));
    fprintf(f, "key_right=%u\n", static_cast<unsigned>(g_sh3_config.key_right));
    fprintf(f, "key_aim=%u\n", static_cast<unsigned>(g_sh3_config.key_aim));
    fprintf(f, "key_fire=%u\n", static_cast<unsigned>(g_sh3_config.key_fire));
    fprintf(f, "key_interact=%u\n", static_cast<unsigned>(g_sh3_config.key_interact));
    fprintf(f, "key_flashlight=%u\n", static_cast<unsigned>(g_sh3_config.key_flashlight));
    fprintf(f, "key_inventory=%u\n", static_cast<unsigned>(g_sh3_config.key_inventory));
    fprintf(f, "key_reload=%u\n", static_cast<unsigned>(g_sh3_config.key_reload));
    fprintf(f, "key_run=%u\n", static_cast<unsigned>(g_sh3_config.key_run));
    fprintf(f, "key_map=%u\n", static_cast<unsigned>(g_sh3_config.key_map));
    fprintf(f, "key_free_look=%u\n", static_cast<unsigned>(g_sh3_config.key_free_look));
    fprintf(f, "key_quicksave=%u\n", static_cast<unsigned>(g_sh3_config.key_quicksave));
    fprintf(f, "key_quickload=%u\n", static_cast<unsigned>(g_sh3_config.key_quickload));
    fprintf(f, "pad_aim=%u\n", static_cast<unsigned>(g_sh3_config.pad_aim));
    fprintf(f, "pad_fire=%u\n", static_cast<unsigned>(g_sh3_config.pad_fire));
    fprintf(f, "pad_interact=%u\n", static_cast<unsigned>(g_sh3_config.pad_interact));
    fprintf(f, "pad_run=%u\n", static_cast<unsigned>(g_sh3_config.pad_run));
    fprintf(f, "pad_reload=%u\n", static_cast<unsigned>(g_sh3_config.pad_reload));
    fprintf(f, "pad_flashlight=%u\n", static_cast<unsigned>(g_sh3_config.pad_flashlight));
    fprintf(f, "pad_inventory=%u\n", static_cast<unsigned>(g_sh3_config.pad_inventory));
    fprintf(f, "pad_map=%u\n", static_cast<unsigned>(g_sh3_config.pad_map));
    fprintf(f, "pad_pause=%u\n", static_cast<unsigned>(g_sh3_config.pad_pause));
    fprintf(f, "pad_free_look=%u\n", static_cast<unsigned>(g_sh3_config.pad_free_look));
    fprintf(f, "pad_cancel=%u\n", static_cast<unsigned>(g_sh3_config.pad_cancel));
    if (g_sh3_config.sh3_shadows >= 0)       fprintf(f, "shadows=%d\n", g_sh3_config.sh3_shadows);
    if (g_sh3_config.sh3_lens_flare >= 0)    fprintf(f, "lens_flare=%d\n", g_sh3_config.sh3_lens_flare);
    if (g_sh3_config.sh3_noise_effect >= 0)  fprintf(f, "noise_effect=%d\n", g_sh3_config.sh3_noise_effect);
    if (g_sh3_config.sh3_music_volume >= 0)  fprintf(f, "music_volume=%d\n", g_sh3_config.sh3_music_volume);
    if (g_sh3_config.sh3_sfx_volume >= 0)    fprintf(f, "sfx_volume=%d\n", g_sh3_config.sh3_sfx_volume);
    if (g_sh3_config.sh3_sound_output >= 0)  fprintf(f, "sound_output=%d\n", g_sh3_config.sh3_sound_output);
    if (g_sh3_config.sh3_vibration >= 0)     fprintf(f, "vibration=%d\n", g_sh3_config.sh3_vibration);
    if (g_sh3_config.sh3_subtitles >= 0)     fprintf(f, "subtitles=%d\n", g_sh3_config.sh3_subtitles);
    if (g_sh3_config.sh3_language >= 0)      fprintf(f, "language=%d\n", g_sh3_config.sh3_language);
    if (g_sh3_config.sh3_blood_color >= 0)   fprintf(f, "blood_color=%d\n", g_sh3_config.sh3_blood_color);
    if (g_sh3_config.sh3_blood_volume >= 0)  fprintf(f, "blood_volume=%d\n", g_sh3_config.sh3_blood_volume);
    if (g_sh3_config.sh3_walk_run >= 0)      fprintf(f, "walk_run=%d\n", g_sh3_config.sh3_walk_run);
    if (g_sh3_config.sh3_map_zoom >= 0)      fprintf(f, "map_zoom=%d\n", g_sh3_config.sh3_map_zoom);
    if (g_sh3_config.sh3_low_health >= 0)    fprintf(f, "low_health=%d\n", g_sh3_config.sh3_low_health);
    if (g_sh3_config.sh3_display_sharp >= 0) fprintf(f, "display_sharpness=%d\n", g_sh3_config.sh3_display_sharp);
    if (g_sh3_config.sh3_control_type >= 0)  fprintf(f, "control_type=%d\n", g_sh3_config.sh3_control_type);
    if (g_sh3_config.single_core_audio) fprintf(f, "cores=1\n");
    fflush(f);
    fclose(f);
}

static void read_ini(void) {
    uint32_t desk_w = 1920, desk_h = 1080;
    rt_query_desktop_res(&desk_w, &desk_h);
    rt_res_w = desk_w;
    rt_res_h = desk_h;
    g_sh3_config.default_game_w = desk_w;
    g_sh3_config.default_game_h = desk_h;
    g_sh3_config.window_w = (desk_w >= 1280) ? 1280 : desk_w;
    g_sh3_config.window_h = (desk_h >= 720) ? 720 : desk_h;
    g_sh3_config.render_res_w = 4096;
    g_sh3_config.render_res_h = 4096;
    g_sh3_config.user_render_res_w = 4096;
    g_sh3_config.user_render_res_h = 4096;
    g_sh3_config.screen_mode = SCREEN_BORDERLESS;

    char cfg_path[MAX_PATH];
    bool loaded_primary = false;
    build_config_path(cfg_path, sizeof(cfg_path), "sh3_definitive.ini");
    FILE *ini = fopen(cfg_path, "r");
    if (ini) {
        snprintf(g_active_ini_name, sizeof(g_active_ini_name), "sh3_definitive.ini");
        loaded_primary = true;
    } else {
        build_config_path(cfg_path, sizeof(cfg_path), "sh3de.ini");
        ini = fopen(cfg_path, "r");
        if (ini) {
            snprintf(g_active_ini_name, sizeof(g_active_ini_name), "sh3de.ini");
            loaded_primary = true;
        }
    }
    if (!ini) {
        build_config_path(cfg_path, sizeof(cfg_path), "sh3_recomp.ini");
        ini = fopen(cfg_path, "r");
        if (!ini) {
            build_config_path(cfg_path, sizeof(cfg_path), "sh3_remastered.ini");
            ini = fopen(cfg_path, "r");
        }
        if (!ini) {
            build_config_path(cfg_path, sizeof(cfg_path), "sh3.ini");
            ini = fopen(cfg_path, "r");
        }
    }
    char line[128], sval[64];
    unsigned a = 0, b = 0;
    while (ini && fgets(line, sizeof(line), ini)) {
        if (sscanf(line, " resolution = %ux%u", &a, &b) == 2 && a >= 640 && b >= 480 && a <= 3840 && b <= 2160) {
            rt_res_w = a;
            rt_res_h = b;
            g_sh3_config.default_game_w = a;
            g_sh3_config.default_game_h = b;
            if (a <= desk_w && b <= desk_h) {
                g_sh3_config.window_w = a;
                g_sh3_config.window_h = b;
            }
        }
        if (sscanf(line, " render_resolution = %ux%u", &a, &b) == 2 && a >= 256 && b >= 256 && a <= 4096 && b <= 4096) {
            g_sh3_config.render_res_w = a;
            g_sh3_config.render_res_h = b;
            g_sh3_config.user_render_res_w = a;
            g_sh3_config.user_render_res_h = b;
        }
        if (sscanf(line, " screen_mode = %63s", sval) == 1) {
            if (_stricmp(sval, "windowed") == 0 || strcmp(sval, "0") == 0) g_sh3_config.screen_mode = SCREEN_WINDOWED;
            else if (_stricmp(sval, "borderless") == 0 || strcmp(sval, "1") == 0) g_sh3_config.screen_mode = SCREEN_BORDERLESS;
            else if (_stricmp(sval, "fullscreen") == 0 || strcmp(sval, "2") == 0) g_sh3_config.screen_mode = SCREEN_FULLSCREEN;
        }
        if (sscanf(line, " vsync = %u", &a) == 1) g_sh3_config.vsync = (a != 0);
        if (sscanf(line, " fps_cap = %u", &a) == 1 && a <= 4) g_sh3_config.fps_cap = static_cast<int>(a);
        if (sscanf(line, " widescreen_fix = %u", &a) == 1) g_sh3_config.widescreen_fix = (a != 0);
        if (sscanf(line, " modern_ui_widescreen = %u", &a) == 1) g_sh3_config.modern_ui_widescreen = (a != 0);
        if (sscanf(line, " stretch_fill = %u", &a) == 1) g_sh3_config.widescreen_override = (a != 0);
        if (sscanf(line, " widescreen = %u", &a) == 1) g_sh3_config.widescreen_override = (a != 0);
        if (sscanf(line, " modern_mode = %u", &a) == 1) g_sh3_config.modern_mode = (a != 0);
        if (sscanf(line, " camera_mode = %u", &a) == 1) g_sh3_config.camera_mode = (a != 0) ? CAM_OTS : CAM_ORIGINAL;
        if (sscanf(line, " free_aim = %u", &a) == 1) g_sh3_config.free_aim = (a != 0);
        if (sscanf(line, " modern_hud = %u", &a) == 1) g_sh3_config.modern_hud = (a != 0);
        float fv = 0.0f;
        if (sscanf(line, " mouse_sensitivity = %f", &fv) == 1 && fv >= 0.1f && fv <= 5.0f) g_sh3_config.mouse_sensitivity = fv;
        if (sscanf(line, " controller_sensitivity = %f", &fv) == 1 && fv >= 0.1f && fv <= 5.0f) g_sh3_config.controller_sensitivity = fv;
        if (sscanf(line, " invert_y = %u", &a) == 1) g_sh3_config.invert_y = (a != 0);
        if (sscanf(line, " fov_ots = %f", &fv) == 1 && fv >= 45.0f && fv <= 110.0f) g_sh3_config.fov_ots = fv;
        if (sscanf(line, " fov_aim = %f", &fv) == 1 && fv >= 35.0f && fv <= 85.0f) g_sh3_config.fov_aim = fv;
        if (sscanf(line, " dx12_aniso_16x = %u", &a) == 1) g_sh3_config.dx12_aniso_16x = (a != 0);
        if (sscanf(line, " dx12_postprocess = %u", &a) == 1) g_sh3_config.dx12_postprocess = (a != 0);
        if (sscanf(line, " dx12_exposure = %f", &fv) == 1 && fv >= 0.5f && fv <= 2.0f) g_sh3_config.dx12_exposure = fv;
        if (sscanf(line, " dx12_contrast = %f", &fv) == 1 && fv >= 0.5f && fv <= 2.0f) g_sh3_config.dx12_contrast = fv;
        if (sscanf(line, " dx12_saturation = %f", &fv) == 1 && fv >= 0.0f && fv <= 2.0f) g_sh3_config.dx12_saturation = fv;
        if (sscanf(line, " dx12_sharpen = %f", &fv) == 1 && fv >= 0.0f && fv <= 1.0f) g_sh3_config.dx12_sharpen = fv;
        if (sscanf(line, " dx12_vignette = %f", &fv) == 1 && fv >= 0.0f && fv <= 1.0f) g_sh3_config.dx12_vignette = fv;
        if (sscanf(line, " dx12_flashlight_boost = %f", &fv) == 1 && fv >= 0.5f && fv <= 2.5f) g_sh3_config.dx12_flashlight_boost = fv;
        if (sscanf(line, " dx12_gamma = %f", &fv) == 1 && fv >= 0.5f && fv <= 2.0f) g_sh3_config.dx12_gamma = fv;
        if (sscanf(line, " dx12_mvec_enable = %u", &a) == 1) g_sh3_config.dx12_mvec_enable = (a != 0);
        if (sscanf(line, " dx12_upscaler = %u", &a) == 1 && a <= 3) g_sh3_config.dx12_upscaler = static_cast<int>(a);
        if (sscanf(line, " dx12_upscale_quality = %u", &a) == 1 && a <= 4) g_sh3_config.dx12_upscale_quality = static_cast<int>(a);
        if (sscanf(line, " dx12_frame_gen = %u", &a) == 1) g_sh3_config.dx12_frame_gen = (a != 0);
        if (sscanf(line, " dx12_fg_backend = %u", &a) == 1 && a <= 2) g_sh3_config.dx12_fg_backend = static_cast<int>(a);
        if (sscanf(line, " dx12_reflex = %u", &a) == 1 && a <= 2) g_sh3_config.dx12_reflex = static_cast<int>(a);
        if (sscanf(line, " dx12_aa_mode = %u", &a) == 1 && a <= 6) g_sh3_config.dx12_aa_mode = static_cast<int>(a);
        if (sscanf(line, " dx12_rt_shadows = %u", &a) == 1) g_sh3_config.dx12_rt_shadows = (a != 0);
        if (sscanf(line, " dx12_rt_ao = %u", &a) == 1) g_sh3_config.dx12_rt_ao = (a != 0);
        if (sscanf(line, " dx12_rt_reflections = %u", &a) == 1) g_sh3_config.dx12_rt_reflections = (a != 0);
        if (sscanf(line, " dx12_rt_pathtracing = %u", &a) == 1) g_sh3_config.dx12_rt_pathtracing = (a != 0);
        if (sscanf(line, " dx12_rt_shadow_strength = %f", &fv) == 1 && fv >= 0.0f && fv <= 1.0f) g_sh3_config.dx12_rt_shadow_strength = fv;
        if (sscanf(line, " dx12_rt_ao_strength = %f", &fv) == 1 && fv >= 0.0f && fv <= 1.0f) g_sh3_config.dx12_rt_ao_strength = fv;
        if (sscanf(line, " dx12_rt_refl_strength = %f", &fv) == 1 && fv >= 0.0f && fv <= 1.0f) g_sh3_config.dx12_rt_refl_strength = fv;
        if (sscanf(line, " master_volume = %f", &fv) == 1 && fv >= 0.0f && fv <= 1.0f) g_sh3_config.master_volume = fv;
        if (sscanf(line, " control_scheme = %u", &a) == 1 && a <= 2) g_sh3_config.control_scheme = static_cast<int>(a);
        if (sscanf(line, " button_prompts = %u", &a) == 1 && a <= 3) g_sh3_config.button_prompts = static_cast<int>(a);
        auto valid_kb = [](unsigned v) { return (v >= 2u && v <= 0xD3u) || (v >= kBindMouseLMB && v <= kBindMouseX2); };
        if (sscanf(line, " key_forward = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_forward = static_cast<uint8_t>(a);
        if (sscanf(line, " key_backward = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_backward = static_cast<uint8_t>(a);
        if (sscanf(line, " key_left = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_left = static_cast<uint8_t>(a);
        if (sscanf(line, " key_right = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_right = static_cast<uint8_t>(a);
        if (sscanf(line, " key_aim = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_aim = static_cast<uint8_t>(a);
        if (sscanf(line, " key_fire = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_fire = static_cast<uint8_t>(a);
        if (sscanf(line, " key_interact = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_interact = static_cast<uint8_t>(a);
        if (sscanf(line, " key_flashlight = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_flashlight = static_cast<uint8_t>(a);
        if (sscanf(line, " key_inventory = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_inventory = static_cast<uint8_t>(a);
        if (sscanf(line, " key_reload = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_reload = static_cast<uint8_t>(a);
        if (sscanf(line, " key_run = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_run = static_cast<uint8_t>(a);
        if (sscanf(line, " key_map = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_map = static_cast<uint8_t>(a);
        if (sscanf(line, " key_free_look = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_free_look = static_cast<uint8_t>(a);
        if (sscanf(line, " key_quicksave = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_quicksave = static_cast<uint8_t>(a);
        if (sscanf(line, " key_quickload = %u", &a) == 1 && valid_kb(a)) g_sh3_config.key_quickload = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_aim = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_aim = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_fire = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_fire = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_interact = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_interact = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_run = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_run = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_reload = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_reload = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_flashlight = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_flashlight = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_inventory = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_inventory = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_map = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_map = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_pause = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_pause = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_free_look = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_free_look = static_cast<uint8_t>(a);
        if (sscanf(line, " pad_cancel = %u", &a) == 1 && a < PAD_BTN_COUNT) g_sh3_config.pad_cancel = static_cast<uint8_t>(a);
        if (sscanf(line, " shadows = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_shadows = static_cast<int>(a);
        if (sscanf(line, " lens_flare = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_lens_flare = static_cast<int>(a);
        if (sscanf(line, " noise_effect = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_noise_effect = static_cast<int>(a);
        if (sscanf(line, " music_volume = %u", &a) == 1 && a <= 15u) g_sh3_config.sh3_music_volume = static_cast<int>(a);
        if (sscanf(line, " sfx_volume = %u", &a) == 1 && a <= 15u) g_sh3_config.sh3_sfx_volume = static_cast<int>(a);
        if (sscanf(line, " sound_output = %u", &a) == 1 && (a == 0u || a == 2u)) g_sh3_config.sh3_sound_output = static_cast<int>(a);
        if (sscanf(line, " vibration = %u", &a) == 1 && a <= 3u) g_sh3_config.sh3_vibration = static_cast<int>(a);
        if (sscanf(line, " subtitles = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_subtitles = static_cast<int>(a);
        if (sscanf(line, " language = %u", &a) == 1 && a <= 7u) g_sh3_config.sh3_language = static_cast<int>(a);
        if (sscanf(line, " blood_color = %u", &a) == 1 && a <= 3u) g_sh3_config.sh3_blood_color = static_cast<int>(a);
        if (sscanf(line, " blood_volume = %u", &a) == 1 && a <= 2u) g_sh3_config.sh3_blood_volume = static_cast<int>(a);
        if (sscanf(line, " walk_run = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_walk_run = static_cast<int>(a);
        if (sscanf(line, " map_zoom = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_map_zoom = static_cast<int>(a);
        if (sscanf(line, " low_health = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_low_health = static_cast<int>(a);
        if (sscanf(line, " display_sharpness = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_display_sharp = static_cast<int>(a);
        if (sscanf(line, " control_type = %u", &a) == 1 && a <= 1u) g_sh3_config.sh3_control_type = static_cast<int>(a);
        if (sscanf(line, " trace = %u", &a) == 1) rt_trace = static_cast<int>(a);
        if (sscanf(line, " cores = %u", &a) == 1 && a == 1) {
            g_sh3_config.single_core_audio = true;
            host_use_single_core(0);
        }
    }
    if (ini) fclose(ini);
    if (!loaded_primary) sh3_save_config();
    g_sh3_config.show_overlay = false;
    if (getenv("SH3_WINDOWED")) g_sh3_config.screen_mode = SCREEN_WINDOWED;
    if (const char *ef = getenv("SH3_FPS_CAP")) {
        int fc = atoi(ef);
        if (fc >= 0 && fc <= 4) g_sh3_config.fps_cap = fc;
    }
    if (const char *em = getenv("SH3_MODERN")) sh3_apply_modern_preset(atoi(em) != 0);
    if (const char *ec = getenv("SH3_CAM")) {
        int cm = atoi(ec);
        g_sh3_config.camera_mode = (cm != 0) ? CAM_OTS : CAM_ORIGINAL;
    }
    if (const char *eh = getenv("SH3_HUD")) g_sh3_config.modern_hud = (atoi(eh) != 0);
    if (const char *ep = getenv("SH3_DX12_POST")) g_sh3_config.dx12_postprocess = (atoi(ep) != 0);
    if (const char *eu = getenv("SH3_UI_WS")) g_sh3_config.modern_ui_widescreen = (atoi(eu) != 0);
    g_sh3_config.stats.render_res_w = g_sh3_config.render_res_w;
    g_sh3_config.stats.render_res_h = g_sh3_config.render_res_h;
}

static void game_thread_entry(void *) {
    rt_thread_init_main(2u << 20);
    rt_log("Starting Silent Hill 3 guest WinMainCRTStartup (0x00662A6E)...");
    xbe_entry_point();
    rt_log("Guest entry point returned cleanly.");
    sh3_save_config();
    d3d12_shutdown();
    ExitProcess(0);
}

static bool is_pe_x86_32(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t dos[64] = {};
    bool ok = false;
    if (fread(dos, 1, sizeof(dos), f) == sizeof(dos) && dos[0] == 'M' && dos[1] == 'Z') {
        uint32_t lfa = 0;
        memcpy(&lfa, dos + 0x3C, 4);
        if (lfa < 0x10000u && fseek(f, static_cast<long>(lfa), SEEK_SET) == 0) {
            uint8_t pe[6] = {};
            if (fread(pe, 1, sizeof(pe), f) == sizeof(pe) &&
                pe[0] == 'P' && pe[1] == 'E' && pe[2] == 0 && pe[3] == 0) {
                uint16_t mach = 0;
                memcpy(&mach, pe + 4, 2);
                ok = (mach == 0x014Cu);
            }
        }
    }
    fclose(f);
    return ok;
}

static bool has_sh3_dir(const char *candidate) {
    char p1[MAX_PATH], p2[MAX_PATH];
    snprintf(p1, sizeof(p1), "%s\\sh3_orig.exe", candidate);
    snprintf(p2, sizeof(p2), "%s\\sh3.exe", candidate);
    return is_pe_x86_32(p1) || is_pe_x86_32(p2);
}

int main(int argc, char **argv) {
    sh3_link_kernel32();
    sh3_link_user32();
    sh3_link_dinput();
    sh3_link_dsound();
    sh3_link_d3d12();

    char exe_dir[MAX_PATH] = {};
    DWORD elen = GetModuleFileNameA(nullptr, exe_dir, MAX_PATH);
    if (elen > 0 && elen < MAX_PATH) {
        char *slash = strrchr(exe_dir, '\\');
        if (slash) *slash = '\0';
        else exe_dir[0] = '\0';
    } else {
        exe_dir[0] = '\0';
    }

    const char *dir = nullptr;
    if (argc > 1 && argv[1][0] != '-') {
        dir = argv[1];
    } else if (const char *env = getenv("SH3_DIR")) {
        dir = env;
    } else if (has_sh3_dir(".")) {
        dir = ".";
    } else if (exe_dir[0] != '\0' && has_sh3_dir(exe_dir)) {
        dir = exe_dir;
    } else if (has_sh3_dir("S:\\game")) {
        dir = "S:\\game";
    } else {
        dir = "F:\\SH3 REMASTERED\\game";
    }

    snprintf(rt_game_dir, sizeof(rt_game_dir), "%s", dir);
    if (!SetCurrentDirectoryA(rt_game_dir)) {
        rt_fatal("cannot SetCurrentDirectoryA('%s') (err=%lu)", rt_game_dir, GetLastError());
    }

    if (getenv("SH3_TRACE")) rt_trace = 1;
    read_ini();

    rt_log("=== Silent Hill 3: Definitive Edition v0.9.261128 Public Beta (Native Windows x64 + DirectX 12) ===");
    rt_log("Game directory: %s (res %ux%u)", rt_game_dir, rt_res_w, rt_res_h);

    host_crash_handlers(on_crash);
    g_xbox_mem_offset = reinterpret_cast<ptrdiff_t>(host_arena_reserve());
    rt_log("Guest 4 GiB arena reserved at %p", reinterpret_cast<void *>(g_xbox_mem_offset));

    recomp_dispatch_init();
    const char *guest_exe = is_pe_x86_32("sh3_orig.exe") ? "sh3_orig.exe" : "sh3.exe";
    load_pe_image(guest_exe);
    game_init();

    HostThread *gt = host_thread_start(game_thread_entry, nullptr, 16ULL << 20);
    (void)gt;
    for (;;) {
        Sleep(1000);
    }
}
