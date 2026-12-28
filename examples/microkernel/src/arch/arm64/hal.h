/* Microkernel HAL: ARM64 (AArch64 EL1, QEMU virt cortex-a72).
 *
 * Console: PL011 UART0 at 0x09000000.
 * Timer:   ARM generic timer (CNTP, PPI 30) via GICv2 at 0x08000000 /
 *          0x08010000, ~100 Hz.
 * Traps:   runtime-built 2 KiB-aligned vector table + VBAR_EL1; IRQ and
 *          synchronous entries are __attribute__((interrupt)) wrappers.
 * Exit:    PSCI SYSTEM_OFF via cpu_poweroff().
 */
#ifndef CF_MK_ARCH_ARM64_HAL_H
#define CF_MK_ARCH_ARM64_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define CF_MK_HAS_SCHED 1
#define CF_MK_HAS_USER 1
#define CF_MK_USER_LEVEL 2
#define MK_ARCH_NAME "arm64"
#define MK_TICKS_PER_SEC 1000u

#define MK_UART0 0x09000000ULL

#define A64_SYSREG(op0, op1, crn, crm, op2) \
    ((((op0) & 3u) << 14) | (((op1) & 7u) << 11) | \
     (((crn) & 15u) << 7) | (((crm) & 15u) << 3) | ((op2) & 7u))

#define A64_DAIF        A64_SYSREG(3, 3, 4, 2, 1)
#define A64_VBAR_EL1    A64_SYSREG(3, 0, 12, 0, 0)
#define A64_ESR_EL1     A64_SYSREG(3, 0, 5, 2, 0)
#define A64_SCTLR_EL1   A64_SYSREG(3, 0, 1, 0, 0)
#define A64_TTBR0_EL1   A64_SYSREG(3, 0, 2, 0, 0)
#define A64_TCR_EL1     A64_SYSREG(3, 0, 2, 0, 2)
#define A64_MAIR_EL1    A64_SYSREG(3, 0, 10, 2, 0)
#define A64_CNTFRQ_EL0  A64_SYSREG(3, 3, 14, 0, 0)
#define A64_CNTP_TVAL   A64_SYSREG(3, 3, 14, 2, 0)
#define A64_CNTP_CTL    A64_SYSREG(3, 3, 14, 2, 1)

typedef struct {
    uint64_t x[31];   /* x0..x30 */
    uint64_t sp_el0;
    uint64_t elr;
    uint64_t spsr;
} cf_trap_frame;

void mk_trap_timer(cf_trap_frame *tf);
void mk_trap_sync(cf_trap_frame *tf);
void mk_syscall_dispatch(cf_trap_frame *tf);

static void __attribute__((interrupt("irq"))) hal_irq_entry(cf_trap_frame *tf) {
    mk_trap_timer(tf);
}

static void __attribute__((interrupt("sync"))) hal_sync_entry(cf_trap_frame *tf) {
    mk_trap_sync(tf);
}

static void hal_console_init(void) { }

static void hal_putc(char c) {
    mmio_write8(MK_UART0, (uint8_t)c);
}

static void hal_irq_enable(void) { karch_irq_enable(); }
static void hal_irq_disable(void) { karch_irq_disable(); }

static uintptr_t hal_irq_save(void) {
    uintptr_t daif = (uintptr_t)karch_a64_sysreg_read(A64_DAIF);
    karch_irq_disable();
    return daif;
}

static void hal_irq_restore(uintptr_t daif) {
    if ((daif & 0x80u) == 0) karch_irq_enable();
    else karch_irq_disable();
}

static uint32_t g_vec_storage[1024];
static uint64_t g_arm_timer_interval;

static uint32_t hal_branch_word(uintptr_t from, uintptr_t to) {
    int32_t off = (int32_t)(to - from);
    return 0x14000000u | (((uint32_t)(off >> 2)) & 0x03FFFFFFu);
}

static void hal_traps_init(void) {
    uintptr_t raw = (uintptr_t)&g_vec_storage[0];
    uintptr_t base = (raw + 2047u) & ~(uintptr_t)2047u;
    uint32_t *vec = (uint32_t *)base;
    for (uint32_t i = 0; i < 512u; i++) vec[i] = 0;
    uintptr_t sync = (uintptr_t)&hal_sync_entry;
    uintptr_t irq = (uintptr_t)&hal_irq_entry;
    for (uint32_t k = 0; k < 16u; k++) {
        uintptr_t slot = base + (uintptr_t)k * 128u;
        uintptr_t target = (k == 5u || k == 9u) ? irq : sync;
        vec[k * 32u] = hal_branch_word(slot, target);
    }
    karch_a64_sysreg_write(A64_VBAR_EL1, base);
    karch_a64_isb();
}

#define MK_GICD_BASE 0x08000000u
#define MK_GICC_BASE 0x08010000u
#define MK_TIMER_PPI 30u

static uint64_t hal_timer_read(void) { return karch_a64_sysreg_read(A64_CNTFRQ_EL0); }

static void hal_timer_rearm(void) {
    karch_a64_sysreg_write(A64_CNTP_TVAL, g_arm_timer_interval);
    karch_a64_sysreg_write(A64_CNTP_CTL, 1u);
}

static void hal_timer_init(void) {
    uint32_t freq = (uint32_t)hal_timer_read();
    if (freq == 0) freq = 62500000u;
    g_arm_timer_interval = freq / MK_TICKS_PER_SEC;
    mmio_write32(MK_GICD_BASE + 0x000u, 1u); /* GICD_CTLR enable */
    mmio_write8(MK_GICD_BASE + 0x400u + MK_TIMER_PPI, 0u);
    mmio_write32(MK_GICD_BASE + 0x100u, 1u << MK_TIMER_PPI);
    mmio_write32(MK_GICC_BASE + 0x004u, 0xFFu);
    mmio_write32(MK_GICC_BASE + 0x000u, 1u);
    hal_timer_rearm();
}

static uint32_t hal_irq_ack(void) {
    return mmio_read32(MK_GICC_BASE + 0x00Cu);
}

static void hal_irq_eoi(uint32_t iar) {
    mmio_write32(MK_GICC_BASE + 0x010u, iar);
}

/* Switch TTBR0 and flush stage-1 TLB entries. */
static void hal_set_asid(uintptr_t ttbr0) {
    karch_a64_sysreg_write(A64_TTBR0_EL1, ttbr0);
    karch_a64_tlbi_vmalle1();
}

/* Enable the 4 KiB-granule 39-bit stage-1 MMU with identity mapping root. */
static void hal_mmu_init(uintptr_t root) {
    karch_a64_sysreg_write(A64_MAIR_EL1, 0xFF00ULL); /* attr0 device, attr1 normal WB */
    uint64_t tcr = 25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) |
                   (1ULL << 23) | (2ULL << 32);
    karch_a64_sysreg_write(A64_TCR_EL1, tcr);
    karch_a64_sysreg_write(A64_TTBR0_EL1, root);
    karch_a64_tlbi_vmalle1();
    uint64_t sctlr = karch_a64_sysreg_read(A64_SCTLR_EL1);
    sctlr &= ~(1ULL << 1); /* A=0: allow unaligned Normal memory accesses */
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12); /* M, C, I */
    karch_a64_sysreg_write(A64_SCTLR_EL1, sctlr);
    karch_a64_isb();
}

static void hal_set_user_stack(uintptr_t top) { (void)top; }

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
