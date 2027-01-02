#ifndef CF_XTENSA_LAYOUT_H
#define CF_XTENSA_LAYOUT_H
#include "cfabric_ir.h"

#define CF_CPU_ESP32 7
#define CF_CPU_ESP32S2 8
#define CF_CPU_ESP32S3 9

/* Small RAM-only call0 programs. Keep code and data in disjoint physical
 * banks even where IRAM/DRAM alias (S2 and S3). Reserve 8 KiB for stack.
 * The loader supplies initialized RAM, including zero-filled ELF tails. */
typedef struct {
    uint32_t entry, code_limit, strings, data, stack;
} XtLayout;

static inline XtLayout xt_layout(void) {
    switch (g_cf.target_cpu) {
    case CF_CPU_ESP32:
        return (XtLayout){0x40081000, 0x400a0000, 0x3ffb2000, 0x3ffba000, 0x3ffdfff0};
    case CF_CPU_ESP32S2:
        return (XtLayout){0x40031000, 0x40040000, 0x3ffd0000, 0x3ffd4000, 0x3ffdcff0};
    case CF_CPU_ESP32S3:
        return (XtLayout){0x40381000, 0x403a0000, 0x3fcb0000, 0x3fcb8000, 0x3fccfff0};
    default:
        return (XtLayout){BM_XTENSA_CODE_BASE, BM_XTENSA_STR_BASE, BM_XTENSA_STR_BASE,
                          BM_XTENSA_DATA_BASE, BM_XTENSA_STACK_TOP};
    }
}
#endif
