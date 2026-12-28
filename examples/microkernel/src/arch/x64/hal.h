/* Microkernel HAL: x86-64 (long mode, Multiboot1 QEMU kernel).
 *
 * Console: COM1 at 0x3F8 (polled, LSR at 0x3FD).
 * Timer:   8259 PIC (IRQ0 -> vector 0x20) + PIT channel 0 at ~100 Hz.
 * Traps:   IDT entries 0..47 (vector 0x80 = DPL3 syscall gate) via lidt.
 * User:    ring 3 via GDT user segments + 64-bit TSS (RSP0 = per-task
 *          kernel stack), 4-level page tables via CR3.
 * Exit:    ACPI poweroff via the cpu_poweroff intrinsic.
 */
#ifndef CF_MK_ARCH_X64_HAL_H
#define CF_MK_ARCH_X64_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define CF_MK_HAS_SCHED 1
#define CF_MK_HAS_USER 1
#define MK_ARCH_NAME "x64"

#define MK_COM1_DATA 0x3F8
#define MK_COM1_LSR  0x3FD

typedef struct {
    uint64_t r[15]; /* rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15 */
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} cf_trap_frame;

void mk_trap_timer(cf_trap_frame *tf);
void mk_trap_fault(cf_trap_frame *tf);
void mk_trap_sys(cf_trap_frame *tf);
void mk_syscall_dispatch(cf_trap_frame *tf);

static void __attribute__((interrupt)) hal_timer_entry(cf_trap_frame *tf) {
    mk_trap_timer(tf);
}

static void __attribute__((interrupt)) hal_fault_entry(cf_trap_frame *tf) {
    mk_trap_fault(tf);
}

static void __attribute__((interrupt)) hal_sys_entry(cf_trap_frame *tf) {
    mk_trap_sys(tf);
}

static void hal_console_init(void) { }

static void hal_putc(char c) {
    while ((io_inb(MK_COM1_LSR) & 0x20) == 0) { }
    io_outb(MK_COM1_DATA, (uint8_t)c);
}

static void hal_irq_enable(void) { karch_irq_enable(); }
static void hal_irq_disable(void) { karch_irq_disable(); }

static uintptr_t hal_irq_save(void) {
    uintptr_t flags;
    __asm__ volatile("pushfq\n\tpop %0" : "=r"(flags) :: "memory");
    karch_irq_disable();
    return flags;
}

static void hal_irq_restore(uintptr_t flags) {
    if (flags & 0x200u) karch_irq_enable();
    else karch_irq_disable();
}

/* ---- IDT ---- */

typedef struct {
    uint16_t off_lo;
    uint16_t sel;
    uint8_t ist;
    uint8_t attr;
    uint16_t off_mid;
    uint32_t off_hi;
    uint32_t zero;
} x64_idt_gate;

static x64_idt_gate g_idt[129];
static uint8_t g_idt_desc[10];

static void hal_set_gate(uint32_t vec, uintptr_t addr, uint8_t attr) {
    g_idt[vec].off_lo = (uint16_t)(addr & 0xFFFFu);
    g_idt[vec].sel = 0x08u; /* 64-bit kernel code segment */
    g_idt[vec].ist = 0;
    g_idt[vec].attr = attr;
    g_idt[vec].off_mid = (uint16_t)((addr >> 16) & 0xFFFFu);
    g_idt[vec].off_hi = (uint32_t)(addr >> 32);
    g_idt[vec].zero = 0;
}

static void hal_traps_init(void) {
    for (uint32_t v = 0; v < 32u; v++) hal_set_gate(v, (uintptr_t)&hal_fault_entry, 0x8Eu);
    hal_set_gate(32u, (uintptr_t)&hal_timer_entry, 0x8Eu);
    for (uint32_t v = 33u; v < 48u; v++) hal_set_gate(v, (uintptr_t)&hal_fault_entry, 0x8Eu);
    hal_set_gate(128u, (uintptr_t)&hal_sys_entry, 0xEEu); /* DPL3 int 0x80 */
    uint16_t limit = (uint16_t)(sizeof(g_idt) - 1u);
    g_idt_desc[0] = (uint8_t)(limit & 0xFFu);
    g_idt_desc[1] = (uint8_t)(limit >> 8);
    uint64_t base = (uint64_t)(uintptr_t)&g_idt[0];
    for (uint32_t i = 0; i < 8u; i++)
        g_idt_desc[2u + i] = (uint8_t)(base >> (i * 8u));
    karch_idt_load(g_idt_desc);
}

static void hal_timer_init(void) {
    /* Remap the dual 8259 PIC: IRQ0-7 -> vectors 0x20..0x27. */
    io_outb(0x20, 0x11); io_outb(0xA0, 0x11);
    io_outb(0x21, 0x20); io_outb(0xA1, 0x28);
    io_outb(0x21, 0x04); io_outb(0xA1, 0x02);
    io_outb(0x21, 0x01); io_outb(0xA1, 0x01);
    io_outb(0x21, 0xFE); /* unmask IRQ0 (timer) */
    io_outb(0xA1, 0xFF); /* mask the slave PIC */
    uint32_t divisor = 11932u;
    io_outb(0x43, 0x36);
    io_outb(0x40, (uint8_t)(divisor & 0xFFu));
    io_outb(0x40, (uint8_t)((divisor >> 8) & 0xFFu));
}

/* ---- GDT / TSS / paging for ring 3 ---- */

static uint64_t g_gdt[7];
static uint8_t g_tss[104];
static uint8_t g_gdtr[10];

static void hal_memzero(void *p, uint32_t n) {
    uint8_t *b = (uint8_t *)p;
    for (uint32_t i = 0; i < n; i++) b[i] = 0;
}

static void hal_set_user_stack(uintptr_t top) {
    uint64_t v = (uint64_t)top;
    for (uint32_t i = 0; i < 8u; i++) g_tss[4u + i] = (uint8_t)(v >> (i * 8u));
}

static void hal_build_gdt(void) {
    hal_memzero(g_tss, 104u);
    g_tss[102] = 104u; /* I/O map base past limit: no ring3 port I/O */
    g_tss[103] = 0u;
    g_gdt[0] = 0ULL;
    g_gdt[1] = 0x00AF9A000000FFFFULL; /* 0x08: kernel code */
    g_gdt[2] = 0x00AF92000000FFFFULL; /* 0x10: kernel data */
    g_gdt[3] = 0x00AFF2000000FFFFULL; /* 0x18 (RPL3 0x1B): user data */
    g_gdt[4] = 0x00AFFA000000FFFFULL; /* 0x20 (RPL3 0x23): user code */
    uint64_t base = (uint64_t)(uintptr_t)&g_tss[0];
    uint64_t limit = 103ULL;
    g_gdt[5] = (limit & 0xFFFFULL) | ((base & 0xFFFFFFULL) << 16) |
               (0x89ULL << 40) | (((limit >> 16) & 0xFULL) << 48) |
               (((base >> 24) & 0xFFULL) << 56);
    g_gdt[6] = base >> 32;
    uint16_t glimit = (uint16_t)(sizeof(g_gdt) - 1u);
    g_gdtr[0] = (uint8_t)(glimit & 0xFFu);
    g_gdtr[1] = (uint8_t)(glimit >> 8);
    uint64_t gbase = (uint64_t)(uintptr_t)&g_gdt[0];
    for (uint32_t i = 0; i < 8u; i++) g_gdtr[2u + i] = (uint8_t)(gbase >> (i * 8u));
}

static void hal_mmu_init(uintptr_t root) {
    hal_build_gdt();
    karch_lgdt(g_gdtr);
    karch_ltr(0x28u);
    karch_set_cr3(root);
}

static void hal_set_asid(uintptr_t root) {
    if (root) karch_set_cr3(root); /* before m2_mmu_init the boot CR3 stays */
}

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
