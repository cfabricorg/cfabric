/* Microkernel HAL: ARM64 (AArch64 EL1, QEMU virt cortex-a72).
 *
 * Console: PL011 UART0 at 0x09000000.
 * Exit:    PSCI SYSTEM_OFF via the cpu_poweroff intrinsic.
 * Boot:    raw ARM64 Image emitted by cfabric's bare-metal ARM64 stub.
 */
#ifndef CF_MK_ARCH_ARM64_HAL_H
#define CF_MK_ARCH_ARM64_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define MK_ARCH_NAME "arm64"

#define MK_UART0 0x09000000ULL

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
