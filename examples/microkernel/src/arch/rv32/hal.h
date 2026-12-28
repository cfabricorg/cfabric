/* Microkernel HAL: RISC-V 32 (M-mode, QEMU virt).
 *
 * Console: NS16550A UART0 at 0x10000000.
 * Timer:   CLINT mtime/mtimecmp (10 MHz timebase), machine timer interrupt
 *          accessed as 32-bit lo/hi pairs.
 * Traps:   mtvec -> hal_trap_entry (compiled with __attribute__((interrupt))).
 * Exit:    SiFive test finisher at 0x100000 (PASS).
 */
#ifndef CF_MK_ARCH_RV32_HAL_H
#define CF_MK_ARCH_RV32_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define CF_MK_HAS_SCHED 1
#define CF_MK_HAS_USER 1
#define MK_ARCH_NAME "rv32"

#define MK_UART0 0x10000000u
#define MK_CLINT_MTIME_LO 0x200BFF8u
#define MK_CLINT_MTIME_HI 0x200BFFCu
#define MK_CLINT_MTIMECMP_LO 0x2004000u
#define MK_CLINT_MTIMECMP_HI 0x2004004u
#define MK_TIMER_INTERVAL 50000ULL

#define MK_CSR_MSTATUS 0x300u
#define MK_CSR_MIE 0x304u
#define MK_CSR_MTVEC 0x305u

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
    uint32_t lo = mmio_read32(MK_CLINT_MTIME_LO);
    uint32_t hi = mmio_read32(MK_CLINT_MTIME_HI);
    uint64_t m = ((uint64_t)hi << 32) | lo;
    m += MK_TIMER_INTERVAL;
    mmio_write32(MK_CLINT_MTIMECMP_LO, 0xFFFFFFFFu);
    mmio_write32(MK_CLINT_MTIMECMP_HI, (uint32_t)(m >> 32));
    mmio_write32(MK_CLINT_MTIMECMP_LO, (uint32_t)m);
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
