/* Milestone 1 microkernel core: trap dispatch, round-robin scheduler with
 * timer preemption, context switch glue and synchronous endpoint IPC.
 * Requires the arch HAL to define CF_MK_HAS_SCHED, cf_trap_frame and the
 * trap/timer entry points (RISC-V M-mode today).
 */
#ifndef CF_MK_CORE_SCHED_C
#define CF_MK_CORE_SCHED_C

#ifdef CF_MK_HAS_SCHED

#include <stdint.h>

#define MK_MAX_TASKS 4          /* power of two: index math uses a mask */
#define MK_STACK_SIZE 4096
#define MK_QUANTUM_TICKS 1

enum {
    MK_UNUSED = 0,
    MK_READY,
    MK_RUNNING,
    MK_BLOCKED,
    MK_SLEEPING,
    MK_DEAD
};

typedef struct mk_task {
    uintptr_t sp;
    uint8_t *stack;
    uint32_t state;
    void (*entry)(void);
    uintptr_t ipc_msg;
    uintptr_t satp;
    uintptr_t heap_base;
    uint32_t heap_pages;
    uint32_t wake_tick;
    uint32_t cap_mask;
} mk_task;

typedef struct mk_endpoint {
    mk_task *send_waiter;
    mk_task *recv_waiter;
    uintptr_t send_val;
} mk_endpoint;

static mk_task g_tasks[MK_MAX_TASKS];
static uint8_t g_task_stacks[MK_MAX_TASKS][MK_STACK_SIZE];
static mk_task *g_current;
static uint32_t g_task_slots;
static uint32_t g_quantum;
static volatile uint32_t g_fault_count;
static volatile uint32_t g_tick_count;
static volatile uint32_t g_preempt_count;
#ifdef CF_MK_HAS_USER
static volatile uint32_t g_user_faults;
static uintptr_t g_next_satp;
static uintptr_t g_next_heap;
static uint32_t g_next_heap_pages;
static uint32_t g_next_cap_mask = 0xFu;
#endif
#if defined(CF_MK_HAS_USER) && (defined(CF_MK_ARCH_ARM32) || defined(CF_MK_ARCH_X64) || defined(CF_MK_ARCH_ARM64))
extern uintptr_t g_kernel_ttbr;
#endif

static void mk_task_trampoline(void);
static void mk_task_exit(void);

static void sched_init(void) {
    for (uint32_t i = 0; i < MK_MAX_TASKS; i++) {
        g_tasks[i].sp = 0;
        g_tasks[i].stack = 0;
        g_tasks[i].state = MK_UNUSED;
        g_tasks[i].entry = 0;
        g_tasks[i].ipc_msg = 0;
        g_tasks[i].satp = 0;
        g_tasks[i].heap_base = 0;
        g_tasks[i].heap_pages = 0;
        g_tasks[i].wake_tick = 0;
        g_tasks[i].cap_mask = 0;
    }
    g_tasks[0].state = MK_RUNNING;
    g_tasks[0].stack = g_task_stacks[0];
    g_current = &g_tasks[0];
    g_task_slots = 1;
    g_quantum = 0;
#ifdef CF_MK_HAS_USER
    g_next_cap_mask = 0xFu;
    g_next_heap = 0;
    g_next_heap_pages = 0;
#endif
}

static int sched_spawn(void (*entry)(void)) {
    if (g_task_slots >= MK_MAX_TASKS) return -1;
    uintptr_t flags = hal_irq_save();
    uint32_t id = g_task_slots++;
    mk_task *t = &g_tasks[id];
    t->entry = entry;
    t->state = MK_READY;
    t->stack = g_task_stacks[id];
    t->ipc_msg = 0;
#ifdef CF_MK_HAS_USER
    t->satp = g_next_satp;
    g_next_satp = 0;
    t->heap_base = g_next_heap;
    t->heap_pages = g_next_heap_pages;
    g_next_heap = 0;
    g_next_heap_pages = 0;
    t->cap_mask = g_next_cap_mask;
    g_next_cap_mask = 0xFu;
#else
    t->satp = 0;
    t->heap_base = 0;
    t->heap_pages = 0;
    t->cap_mask = 0xFu;
#endif
    t->wake_tick = 0;
    uintptr_t top = ((uintptr_t)t->stack + MK_STACK_SIZE) & ~(uintptr_t)15;
#if defined(CF_MK_ARCH_ARM32)
    uintptr_t *frame = (uintptr_t *)(top - 10u * sizeof(uintptr_t));
    for (uint32_t i = 0; i < 10u; i++) frame[i] = 0;
#else
    uintptr_t *frame = (uintptr_t *)(top - 14u * sizeof(uintptr_t));
    for (uint32_t i = 0; i < 14u; i++) frame[i] = 0;
#endif
    frame[0] = (uintptr_t)&mk_task_trampoline; /* resume PC slot */
    t->sp = (uintptr_t)frame;
    hal_irq_restore(flags);
    return (int)id;
}

static int sched_task_done(int id) {
    if (id < 0 || (uint32_t)id >= g_task_slots) return 1;
    return g_tasks[id].state == MK_DEAD;
}

static mk_task *sched_pick_next(void) {
    uint32_t cur = (uint32_t)(g_current - &g_tasks[0]);
    for (uint32_t k = 1; k <= MK_MAX_TASKS; k++) {
        uint32_t i = (cur + k) & (MK_MAX_TASKS - 1u);
        if (g_tasks[i].state == MK_READY) return &g_tasks[i];
    }
    return 0;
}

static void sched_switch_locked(void) {
    mk_task *next = sched_pick_next();
    if (!next) return;
    mk_task *old = g_current;
    if (old == next) {
        next->state = MK_RUNNING;
        return;
    }
    if (old->state == MK_RUNNING) old->state = MK_READY;
    next->state = MK_RUNNING;
    g_current = next;
#if defined(CF_MK_HAS_USER) && (defined(CF_MK_ARCH_RV64) || defined(CF_MK_ARCH_RV32))
    karch_csr_write(0x180u, next->satp); /* satp; M-mode itself is untranslated */
#elif defined(CF_MK_HAS_USER) && (defined(CF_MK_ARCH_ARM32) || defined(CF_MK_ARCH_X64) || defined(CF_MK_ARCH_ARM64))
    hal_set_asid(next->satp ? next->satp : g_kernel_ttbr);
#endif
#if defined(CF_MK_HAS_USER) && defined(CF_MK_ARCH_X64)
    hal_set_user_stack(((uintptr_t)next->stack + (uintptr_t)MK_STACK_SIZE) & ~(uintptr_t)15u);
#endif
    karch_ctx_switch(&old->sp, next->sp);
}

static void sched_yield(void) {
    uintptr_t flags = hal_irq_save();
    sched_switch_locked();
    hal_irq_restore(flags);
}

static void mk_task_trampoline(void) {
    mk_task *t = g_current;
    hal_irq_enable();
    t->entry();
    mk_task_exit();
}

#ifdef CF_MK_HAS_USER
static void sched_prepare_satp(uintptr_t satp) { g_next_satp = satp; }
static void sched_prepare_caps(uint32_t mask) { g_next_cap_mask = mask; }
static void sched_prepare_heap(uintptr_t base, uint32_t pages) {
    g_next_heap = base;
    g_next_heap_pages = pages;
}

/* Called from a user trap whose task must not resume (syscall exit / fault).
 * Never returns: switches to the next ready context on the abandoned stack. */
static void sched_exit_current_from_trap(void) {
    g_current->state = MK_DEAD;
    sched_switch_locked();
    for (;;) { }
}
#endif

static void mk_task_exit(void) {
    uintptr_t flags = hal_irq_save();
    g_current->state = MK_DEAD;
    sched_switch_locked();
    hal_irq_restore(flags);
    for (;;) { }
}

/* Called from the trap handler with interrupts already masked by the trap. */
static void sched_on_tick(void) {
    g_tick_count++;
    /* Wake sleeping tasks whose deadline has arrived. */
    for (uint32_t i = 0; i < MK_MAX_TASKS; i++) {
        mk_task *t = &g_tasks[i];
        if (t->state == MK_SLEEPING &&
            (int32_t)(g_tick_count - t->wake_tick) >= 0)
            t->state = MK_READY;
    }
    g_quantum++;
    if (g_quantum < MK_QUANTUM_TICKS) return;
    g_quantum = 0;
    if (!g_current) return;
    uintptr_t flags = hal_irq_save();
    int have_other = 0;
    for (uint32_t i = 0; i < MK_MAX_TASKS; i++) {
        if (&g_tasks[i] != g_current && g_tasks[i].state == MK_READY) have_other = 1;
    }
    if (have_other) {
        g_preempt_count++;
        sched_switch_locked();
    }
    hal_irq_restore(flags);
}

static uint32_t mk_fault_count(void) { return g_fault_count; }
static uint32_t mk_tick_count(void) { return g_tick_count; }
static uint32_t mk_preempt_count(void) { return g_preempt_count; }

/* ---- synchronous endpoint IPC ---- */

static void ep_init(mk_endpoint *ep) {
    ep->send_waiter = 0;
    ep->recv_waiter = 0;
    ep->send_val = 0;
}

static void ep_send(mk_endpoint *ep, uintptr_t val) {
    uintptr_t flags = hal_irq_save();
    if (ep->recv_waiter) {
        mk_task *r = ep->recv_waiter;
        ep->recv_waiter = 0;
        r->ipc_msg = val;
        r->state = MK_READY;
        hal_irq_restore(flags);
        return;
    }
    ep->send_val = val;
    ep->send_waiter = g_current;
    g_current->state = MK_BLOCKED;
    sched_switch_locked();
    hal_irq_restore(flags);
}

static uintptr_t ep_recv(mk_endpoint *ep) {
    uintptr_t flags = hal_irq_save();
    if (ep->send_waiter) {
        mk_task *s = ep->send_waiter;
        ep->send_waiter = 0;
        uintptr_t v = ep->send_val;
        s->state = MK_READY;
        hal_irq_restore(flags);
        return v;
    }
    ep->recv_waiter = g_current;
    g_current->state = MK_BLOCKED;
    sched_switch_locked();
    hal_irq_restore(flags);
    return g_current->ipc_msg;
}

/* ---- trap handlers ---- */

#if defined(CF_MK_ARCH_X64)
void mk_trap_timer(cf_trap_frame *tf) {
    (void)tf;
    io_outb(0x20, 0x20); /* 8259 EOI before scheduling (timer auto-reloads) */
    sched_on_tick();
}

void mk_trap_sys(cf_trap_frame *tf) {
    mk_syscall_dispatch(tf);
}

void mk_trap_fault(cf_trap_frame *tf) {
    if ((tf->cs & 3u) == 3u) { /* exception taken from ring 3 */
        g_user_faults++;
        sched_exit_current_from_trap();
        return;
    }
    g_fault_count++;
    tf->rip += 2; /* UD2 (0F 0B) emitted by __builtin_trap() */
}
#elif defined(CF_MK_ARCH_ARM32)
void mk_trap_irq(cf_trap_frame *tf) {
    (void)tf;
    uint32_t iar = mmio_read32(0x0801000Cu); /* GICC_IAR */
    uint32_t id = iar & 0x3FFu;
    if (id == 30u) hal_timer_rearm();
    if (id < 1000u) mmio_write32(0x08010010u, iar); /* GICC_EOIR */
    if (id == 30u) sched_on_tick();
}

void mk_trap_fault(cf_trap_frame *tf) {
    (void)tf;
    g_fault_count++;
    /* UDF: the architecture sets LR_und past the faulting instruction, so
     * the wrapper's movs pc, lr resumes at the next instruction. */
}

void mk_trap_svc(cf_trap_frame *tf) {
    mk_syscall_dispatch(tf);
}

void mk_trap_abt(cf_trap_frame *tf) {
    if ((tf->spsr & 0x1Fu) == 0x10u) { /* data abort taken from user mode */
        g_user_faults++;
        sched_exit_current_from_trap();
        return;
    }
    con_puts("ABORT FATAL spsr=");
    con_put_hex64((uint64_t)tf->spsr);
    con_puts(" lr=");
    con_put_hex64((uint64_t)tf->lr);
    con_puts(" dfar=");
    con_put_hex64((uint64_t)karch_cp15_read(0x600u));
    con_putc('\n');
    hal_exit(1);
    for (;;) { }
}
#elif defined(CF_MK_ARCH_ARM64)
void mk_trap_timer(cf_trap_frame *tf) {
    (void)tf;
    uint32_t iar = hal_irq_ack();
    uint32_t id = iar & 0x3FFu;
    if (id == 30u) hal_timer_rearm();
    if (id < 1000u) hal_irq_eoi(iar);
    if (id == 30u) sched_on_tick();
}

void mk_trap_sync(cf_trap_frame *tf) {
    uint64_t esr = karch_a64_sysreg_read(A64_ESR_EL1);
    uint64_t ec = (esr >> 26) & 0x3Fu;
    if ((tf->spsr & 0xFu) == 0u) { /* exception taken from EL0 */
        if (ec == 0x15u) { /* SVC from AArch64 */
            mk_syscall_dispatch(tf);
            return;
        }
        g_user_faults++;
        sched_exit_current_from_trap();
        return;
    }
    g_fault_count++;
    tf->elr += 4u; /* undefined/BRK from EL1: skip the faulting instruction */
}
#else
void mk_trap_handler(cf_trap_frame *tf) {
    uintptr_t cause = tf->mcause;
#if defined(CF_MK_ARCH_RV64)
    uintptr_t intbit = (uintptr_t)1 << 63;
#else
    uintptr_t intbit = (uintptr_t)1 << 31;
#endif
    uintptr_t code = cause & 0xFFu;
    if (cause & intbit) {
        if (code == 7u) { /* machine timer interrupt */
            hal_timer_rearm();
            sched_on_tick();
        }
        return;
    }
#ifdef CF_MK_HAS_USER
    if (code == 8u) { /* ecall from U-mode */
        mk_syscall_dispatch(tf);
        return;
    }
    if (((tf->mstatus >> 11) & 3u) == 0u) { /* exception taken from U-mode */
        g_user_faults++;
        sched_exit_current_from_trap();
        return;
    }
#endif
    g_fault_count++;
    if (code == 2u || code == 3u) { /* illegal instruction / breakpoint */
        tf->mepc += 4;
        return;
    }
    con_puts("TRAP FATAL cause=");
    con_put_hex64((uint64_t)cause);
    con_puts(" mepc=");
    con_put_hex64((uint64_t)tf->mepc);
    con_puts(" mtval=");
    con_put_hex64((uint64_t)tf->mtval);
    con_putc('\n');
    hal_exit(1);
    for (;;) { }
}
#endif

#endif /* CF_MK_HAS_SCHED */
#endif
