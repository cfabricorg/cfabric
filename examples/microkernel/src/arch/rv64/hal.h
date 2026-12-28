/* Microkernel HAL: RISC-V 64 (M-mode, QEMU virt).
 *
 * Console: NS16550A UART0 at 0x10000000.
 * Exit:    SiFive test finisher at 0x100000 (PASS). Status propagation
 *          arrives with karch_exit() in milestone 1.
 */
#ifndef CF_MK_ARCH_RV64_HAL_H
#define CF_MK_ARCH_RV64_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define MK_UART0 0x10000000ULL

static void hal_console_init(void) { }

static void hal_putc(char c) {
    mmio_write8(MK_UART0, (uint8_t)c);
}

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
