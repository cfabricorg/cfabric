/* Bare-metal RV64 driver for the differential suite.
 * Build: ./cfabric --bare-metal --arch=rv64 -o rv64_diff.elf tests/backends/rv64/rv64_bm_main.c
 * Run:   qemu-system-riscv64 -M virt -bios none -nographic -kernel rv64_diff.elf
 * Prints one "tNN 0x<checksum>" line per test over the QEMU virt NS16550A UART.
 */
#include <stdint.h>
#include "rv64_bodies.h"

#define UART0 0x10000000ULL

static void uart_putc(char c) { *(volatile uint8_t *)UART0 = (uint8_t)c; }
static void uart_puts(const char *s) { while (*s) uart_putc(*s++); }

static void uart_put_hex(uint64_t v) {
    static const char digits[] = "0123456789abcdef";
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4) uart_putc(digits[(v >> i) & 0xF]);
}

int kmain(void) {
    for (int i = 0; i < RV64_N_TESTS; i++) {
        uart_puts("t");
        uart_putc((char)('0' + (i / 10)));
        uart_putc((char)('0' + (i % 10)));
        uart_puts(" ");
        uart_put_hex(rv64_tests[i]());
        uart_puts("\n");
    }
    uart_puts("DONE\n");
    return 0;
}
