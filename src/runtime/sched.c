/* The scheduler's decision, as a capability: which actor runs next.
 *
 * An actor is a queue and a piece of code. The queue's emptiness is the actor's
 * readiness bit, and this function turns a readiness mask into the next index to
 * run: the first ready bit at or after `start`, wrapping once. The caller
 * advances `start` past each grant, and that is the whole of round-robin — no
 * actor is starved by a busier neighbour, and no priority has to be configured
 * to prove it.
 *
 * It is policy, not a kernel: no preemption, no time slice, no context to save.
 * The FSMD is the program's loop — decide, run one actor, decide again — which
 * is what makes the same code work natively and as a circuit.
 *
 * Returns 0xFFFFFFFFu when nothing is ready, so a caller can tell "idle" from
 * "actor 31". A program's loop is therefore:
 *
 *     for (;;) {
 *         unsigned ready = (cfrt_fifo_count(q0) > 0u ? 1u : 0u) |
 *                          (cfrt_fifo_count(q1) > 0u ? 2u : 0u);
 *         unsigned i = cfrt_sched_next(ready, cursor);
 *         if (i == 0xFFFFFFFFu) break;
 *         cursor = (i + 1u) & 31u;
 *         handle(i);
 *     }
 *
 * The rules for a LOWERED body: pointer-free arithmetic on the caller's words,
 * no recursion, no libc, and static helpers named per capability.
 */
unsigned cfrt_sched_next(unsigned ready, unsigned start) {
    unsigned i, index;
    if (ready == 0u) return 0xFFFFFFFFu;
    for (i = 0u; i < 32u; i++) {
        index = (start + i) & 31u;
        if ((ready & (1u << index)) != 0u) return index;
    }
    return 0xFFFFFFFFu;
}

/* Actor-facing spelling of the same decision. Both names live in one LOWERED
 * body, so a program that calls either -- or both -- pays for one scheduler. */
unsigned cfrt_actor_next(unsigned ready, unsigned cursor) {
    unsigned i, index;
    if (ready == 0u) return 0xFFFFFFFFu;
    for (i = 0u; i < 32u; i++) {
        index = (cursor + i) & 31u;
        if ((ready & (1u << index)) != 0u) return index;
    }
    return 0xFFFFFFFFu;
}
