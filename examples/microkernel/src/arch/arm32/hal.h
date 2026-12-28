/* Microkernel HAL: ARM32 (AArch32, QEMU virt cortex-a15).
 *
 * Console: PL011 UART0 at 0x09000000.
 * Timer:   ARM generic timer (CNTP, PPI 30) via GIC-400 at 0x08000000 /
 *          0x08010000, ~100 Hz.
 * Traps:   runtime-built 32-byte-aligned vector table + VBAR; IRQ, SVC,
 *          undefined and data-abort entries are __attribute__((interrupt)).
 * MMU:     short-descriptor tables (16 KiB L1, 1 KiB L2); kernel pages are
 *          supervisor-only, user tasks get dedicated tables with U pages.
 * Exit:    ARM semihosting SYS_EXIT (requires QEMU -semihosting).
 */
#ifndef CF_MK_ARCH_ARM32_HAL_H
#define CF_MK_ARCH_ARM32_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define CF_MK_HAS_SCHED 1
#define CF_MK_HAS_USER 1
#define MK_ARCH_NAME "arm32"

#define MK_UART0 0x09000000u

typedef struct {
    uint32_t r[13];    /* r0..r12 */
    uint32_t lr;       /* banked exception LR saved by the wrapper */
    uint32_t spsr;     /* banked exception SPSR */
    uint32_t lr_svc;   /* interrupted SVC LR */
} cf_trap_frame;

void mk_trap_irq(cf_trap_frame *tf);
void mk_trap_fault(cf_trap_frame *tf);
void mk_trap_svc(cf_trap_frame *tf);
void mk_trap_abt(cf_trap_frame *tf);
void mk_syscall_dispatch(cf_trap_frame *tf);

static void __attribute__((interrupt("irq"))) hal_irq_entry(cf_trap_frame *tf) {
    mk_trap_irq(tf);
}

static void __attribute__((interrupt("undef"))) hal_fault_entry(cf_trap_frame *tf) {
    mk_trap_fault(tf);
}

static void __attribute__((interrupt("svc"))) hal_svc_entry(cf_trap_frame *tf) {
    mk_trap_svc(tf);
}

static void __attribute__((interrupt("abt"))) hal_abt_entry(cf_trap_frame *tf) {
    mk_trap_abt(tf);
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
    uintptr_t svc = (uintptr_t)&hal_svc_entry;
    uintptr_t abt = (uintptr_t)&hal_abt_entry;
    for (uint32_t i = 0; i < 8u; i++) {
        uintptr_t h = flt;
        if (i == 2u) h = svc;
        else if (i == 4u) h = abt;
        else if (i == 6u) h = irq;
        vec[i] = hal_branch_word((uintptr_t)&vec[i], h);
    }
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

/* Switch the active short-descriptor translation table and flush the TLB. */
static void hal_set_asid(uintptr_t ttbr0) {
    karch_cp15_write(0x200u, ttbr0); /* TTBR0 */
    karch_cp15_write(0x870u, 0u);    /* TLBIALL */
    karch_cp15_write(0x754u, 0u);    /* ISB */
}

/* Enable the MMU with TTBCR=0, domain 0 client, and the given TTBR0. */
static void hal_mmu_init(uintptr_t ttbr0) {
    karch_cp15_write(0x202u, 0u);    /* TTBCR = 0 (short descriptors) */
    karch_cp15_write(0x300u, 1u);    /* DACR: domain 0 client */
    karch_cp15_write(0x200u, ttbr0); /* TTBR0 */
    karch_cp15_write(0x870u, 0u);    /* TLBIALL */
    karch_cp15_write(0x754u, 0u);    /* ISB */
    uint32_t sctlr = (uint32_t)karch_cp15_read(0x100u);
    karch_cp15_write(0x100u, sctlr | 1u); /* SCTLR.M */
    karch_cp15_write(0x754u, 0u);
}

static void hal_set_user_stack(uintptr_t top) { (void)top; }

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
