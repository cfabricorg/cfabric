/* Microkernel HAL: x86-64 (long mode, Multiboot1 QEMU kernel).
 *
 * Console: COM1 at 0x3F8 (polled, LSR at 0x3FD).
 * Exit:    ACPI poweroff via the cpu_poweroff intrinsic.
 */
#ifndef CF_MK_ARCH_X64_HAL_H
#define CF_MK_ARCH_X64_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define MK_COM1_DATA 0x3F8
#define MK_COM1_LSR  0x3FD

static void hal_console_init(void) { }

static void hal_putc(char c) {
    while ((io_inb(MK_COM1_LSR) & 0x20) == 0) { }
    io_outb(MK_COM1_DATA, (uint8_t)c);
}

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
