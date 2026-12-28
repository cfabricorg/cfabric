/* Microkernel HAL: RISC-V 64 (M-mode, QEMU virt).
 *
 * Console: NS16550A UART0 at 0x10000000.
 * Timer:   CLINT mtime/mtimecmp (10 MHz timebase), machine timer interrupt.
 * Traps:   mtvec -> hal_trap_entry (compiled with __attribute__((interrupt))).
 * Exit:    SiFive test finisher at 0x100000 (PASS).
 */
#ifndef CF_MK_ARCH_RV64_HAL_H
#define CF_MK_ARCH_RV64_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define CF_MK_HAS_SCHED 1
#define CF_MK_HAS_USER 1
#define MK_ARCH_NAME "rv64"

#define MK_UART0 0x10000000ULL
#define MK_CLINT_MTIME 0x200BFF8ULL
#define MK_CLINT_MTIMECMP 0x2004000ULL
#define MK_TIMER_INTERVAL 50000ULL /* 5 ms at the 10 MHz QEMU virt timebase */

#define MK_CSR_MSTATUS 0x300u
#define MK_CSR_MIE 0x304u
#define MK_CSR_MTVEC 0x305u
#define MK_CSR_MEPC 0x341u

typedef struct {
    uintptr_t x[32];
    uintptr_t mepc;
    uintptr_t mstatus;
    uintptr_t mcause;
    uintptr_t mtval;
} cf_trap_frame;

void mk_trap_handler(cf_trap_frame *tf);
#ifdef CF_MK_HAS_USER
void mk_syscall_dispatch(cf_trap_frame *tf);
#endif

static void __attribute__((interrupt)) hal_trap_entry(cf_trap_frame *tf) {
    mk_trap_handler(tf);
}

static void hal_console_init(void) { }

static void hal_putc(char c) {
    mmio_write8(MK_UART0, (uint8_t)c);
}

static void hal_irq_enable(void) { karch_irq_enable(); }
static void hal_irq_disable(void) { karch_irq_disable(); }

static uintptr_t hal_irq_save(void) {
    uintptr_t s = karch_csr_read(MK_CSR_MSTATUS);
    karch_irq_disable();
    return s;
}

static void hal_irq_restore(uintptr_t s) {
    if (s & 8u) karch_irq_enable();
    else karch_irq_disable();
}

static void hal_traps_init(void) {
    karch_csr_write(MK_CSR_MTVEC, (uintptr_t)&hal_trap_entry);
}

static void hal_timer_rearm(void) {
    uint64_t m = mmio_read64(MK_CLINT_MTIME);
    mmio_write64(MK_CLINT_MTIMECMP, m + MK_TIMER_INTERVAL);
}

static void hal_timer_init(void) {
    hal_timer_rearm();
    karch_csr_set(MK_CSR_MIE, 0x80u); /* MTIE */
}

static void hal_set_user_stack(uintptr_t top) { (void)top; }

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
