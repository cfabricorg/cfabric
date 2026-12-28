/* CFabric bare-metal microkernel test OS.
 *
 * Single translation unit: the build selects the architecture with one
 * -DCF_MK_ARCH_* define, and the matching HAL is included ahead of the
 * portable core. See microkernel.toml for the cfpkg build description.
 */
#include <stdint.h>

#if defined(CF_MK_ARCH_RV64)
#include "arch/rv64/hal.h"
#define CF_MK_ARCH_NAME "rv64"
#elif defined(CF_MK_ARCH_RV32)
#include "arch/rv32/hal.h"
#define CF_MK_ARCH_NAME "rv32"
#elif defined(CF_MK_ARCH_ARM32)
#include "arch/arm32/hal.h"
#define CF_MK_ARCH_NAME "arm32"
#elif defined(CF_MK_ARCH_X64)
#include "arch/x64/hal.h"
#define CF_MK_ARCH_NAME "x64"
#elif defined(CF_MK_ARCH_ARM64)
#include "arch/arm64/hal.h"
#define CF_MK_ARCH_NAME "arm64"
#else
#error "define one of CF_MK_ARCH_RV64, CF_MK_ARCH_RV32, CF_MK_ARCH_ARM32, CF_MK_ARCH_X64, CF_MK_ARCH_ARM64"
#endif

#include "core/console.c"
#include "core/ktest.c"
#include "core/sched.c"
#include "core/m2_user.c"
#include "core/suite.c"

int kmain(void) {
    hal_console_init();
    con_puts("MICROKERNEL BOOT ");
    con_puts(CF_MK_ARCH_NAME);
    con_putc('\n');
    int ok = suite_run();
    con_puts("MICROKERNEL DONE\n");
    hal_exit(ok ? 0 : 1);
    return ok ? 0 : 1;
}
