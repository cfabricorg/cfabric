/* Microkernel HAL: ARM32 (AArch32, QEMU virt cortex-a15).
 *
 * Console: PL011 UART0 at 0x09000000.
 * Timer:   ARM generic timer (CNTP, PPI 30) via GIC-400 at 0x08000000 /
 *          0x08010000, ~100 Hz.
 * Traps:   runtime-built 32-byte-aligned vector table + VBAR; IRQ and
 *          undefined-instruction entries are __attribute__((interrupt)).
 * Exit:    ARM semihosting SYS_EXIT (requires QEMU -semihosting).
 */
#ifndef CF_MK_ARCH_ARM32_HAL_H
#define CF_MK_ARCH_ARM32_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define CF_MK_HAS_SCHED 1
#define MK_ARCH_NAME "arm32"

#define MK_UART0 0x09000000u

typedef struct {
    uint32_t r[13]; /* r0..r12 */
} cf_trap_frame;

void mk_trap_irq(cf_trap_frame *tf);
void mk_trap_fault(cf_trap_frame *tf);

static void __attribute__((interrupt("irq"))) hal_irq_entry(cf_trap_frame *tf) {
    mk_trap_irq(tf);
}

static void __attribute__((interrupt("undef"))) hal_fault_entry(cf_trap_frame *tf) {
    mk_trap_fault(tf);
}

static void hal_console_init(void) { }

static void hal_putc(char c) {
    mmio_write8(MK_UART0, (uint8_t)c);
}

static void hal_irq_enable(void) { karch_irq_enable(); }
static void hal_irq_disable(void) { karch_irq_disable(); }

static uintptr_t hal_irq_save(void) {
    uintptr_t cpsr = karch_cpsr_read();
    karch_irq_disable();
    return cpsr;
}

static void hal_irq_restore(uintptr_t cpsr) {
    if ((cpsr & 0x80u) == 0) karch_irq_enable();
    else karch_irq_disable();
}

static uint32_t g_vec_storage[16];
static uint32_t g_arm_timer_interval;

static uint32_t hal_branch_word(uintptr_t from, uintptr_t to) {
    int32_t off = (int32_t)(to - (from + 8u));
    return 0xEA000000u | (((uint32_t)off >> 2) & 0x00FFFFFFu);
}

static void hal_traps_init(void) {
    uint32_t *vec = (uint32_t *)(((uintptr_t)g_vec_storage + 31u) & ~(uintptr_t)31u);
    uintptr_t irq = (uintptr_t)&hal_irq_entry;
    uintptr_t flt = (uintptr_t)&hal_fault_entry;
    for (uint32_t i = 0; i < 8u; i++)
        vec[i] = hal_branch_word((uintptr_t)&vec[i], i == 6u ? irq : flt);
    karch_cp15_write(0xC00u, (uintptr_t)vec); /* VBAR */
    karch_cp15_write(0x754u, 0u);             /* ISB (CP15 c7,c5,4) */
}

#define MK_GICD_BASE 0x08000000u
#define MK_GICC_BASE 0x08010000u
#define MK_TIMER_PPI 30u

static void hal_timer_rearm(void) {
    karch_cp15_write(0xE20u, g_arm_timer_interval); /* CNTP_TVAL */
    karch_cp15_write(0xE21u, 1u);                   /* CNTP_CTL enable */
}

static void hal_timer_init(void) {
    uint32_t freq = (uint32_t)karch_cp15_read(0xE00u); /* CNTFRQ */
    if (freq == 0) freq = 62500000u;
    g_arm_timer_interval = freq / 100u; /* ~100 Hz */
    mmio_write32(MK_GICD_BASE + 0x000u, 1u); /* GICD_CTLR enable */
    mmio_write8(MK_GICD_BASE + 0x400u + MK_TIMER_PPI, 0u); /* priority */
    mmio_write32(MK_GICD_BASE + 0x100u, 1u << MK_TIMER_PPI); /* ISENABLER0 */
    mmio_write32(MK_GICC_BASE + 0x004u, 0xFFu); /* GICC_PMR */
    mmio_write32(MK_GICC_BASE + 0x000u, 1u);    /* GICC_CTLR enable */
    hal_timer_rearm();
}

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
