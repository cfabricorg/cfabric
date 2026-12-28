/* Microkernel HAL: ARM32 (AArch32 SVC mode, QEMU virt cortex-a15).
 *
 * Console: PL011 UART0 at 0x09000000.
 * Exit:    ARM semihosting SYS_EXIT (requires QEMU -semihosting).
 */
#ifndef CF_MK_ARCH_ARM32_HAL_H
#define CF_MK_ARCH_ARM32_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define MK_UART0 0x09000000u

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
