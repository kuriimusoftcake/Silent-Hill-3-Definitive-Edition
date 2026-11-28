#include "gen/recomp_types.h"

static void sh3_crt_memmove(void) {
    uint32_t dst = MEM32(g_esp + 4);
    uint32_t src = MEM32(g_esp + 8);
    uint32_t len = MEM32(g_esp + 12);
    if (len != 0u) {
        memmove((void *)XBOX_PTR(dst), (const void *)XBOX_PTR(src), (size_t)len);
    }
    g_eax = dst;
    g_esp += 4u;
}

void sub_00661D20(void) { sh3_crt_memmove(); }
void sub_0066F9C0(void) { sh3_crt_memmove(); }
