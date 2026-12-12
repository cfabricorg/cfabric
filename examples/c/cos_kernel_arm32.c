/* Bare-Metal ARM32 (AArch32, ARMv7-A) kernel written in C and compiled by CFabric.
 * Build: ./cfabric --bare-metal --arch=arm32 -o examples/c/cos_arm32.elf examples/c/cos_kernel_arm32.c
 * Boot:  qemu-system-arm -M virt -cpu cortex-a15 -m 128M -nographic -semihosting -kernel examples/c/cos_arm32.elf
 */
#include <stdint.h>
#include <cfabric/mmio.h>

#define PL011_UART0 0x09000000u

static void uart_putc(char c) {
    mmio_write8(PL011_UART0, (uint8_t)c);
}

static void uart_puts(const char *s) {
    while (*s) uart_putc(*s++);
}

static void uart_put_u32(uint32_t v) {
    char buf[16];
    int n = 0;
    if (v == 0) { uart_putc('0'); return; }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) uart_putc(buf[--n]);
}

int kmain(void) {
    uart_puts("CFabric ARM32 kernel booted!\n");
    uint32_t sum = 0;
    for (uint32_t i = 1; i <= 100; i++) sum += i;
    uart_puts("sum=");
    uart_put_u32(sum);
    uart_puts("\n");
    return 0;
}
