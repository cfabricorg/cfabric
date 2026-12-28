/* Microkernel HAL: x86-64 (long mode, Multiboot1 QEMU kernel).
 *
 * Console: COM1 at 0x3F8 (polled, LSR at 0x3FD).
 * Timer:   8259 PIC (IRQ0 -> vector 0x20) + PIT channel 0 at ~100 Hz.
 * Traps:   IDT entry 0x20 -> timer, other entries -> fault, loaded via lidt.
 * Exit:    ACPI poweroff via the cpu_poweroff intrinsic.
 */
#ifndef CF_MK_ARCH_X64_HAL_H
#define CF_MK_ARCH_X64_HAL_H

#include <stdint.h>
#include <cfabric/mmio.h>

#define CF_MK_HAS_SCHED 1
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

static void __attribute__((interrupt)) hal_timer_entry(cf_trap_frame *tf) {
    mk_trap_timer(tf);
}

static void __attribute__((interrupt)) hal_fault_entry(cf_trap_frame *tf) {
    mk_trap_fault(tf);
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

typedef struct {
    uint16_t off_lo;
    uint16_t sel;
    uint8_t ist;
    uint8_t attr;
    uint16_t off_mid;
    uint32_t off_hi;
    uint32_t zero;
} x64_idt_gate;

static x64_idt_gate g_idt[48];
static uint8_t g_idt_desc[10];

static void hal_set_gate(uint32_t vec, uintptr_t addr) {
    g_idt[vec].off_lo = (uint16_t)(addr & 0xFFFFu);
    g_idt[vec].sel = 0x08u; /* 64-bit code segment from the boot GDT */
    g_idt[vec].ist = 0;
    g_idt[vec].attr = 0x8Eu; /* present, DPL 0, 64-bit interrupt gate */
    g_idt[vec].off_mid = (uint16_t)((addr >> 16) & 0xFFFFu);
    g_idt[vec].off_hi = (uint32_t)(addr >> 32);
    g_idt[vec].zero = 0;
}

static void hal_traps_init(void) {
    for (uint32_t v = 0; v < 32u; v++) hal_set_gate(v, (uintptr_t)&hal_fault_entry);
    hal_set_gate(32u, (uintptr_t)&hal_timer_entry);
    for (uint32_t v = 33u; v < 48u; v++) hal_set_gate(v, (uintptr_t)&hal_fault_entry);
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
    /* PIT channel 0, mode 3 (square wave), lo/hi bytes, ~100 Hz. */
    uint32_t divisor = 11932u;
    io_outb(0x43, 0x36);
    io_outb(0x40, (uint8_t)(divisor & 0xFFu));
    io_outb(0x40, (uint8_t)((divisor >> 8) & 0xFFu));
}

static void hal_exit(int status) {
    (void)status;
    cpu_poweroff();
    for (;;) { }
}

#endif
