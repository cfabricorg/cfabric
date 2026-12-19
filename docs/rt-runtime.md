# Synthesized Runtime Capabilities

CFabric can emit the runtime a program needs instead of linking one. A
**capability** is a function the compiler writes into the circuit netlist on
demand: the program names it, the catalog supplies the signature, and one
emitter produces the body as `Node`s. Because the body is netlist rather than C
text or a static library, the same implementation reaches every backend —
ARM64, x86-64, RV64, wasm32, the JVM target and the Verilog FSMD emitter — with
no per-target code.

```c
#include <stdio.h>

int main(void) {
    unsigned crc = 0;
    crc = cfrt_crc32(crc, 0x61u);   /* no declaration, no header, no library */
    crc = cfrt_crc32(crc, 0x62u);
    printf("%u\n", crc);
    return 0;
}
```

```sh
./cfabric --rt-list
./cfabric program.c
./cfabric --verilog --tb -o program.v program.c
```

## The reserved namespace

Any identifier beginning with `cfrt_` belongs to the compiler. The frontend
scans the token stream after Pass A; a name in the catalog becomes a *defined*
core, and a name that is not is a compile error:

```
cfabric: line 3: unknown runtime capability 'cfrt_nope' (see --rt-list)
```

There is nothing to declare and nothing to link. Because the synthesized core
has internal linkage, each translation unit that calls a capability carries its
own copy — a multi-TU link never sees two definitions.

### The bump allocator

`cfrt_pool_*` is the allocation primitive for a language that needs a heap. The
caller owns the arena, so there is a bound the frontend can state and the
hardware can size:

```c
unsigned pool[64];                 /* 2 header words + 62 words of storage */
unsigned *node;
cfrt_pool_init(pool, 240);
node = cfrt_pool_alloc(pool, 16);  /* 0 when full */
```

| Word | Meaning |
| :--- | :--- |
| `pool[0]` | capacity in bytes |
| `pool[1]` | bytes used |
| `pool[2..]` | storage, four-byte aligned |

There is no `free` by design. A bump allocator plus a reset point is what makes
`cfrt_pool` synthesizable — a real allocator needs free lists, and a free list
needs a shape the frontend cannot bound. For a Lisp reader, a request scope, or
a per-frame arena that is exactly the right lifetime: allocate until done, then
reset. The capacity is rounded down to a multiple of four, and an allocation is
rounded up, so `init(pool, 7)` yields 4 usable bytes.

`cfrt_pool_alloc` returns a pointer rather than an offset so the caller needs no
base arithmetic, and returns `0` on exhaustion so a failure is a compare rather
than a trap.

### Shared block memory and word arenas

Phase 2 adds three reusable `INLINE` capabilities on top of the same model:

- `cfrt_pool8_alloc(pool, bytes, capacity)` is an eight-byte-aligned bump
  allocator for 64-bit word arenas. The caller supplies the capacity, the used
  counter lives at byte offset 0, payload begins at byte offset 8, and it
  returns `0` when the rounded request would exceed the capacity. Because the
  capacity is an argument, a zero-initialized global arena needs no init call.
- `cfrt_block_copy8(dst, src, words)` and `cfrt_block_fill8(dst, words, value)`
  copy/fill bounded 64-bit word ranges and return the word count. Their helper
  cores are kept out of the inliner (`keep_call`) so every call site shares one
  compact loop instead of expanding its own copy loop.

Swift drives both its object and field arenas through `cfrt_pool8_alloc`, and
its dynamic/string/array/field copies through the two block helpers; the
compiler-side capacity check lowers an allocation failure to an explicit
`OP_BREAKPOINT` (native trap, Wasm trap, RTL terminal error state) rather than
continuing with an out-of-arena pointer. The same helpers are available to other
direct-IR frontends through their catalog names. Existing `cfrt_pool_*` stays
unchanged at its documented four-byte alignment.

### The channel

`cfrt_fifo_*` is the one capability that is **not** a circuit. Waiting on another
state machine's ready line is not something the netlist can express, so a
channel is a `RT_PORT` capability: natively it is a bounded queue over the
caller's array, and in RTL the kernel that pushes it grows handshake ports
instead of a body. Up to four kernels may push one channel; one consumes it.

```c
unsigned chan[20];                  /* 4 header words + 16 slots: a global */

unsigned producer(void) {
    unsigned i;
    for (i = 1; i <= N; i++) while (!cfrt_fifo_push(chan, i)) { }
}

unsigned consumer(void) {
    unsigned i, v;
    for (i = 0; i < N; i++) {
        while (cfrt_fifo_count(chan) == 0) { }
        v = cfrt_fifo_pop(chan);
    }
}
```

The consumer loops a **known count**, not `while (count)` — see the rule at the
end of this section.

Natively the channel does **not** reuse the ring. The ring keeps an explicit
occupancy word, and both ends would write it. The channel instead owns two
monotonic counters, one per side, so occupancy is derived (`head - tail`,
wrap-safe) and no word is ever written by both ends; the address is
`counter % depth`, which keeps the capacity exact and does not require a
power-of-two depth. The data write happens before the index is published with a
**release** store, and a consumer **acquires** the index before reading the data.

The fourth header word is the **producer lock**. With more than one producer the
head update is a read-modify-write, so `push` takes a try-lock there first; a
caller that loses reports exactly what a full channel reports, and its retry loop
is the same backpressure contract. A single-producer program never observes
contention, but the exchange is still executed — this is why the channel is no
longer described as lock-free on the write side. The consumer side is unchanged
and never locks.

The **global array is the declaration**. Its name becomes the channel name, the
port prefix and the instance name; its size (`4 + depth` words) gives the depth.
A port capability is never inlined, because inlining would erase the call that
the emitter turns into port drives.

| Side | Ports |
| :--- | :--- |
| producer (each) | `chan_we`, `chan_wdata[31:0]`, `chan_full` |
| consumer | `chan_re`, `chan_rdata[31:0]`, `chan_count` |

In RTL the `cf_fifo_<name>` module grows one write port per producer (`we_0`,
`wdata_0`, `full_0`, …). It grants one writer per cycle, scanning one-hot masks
from the last winner so the grants rotate; a producer that asked and did not win
sees `full`, which is the same signal a full channel gives. The kernels need no
change: their existing `while (!push)` loop is the arbitration protocol.

| Design | LUTs | BRAM |
| :--- | ---: | ---: |
| one producer (SPSC) | 280 | 2 |
| two producers | 355 | 2 |
| three producers | 511 | 2 |

The storage is one ring in every case; the growth is the arbiter and the wider
write mux, which is why BRAM stays flat while LUTs climb.

**Fan-out needs no mechanism.** A subscriber gets its own channel and the
producer writes each one, so the delivery guarantee is the storage — no consumer
can take a message meant for another — and backpressure is per subscriber, which
is what a slow queue should do:

```c
unsigned chan_a[12], chan_b[12];

unsigned producer(void) {
    for (i = 1; i <= 64; i++) {
        while (!cfrt_fifo_push(chan_a, v)) { }
        while (!cfrt_fifo_push(chan_b, v)) { }
    }
}
```

One producer, two subscribers, verified natively and in Verilator (64 items each,
507 LUTs and 4 BRAM for the pair). A kernel already supports several channels,
so this is a pattern rather than a new kind.

### The scheduler: which actor next

An actor is a queue plus a piece of code, and a queue that is not empty is an
actor that is ready. What was missing was the *decision*: with several ready,
which one runs? That is `cfrt_sched_next`, and it is a `LOWERED` capability
rather than a new kind — a loop and a shift, which the HLS subset covers exactly:

```c
unsigned cfrt_sched_next(unsigned ready, unsigned start);
```

It returns the first ready bit at or after `start`, wrapping once, and
`0xFFFFFFFF` when nothing is ready. The caller advances `start` past each grant,
and that is the whole of round-robin: no actor is starved by a busier neighbour,
and no priority has to be configured to prove it.

```c
unsigned cursor = 0, done = 0;
while (done < 24u) {
    unsigned ready = (cfrt_fifo_count(q0) > 0u ? 1u : 0u) |
                     (cfrt_fifo_count(q1) > 0u ? 2u : 0u) |
                     (cfrt_fifo_count(q2) > 0u ? 4u : 0u);
    if (ready != 0u) {
        unsigned i = cfrt_sched_next(ready, cursor);
        cursor = (i + 1u) & 31u;
        handle(i);              /* pop one message, do the actor's work */
        done = done + 1u;
    }
}
```

That loop **is** the scheduler: the FSMD is the program's own `while`, and there
is no context to save because each actor is a `case`, not a separate machine.
What it is not: preemptive, time-sliced, or a place where two actors share a
datapath. Those need a stack per actor and a switch, and nothing in the runtime
needs them yet.

`tests/backends/fpga/test_sched.py` runs three producers and one scheduler:
twenty-four items over three queues, eight each. The scheduler returns the grants
per queue as digits — **888** — which is fairness checked as a number, natively
with four pthreads and in Verilator, and the three-actor design synthesizes to
**790 LUTs and 0 BRAM** including the channels.

`tests/rt/test_rt_caps.py` checks the decision itself, without channels: the
wraparound, the sparse mask, and the idle answer.

`--verilog` emits a `cf_top` for a design that uses channels: one
`cf_fifo_<name>` module per channel, every participating kernel instantiated,
and the sides wired together. All kernels start together and `done` is latched
per kernel — each kernel's own `done` is a one-cycle pulse, so the top reports
completion only after it has seen all of them. `--tb` then emits `tb_cf_top`,
which starts the design and prints the sum of the kernels' return values.

A kernel may be producer or consumer of a channel, not both, and the channel
global may not be touched directly. A channel has **one consumer and up to four
producers**; more producers is a compile error rather than a silently starved
kernel. Pipeline kernels take no parameters and use
no external memory: concurrent machines sharing one memory bus would have no
defined arbitration, so that is a hard error rather than a silent race.

A consumer must loop a known count or poll a flag. A consumer that exits when
the channel is empty races its producer, and that is a property of the program,
not of the channel.

### The actor runtime (S5a)

The actor layer is the runtime-first spelling of the channel plus scheduler
contract, so any frontend can target it before Swift grows `actor` syntax. It
introduces no second mailbox, arbiter or block RAM:

| Capability | Implementation | Contract |
| :--- | :--- | :--- |
| `cfrt_actor_init(chan, depth)` | same port as `cfrt_fifo_init` | Reset a mailbox; returns its depth. |
| `cfrt_actor_send(chan, value)` | same port as `cfrt_fifo_push` | Nonblocking send; `1` stored, `0` when full. |
| `cfrt_actor_recv(chan)` | same port as `cfrt_fifo_pop` | Dequeue one message; check `ready` first. |
| `cfrt_actor_ready(chan)` | channel `count != 0` | `1` when a message is waiting, else `0`. |
| `cfrt_actor_next(ready, cursor)` | same lowered body as `cfrt_sched_next` | Next ready actor, round-robin, wrapping once; `0xFFFFFFFF` when idle. |

Natively the mailbox is the channel's concurrent ring; in RTL the keyword-like
actor calls are recognized as the same `cf_fifo_<name>` port operations, with
`ready` lowering to the channel's count output rather than a separate status
register. A program can call either scheduler spelling, or both: they share one
`LOWERED` body in `src/runtime/sched.c`, appended once.

`tests/backends/fpga/test_actor.py` covers two shapes. A producer sends 128
messages through a depth-8 mailbox while a stateful consumer polls `ready`,
receives and checks that it drains empty: **8256** natively with two pthreads
and in Verilator, one channel module, synthesizing to **311 LUTs and 2 BRAM** on
iCE40. The second has three producer actors and one scheduler that keeps
per-actor counts and sums across grants; it selects with `actor_next` and
returns fairness digits combined with the received sums (**88802508**), again
matching natively and in Verilator. It keeps exactly three `cf_fifo_*` modules
and synthesizes to **1,472 LUTs and 6 BRAM** (3 × 2 BRAM for the actually
consumed message payloads). `make test-rt` additionally checks mailbox
full/empty/wraparound edges, send backpressure and both scheduler spellings in
one translation unit.

The Swift frontend targets this layer in S5b/S5c/S5d: `actor` calls send a
method header, a 32-bit correlation token and two 32-bit words for each `Int`
argument, then execute the matching instance/method case in a shared
dispatcher FSMD that keeps each actor instance's flattened fields in slots.
Each construction site gets a mailbox (`cf_fifo___cf_sw_actor_<Name>_<n>`);
RTL connects `main` and `__actor_dispatch` through one mailbox channel per
instance and a reply channel, and native starts the same dispatcher core in a
pthread. Replies echo the token before the two-word result. `main` keeps an
eight-entry pending table so `async let` can queue calls and `await` can accept
replies out of order; the reply channel is depth 32 so queued request
backpressure cannot deadlock against a full reply queue. The dispatcher scans
ready mailboxes from a rotating cursor, matching the `cfrt_actor_next`
round-robin policy. The restricted subset is documented in
[`swift.md`](swift.md).

Swift S6a/S6b/S6c/S6d arrays add no capability. A bounded `[Int]` value is a
pointer plus live count over fixed per-declaration storage in the data arena.
Literals, subscripts, parameter copies, slices and copies use the existing
64-bit memory operations; array returns use the aggregate return buffer.
`inout [Int]` parameters pass the caller's pointer and count with no private
buffer, so element stores from the callee reach the caller's storage through
the same memory port. A callee that replaces the whole array returns one extra
live count per inout parameter after its nominal return words in the aggregate
return buffer, and the caller writes those counts back into its own count
flops. No capability, port or memory region is added. S6e's array members
(`isEmpty`, `first`/`last`, `contains`, `append`, `insert`, `remove`,
`removeAll`) are ordinary memory loops plus count-slot updates guarded by the
64-element storage; they add no capability either. S7a `String` values are a
pointer plus a character count over one-character words, and literals,
concatenation, comparison and `hasPrefix`/`hasSuffix` are bounded memory loops
as well, so they add no capability. S7b string output is the same 64-bit memory
loop emitting one `putchar` extern call per character. Natively that is libc
`putchar`; in RTL the Verilog backend emits a simulation-only
`$write("%c", byte)` in the call's state, guarded by `ifndef SYNTHESIS`, and
the call returns 0 in hardware. Output therefore costs nothing in synthesis and
no capability, port or memory region is added. Numeric prints keep their
`PRINTF=` diagnostic form. S7c `String` parameters and returns reuse the array
convention: the callee copies each string parameter into its own 64-character
storage, a string return stores pointer and count in the aggregate return
buffer, and the caller copies the returned bytes into per-call-site storage.
No capability, port or region is added. S7d interpolation and `String(Int)` are
also memory loops: integer formatting writes decimal digits backwards with the
existing unsigned divide/modulo ops (so the divider hardware is only paid by
programs that format integers), and interpolation concatenates the literal
chunks and converted pieces through the bounded string concat path.
S7e's `contains`, ASCII `uppercased`/`lowercased`, `replacingOccurrences` and
`+=` are the same bounded memory loops and per-call-site string storage, with
results clamped to the existing 64-character limit; no capability, port or
memory region is added.
S8a generic free functions are monomorphized into ordinary concrete cores: the
frontend infers type arguments at each call site, memoizes instances per
`(generic, type vector)` up to 64, and emits their bodies after top-level code.
Parameters, returns, string/array parameter copies and aggregate return
buffers reuse the existing free-function conventions, so generics add no runtime
capability, port, memory region or backend feature; unused generic definitions
emit no cores. S8b generic methods use the same memoized monomorphization and
emit ordinary method cores with the receiver parameter and existing mutating
write-back/return-buffer layout, adding no capability or backend change either.
S8c generic structs/classes/enums are monomorphized into ordinary concrete type
instances with their fields, enum payload layouts and method/init cores; no new
runtime capability or backend feature is involved. S8d protocol constraints and
associated types are compile-time instantiations/alias substitutions only, with
no runtime witness tables or capability changes; protocols with associated
types cannot be used as existentials in this slice.
S9a/S9b String and array parameters/returns in methods use the same bounded
entry-copy loops, aggregate return buffer and per-call-site return storage as
free functions; protocol dispatch carries the existing tag/pointer plus
flattened arguments, so no capability, port, memory region or backend feature
is added. Generic method/type instances with `T = String` or `T = [Int]` reuse
those same concrete paths.
S10a/S10b stored String/array fields and enum payloads add no runtime
capability, port or backend feature: each write/construction allocates an
immutable block from a dedicated field arena (bounded live-count words) and
stores pointer/count, so shallow value copies remain safe and field writes
replace the block. Protocol String/array properties use the same field words,
array printing uses bounded memory loops, and RTL lowers the field arena and
copy loops through the existing memory port.
S11a optional String/array values reuse the same bounded copy loops and
return-buffer conventions with a leading present tag; optional fields
materialize payloads through the field arena, and optional equality uses
content comparisons. S11b generic completeness stays entirely compile-time:
generic methods inside generic types replay their headers per owner instance,
while same-type `where` equalities and inferred associated-type aliases are
checked or added during parsing/monomorphization with no runtime capability or
backend change.
S12a nested optional chains reuse that representation recursively (one tag
wire per optional level followed by the payload) and mask copies by all tags
on the path; equality descends through both tags before content comparison.
S12b mutable field lvalues reuse the field arena without a new backend
capability: a field/String/array mutation allocates a fresh writable block,
copies the live count, mutates the private copy and writes its pointer/count
back to the struct slot or class field, preserving struct copy independence
and class alias visibility. Rvalue field mutation, actor fields and `inout`
field borrowing remain diagnosed.
S13a generic initializers stay entirely compile-time: concrete and generic
class initializers reuse generic method instantiation, class construction and
existing field/aggregate lowering, with no runtime capability or backend
feature.
S13b generic protocol methods/defaults also stay compile-time: existential
calls infer requirement arguments and dispatch by the existing protocol tag;
each conformer's generic implementation/default is monomorphized into ordinary
cores with the existing boxed-value/class/struct/enum dispatch paths.
`for-in` over ranges/arrays lowers to ordinary loops. Non-actor RTL reaches the
shared memory port; actor programs reject arrays because their kernels cannot
share that bus. Protocol-extension defaults add no capability either: each
default body is one ordinary core taking the protocol tag/pointer plus method
arguments, and type-tag dispatch falls back to it when a conformer omits the
requirement.

### A boolean in a wide context

The push result is `!full`, and it was first emitted as `~full`. On a 1-bit wire
inside a wide assignment, `~` yields `0xFFFFFFFE` — truthy — so a full channel
looked writable, one item was dropped per full-channel pass, and the consumer
waited for it forever. The failure looked size-dependent (a depth-16 channel
deadlocked above 46 items, depth 20 was fine) only because it needs the producer
to evaluate a push on a cycle where the channel happens to be full; with a
deeper channel the timing rarely lines up.

`tests/backends/fpga/test_fifo.py` now pushes 128 items through a depth-16
channel, so it is full most of the time.

### Cost of a channel

A two-kernel pipeline with one depth-16 channel synthesizes to **280 LUTs and
2 block RAMs** on iCE40 (`synth_ice40`, `nextpnr-ice40` semantics), measured by
`tests/backends/fpga/test_fifo.py` alongside the simulation. That file also
drives the capacity edges — exactly full and one past it — and checks that the
design elaborates without latches: every channel output is driven in the
combinational default, because a signal assigned only inside one state infers a
latch that Yosys rejects.

### LOWERED: a C body that becomes a circuit

`CORE` compiles C for the host; `INLINE` is hand-written emitters. Between them
there was a gap: a body that is *C* and also *a circuit*. `LOWERED` closes it, and
it needs no new emission machinery — only a different place to put the source.

The pipeline scans the program for `cfrt_` names *before lexing*, appends the
bodies it finds to the end of the program's own translation unit, and compiles
one TU. The frontend then sees ordinary functions, so calls resolve with no new
call convention, and the HLS emitter sees one netlist.

```c
printf("%u\n", cfrt_lisp_vm(code, 6));   /* 7 natively, 7 in Verilator */
```

The rules a body must follow are the HLS subset, and the emitters already report
violations: pointer-free arithmetic on the caller's words, no recursion, no
libc, static helpers named per capability (everything is one TU). What it costs
on native is a real number, not an adverb: the Lisp VM is 476 nodes and compiles
in about half a millisecond, against one call for the `CORE` version.

`cfrt_lisp_vm` is the first capability on this path. Its instruction set is
`src/runtime/lisp/lisp_isa.h`, which `tools/gen_core_unit.py` inlines into *both*
generated units — the compiler in `lisp_core.c` writes these words and the
evaluator reads them, one table and no convention to drift:

| opcode | meaning | opcode | meaning |
| :--- | :--- | :--- | :--- |
| 0 `NUM` | push a constant | 6 `JMP` | jump |
| 1 `ADD` | pop two, push one | 7 `HALT` | stop; result is the top |
| 2 `SUB` | | 8 `LOAD` | push a slot |
| 3 `MUL` | | 9 `STORE` | pop into a slot |
| 4 `LT` | | 10 `CALL` | push a return address, open a frame |
| 5 `JZ` | jump if the popped value is zero | 11 `RET` | return, leaving the result |
| | | 12 `DIV` | quotient; zero when the divisor is zero |
| | | 13 `MOD` | remainder |
| | | 14 `POP` | drop the top value |
| | | 15 `CALLABLE` | clear a value's closure marker |
| | | 16 `ENV_OF` | shift a closure value down to its environment |
| | | 17 `CAPTURE` | pop one value into the environment |
| | | 18 `CLOSURE` | build the value naming the environment just captured |
| | | 19 `ENV_LOAD` | push an environment word |
| | | 20 `TAILCALL` | reuse the frame and return address; jump to the entry |
| | | 21 `AND` 22 `OR` 23 `XOR` | bitwise operations |
| | | 24 `SHL` 25 `SHR` | shift; `SHR` is logical and the count is masked to 5 bits |
| | | 26 `VNEW` 27 `VGET` 28 `VSET` | bump-allocated fixed vector heap (64 words, zeroed on allocation; out of range reads 0) |

The instruction word is five opcode bits and a 27-bit payload. Opcodes 15–19
exist only in the capture evaluator described below; the base evaluator uses
0–14 plus 20 `TAILCALL`, 21–25 bitwise and 26–28 vectors. The extra decode
pushed the two-word program from 4,588 to 5,144 and 6,323 LUTs while the VM's
frame and heap were register-backed; with synchronous core-local BRAM (see the
price table) it is 4,623 LUTs and four `SB_RAM40_4K` blocks. Those opcodes are
what make a loop written
as tail recursion constant depth (`(loop 100000 0)` is one frame in the VM,
where a non-tail call of depth 8 is still the bound). The direct IR lowering
emits `OP_CORE_TAIL` and the ordinary bitwise IR ops for the same positions.
`(>> -1 1)` is `2147483647` in both paths: the shift is logical on the 32-bit
word.

The base evaluator's values are raw 32-bit fixnums, so its comparisons and
division are **signed**: `(< -1 0)` has to be true, and `(/ -7 2)` has to be `-3`.
Two details follow from that and from the 27-bit payload: `NUM` sign-extends what
it pushes, and `LT` compares signed. Division by zero is defined as zero rather
than left to whatever the hardware does, so the host evaluator and the circuit
answer the same thing.

`DIV` and `MOD` share **one** divide: the remainder is the dividend minus the
quotient times the divisor, so both opcodes cost one pass through the sequential
divider. A program that never divides still pays for the divider, because the
opcodes are in the interpreter.

`POP` exists for one case: a call through a value where the value names no
function, so the arguments it pushed have to go before the expression answers
zero.

A slot below eight names the current call's frame — its parameters, stored by the
prologue — and a slot at or above it names a program global. A call pushes its
arguments on the value stack; the callee's prologue pops them into slots, so the
convention needs no register ABI. Every bound is a compile-time number the arrays
are declared from: 8 parameter slots, 16 globals, call depth 8, 16 values. The
compiler's own limits are 16 forms and 8 functions per program; a program outside
them returns zero instructions and the `CORE` evaluator answers instead.

The split is the honest one for hardware: **reading needs text and recursion, so
the reader and the compiler stay on the host** (`cfrt_lisp_compile`, a `CORE`
capability, emits bytecode from a program), and **the evaluator is the circuit**.
A program can therefore do the whole thing, with bindings and calls:

```c
define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1)))))
n = cfrt_lisp_compile(heap, text, code, 64);
printf("%u\n", cfrt_lisp_vm(code, n));      /* 120 for (fact 5), natively and in Verilator */
```

`define` of a lambda becomes a global slot and a `JMP` over the body; parameters
become frame slots; a call is an address with a compile-time arity check.
Recursion works because the name is a binding rather than a value.

**A function is a value: its index.** Writing a function's name where a value was
expected emits `NUM <index>` instead of failing, and a call whose operator is a
parameter or a variable becomes a **dispatch**: the compiler tests the value
against each function of the right arity and puts a direct `CALL` in each arm,
with `POP`s and a zero when nothing matches.

```lisp
(define sq    (lambda (n) (* n n)))
(define twice (lambda (f x) (f (f x))))
(twice sq 3)                                    ; 81, native and in Verilator
```

That is why the machine has no indirect call: eight functions is a short enough
list to test, and the tests are bytecode, not hardware. A dispatch needs one spare
frame slot to hold the callee; a program that has none falls back to the `CORE`
evaluator like any other out-of-subset form.

**A closure is a value with an environment.** A lambda that reads an enclosing
frame becomes a second evaluator, because capture needs a representation that
numbers do not have. The capture machine tags the low bit of every value: a
fixnum is `n << 1`, so it is even, and a closure is
`(environment << 9) | (function << 1) | 1`, so it is odd. A number can never be
mistaken for a captured frame. Constant shifts are wiring on the circuit, but the
tags and the environment are not free — the price table below is why capture is a
separate capability:

```lisp
(define make-adder (lambda (x) (lambda (y) (+ x y))))
(define add3 (make-adder 3))
(define add4 (make-adder 4))
(+ (add3 1) (add4 1))                           ; 9: two environments, not 8
```

The environments live in a 16-word bump-allocated array inside the VM. At a
creation site the compiler pushes each captured name and emits one `CAPTURE` per
value; `CLOSURE` then pushes the word that names the start of the record. A call
carries an environment word, `CALL` saves it with the return address, and
`ENV_LOAD` reads the callee's frame. So two live closures from the same creation
site keep two different frames, a closure passed to another function still finds
its own environment, and a closure in a closure works. Running out of the 16
words yields `0`, which dispatches to nothing, rather than a truncated
environment. `set!` through a captured binding is not in the subset and is
reported as such.

The compiler picks the dialect after it has collected every lambda's free names:
one capturing lambda selects the tagged machine for the whole program.
`cfrt_lisp_captures` reports that choice, and the `.lisp` frontend — or a C
program driving the compiler — calls `cfrt_lisp_vm_capture` instead of
`cfrt_lisp_vm`. A program that never closes over a frame never mentions the
capture capability, so it never synthesizes it.

### The `.lisp` frontend

CFabric reads Lisp directly. The generated program prints its value and
returns it, so stdout and the testbench's `RESULT=` agree.

```sh
cfabric examples/lisp/fact.lisp                  # 120, through the JIT
cfabric --verilog --tb examples/lisp/fact.lisp   # PRINTF=120, RESULT=120 in Verilator
cfabric --stats --size-report bench/lisp/fib.lisp
cfabric --density --exe -o fib bench/lisp/fib.lisp
wc -c fib
```

`--size-report` measures generated machine code. The executable also contains
headers, data and linker metadata. For a single Lisp program targeting x86-64
or AArch64 ELF, `--density` selects CFabric's built-in executable writer. It
produces a small, fixed-address executable that still uses the system libc.
Leave off `--density` for the usual host link with position-independent output
on Linux. Explicit `-fPIC`, package libraries, function GC and parallel runtime
links keep the host linker.

The frontend compiles the forms to bytecode with the reader and compiler from
`src/runtime/lisp/lisp_core.c`. It omits the tree evaluator and printer from
the compiler's own copy. `src/frontend/lisp/lisp_ir.c` checks stack depths in
one forward pass and lowers the words **directly to CFabric IR**. It creates
slots for parameters, referenced locals and stack values live at a branch.
Only vector programs reserve a vector heap. Arithmetic wraps at 32 bits and
division by zero yields zero.

Native self tail calls update the parameters and branch to the function
entry. Wasm uses `return_call`. Both arms of a tail-position `if` can return
directly, which lets the native optimizer turn factorial and sum of squares
into accumulator loops. In Fibonacci one recursive call remains per iteration.
Use `--netlist` to inspect the result and `CF_NO_OPT=1` to disable the IR
optimizer.

On RTL, recursive programs use an **explicit hardware stack**. The frontend
emits one core with 32 activation records in core-local BRAM. Calls advance
the frame pointer and jump to the callee. Returns dispatch on a saved call
id. Tail calls reuse the current record. Stack accesses are volatile to
preserve their ordering.

Capturing closures use `cfrt_lisp_vm_capture`. Set `CF_LISP_VM=1` to run
the corresponding VM for comparison within its stack limits. The JIT and
object writers can initialize the bytecode array as data. RTL needs explicit
stores to initialize memory, and debug builds retain them for source lines.

The compiler names the failing form when a program exceeds the bytecode subset.

```
cfabric: examples/lisp/unsupported.lisp:1: lisp: form '(define pair (lambda (x) (quote (1 2))))' is outside the bytecode subset
```

Comments (`;` to the end of the line) are the reader's. `make test-lisp` runs
`fact`, a call through a value, two live closures, a nested closure, an inline
program, one Verilog design per dialect, and the refusal above; it is part of
`make test-portable`.

`let` and `set!` cost no opcode at all. A `let` binding is a frame slot the
compiler allocates — inits are emitted in the enclosing scope and the names enter
the slot table only afterwards, so bindings are parallel and an inner `let`
shadows a parameter; the slot ends with the body. Assignment is a `STORE`
followed by the `LOAD` that makes the expression worth its value. Widening the
frame from four slots to eight, which is what gives `let` room, measured **one
LUT** more on the same design at the time — the arrays were register files then
and the address width was already there; the VM's frame is now a local BRAM.

### The price of each capability

Choosing a capability should be an informed decision, so the price is measured
rather than described. `make rt-area` (`tools/rt_area.py`) compiles one small
complete kernel per capability with `--verilog` and synthesizes each one twice:
Yosys `synth_ice40` and `synth_xilinx -family xc6s -flatten` for the XC6SLX9 on
the Mimas V2. The `empty` row is the harness itself, a loop with no capability;
the last column subtracts it from the LX9 single-kernel rows. The Lisp rows are
whole `.lisp` programs, including the array of words and the loop that loads
them. `LX9 LUTs` counts Yosys `LUT1`-`LUT6` primitives, `LX9 RAMB` counts
`RAMB*` block-RAM cells and `LX9 LUTRAM` counts distributed `RAM*` cells.

| capability | kind | iCE40 LUTs | iCE40 BRAM | LX9 LUTs | LX9 RAMB | LX9 LUTRAM | LX9 over empty |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `empty` | the harness: a loop, no capability | 103 | 0 | 110 | 0 | 0 | +0 |
| `local array (64 x u32)` | core-local BRAM, sync read + wait state | 316 | 4 | 224 | 0 | 8 | +114 |
| `cfrt_crc32` | INLINE | 152 | 0 | 128 | 0 | 0 | +18 |
| `cfrt_sat_add_i16` | INLINE | 180 | 0 | 141 | 0 | 0 | +31 |
| `cfrt_ring_*` | INLINE, four entry points | 700 | 0 | 477 | 0 | 0 | +367 |
| `cfrt_pool_*` | INLINE, four entry points | 287 | 0 | 124 | 0 | 0 | +14 |
| `cfrt_sched_next` | LOWERED | 193 | 0 | 177 | 0 | 0 | +67 |
| `cfrt_fifo_*` | PORT: two kernels + one module | 283 | 2 | 207 | 0 | 6 | n/a |
| `lisp IR (sq 7)` | direct IR, folded | 5 | 0 | 4 | 0 | 0 | -106 |
| `lisp IR (fact 10)` | direct IR, explicit stack | 2,369 | 4 | 803 | 2 | 0 | +693 |
| `swift IR (fib 8)` | direct IR, explicit stack | 1,253 | 4 | 903 | 2 | 0 | +793 |
| `swift IR (mutual even/odd 10)` | direct IR, SCC stack + wrappers | 2,557 | 8 | 1,936 | 4 | 0 | +1,826 |
| `swift IR (mutual locals 4)` | direct IR, SCC stack, live locals | 1,928 | 8 | 1,506 | 2 | 0 | +1,396 |
| `cfrt_lisp_vm (2 words)` | LOWERED, a literal | 4,623 | 4 | 2,449 | 2 | 0 | +2,339 |
| `cfrt_lisp_vm (fact 5)` | LOWERED, recursion | 4,661 | 4 | 2,460 | 2 | 0 | +2,350 |
| `cfrt_lisp_vm (fib 8)` | LOWERED, the largest base program | 4,692 | 4 | 2,446 | 2 | 0 | +2,336 |
| `cfrt_lisp_vm_capture (two adders)` | LOWERED, tagged + environments | 6,544 | 4 | 3,159 | 2 | 0 | +3,049 |

Measured with Yosys 0.71+post on the kernels in `tools/rt_area.py`; the last
digit moves with the tool, the shape does not. Six readings matter:

- **The base Lisp VM fits a 5k part again.** Its frame, call stack, globals and
  64-word vector heap now live in four `SB_RAM40_4K` blocks, and the two-word
  program is **4,623 LUTs** (down from 6,323 when that storage was registers),
  about 88% of an iCE40 UP5K (5,280) and comfortably under the LX9's 5,720.
- **Capture is a second capability, not a tax on the first.** The tagged
  evaluator is **6,544 LUTs and 4 BRAM** on iCE40, about 1,900 more than the
  base one, and 3,159 LX9 LUTs plus 2 `RAMB8BWER`; it is synthesized only when
  the program closes over a frame. On a 5k part that is the difference between
  fitting and not; on the LX9 it fits. This is why `cfrt_lisp_captures` exists:
  the compiler reports the dialect, so the program names the machine it actually
  needs.
- **The machine is mostly not the arithmetic.** The `(fib 8)` design measured
  3,524 LUTs before the divider existed, so the divider and the exact-width
  multipliers are roughly 1,000 LUTs of the total -- paid by every program,
  because the opcodes live in the interpreter.
- **A channel is cheaper than a ring in the same kernel** (283 LUTs and 2 BRAM
  for two kernels and the module, against 597 LUTs for the inlined ring). The
  PORT kind moves the queue out of the caller's logic into a block RAM module;
  on Spartan-6 Yosys maps the same depth-8 queue to six distributed `RAM32M`
  cells because it is too small for a block RAM, which is why that row shows
  `0 RAMB, 6 LUTRAM` rather than no memory.
- **Recursive RTL has a measured price too.** The explicit-stack Lisp
  `fact 10` design is 2,369 LUTs and 4 BRAM on iCE40 (803 LUTs and 2 RAMB on
  LX9), and recursive Swift `fib 8` is 1,253 LUTs and 4 BRAM (903 and 2 on LX9).
  SCC-lowered Swift mutual `even`/`odd` is 2,557 LUTs and 8 BRAM (1,936 LUTs and
  4 RAMB on LX9, +1,826 over empty), while the non-tail mutual pair with live
  locals is 1,928 LUTs and 8 BRAM (1,506 LUTs and 2 RAMB, +1,396). The merged
  SCC core saves both functions' slots and live wires per activation, which
  doubles the iCE40 activation-stack BRAM count relative to single-function
  `fib`; all three Swift recursive designs fit the LX9 budget, and the Lisp
  stack core plus both mutual designs fit an iCE40 UP5K's 5,280 LUTs.
- **The Mimas V2 budget is the XC6SLX9**: 5,720 slice LUTs, 11,440 flip-flops,
  32 x 18 Kb = 576 Kb block RAM, 16 DSP48A1 and 200 I/O. The page's sample
  projects calibrate "small" as roughly 30-80 LUTs (LED blinker ~30, button
  debouncer ~50, UART transmitter ~80); the INLINE capabilities here sit in that
  range, while the interpreter only earns its keep when the program itself
  would be much larger. The LX9 column is conservative: Yosys emits a mix of
  LUT1-LUT6 primitives and does not pack pairs into one LUT6.

The `local array (64 x u32)` row is the memory proof: 316 LUTs and four
`SB_RAM40_4K` on iCE40, down from 1,727 LUTs and zero BRAM when the local read
was asynchronous; on LX9 the same 256-byte array is eight distributed `RAM32M`
cells, while the VM's larger frame crosses Yosys's threshold and becomes two
`RAMB8BWER`. A core can keep its private stack frame in local BRAM while pointer
parameters and globals still use the external memory port; if a stack address
escapes to another core or a global, that core falls back to shared memory.

`CORE` capabilities have no RTL form and no row: `--rt-list` marks them
`[native only: compiled C]`.

`make test-rt` compiles eleven expressions and thirteen programs — `fact`, `fib`,
a global read from inside a function, `let` with shadowing, `set!` on a global
across calls, `set!` on a local, `gcd`, a negative division, two calls through a
value, two live closures, a closure passed to another function, and a capture of
a `let` binding — embeds the emitted words in a program that *only* calls the
lowered VM for the dialect the compiler chose, and compares three answers: the
`CORE` evaluator on the source, the lowered VM natively, and the lowered VM in
Verilator.

A body's text is appended after the user's file, so a diagnostic inside one would
otherwise name a line the user cannot find. The pipeline registers each body's
line range as it appends it, and `cf_die` names the capability instead:
`cfabric: cfrt_lisp_vm:82: unexpected token in expression`. The number counts
into the capability's generated text, header included.

## Why netlist, not generated C

Generating C and compiling it as a **separate** translation unit would need a
second pipeline run and a link step that does not exist on `--verilog`. Emitting
nodes instead means:

- the optimizer sees the runtime like any other code, so it is scheduled,
  inlined and register-allocated with the program;
- the Verilog emitter turns a capability into an ordinary module through the
  `OP_CORE_CALL` instantiation path;
- there is no ABI boundary and no symbol to resolve, so the same code works on
  bare metal and in the JIT.

`CORE` is the deliberate exception, and the objections above are its price: it
*is* a second translation unit, a second pipeline run and a symbol resolved
through the host. That is acceptable only because it is native-only — a
capability that a hardware kernel could call may never take that path.

`LOWERED` takes the third route: the source is *appended to the program's own
translation unit* before it is lexed, so there is no second unit and no link
step. The objections above do not apply, which is why the same body reaches
every backend. The cost moves instead to the subset — pointer-free,
recursion-free, no libc — and to the fact that the body is compiled with the
program rather than ahead of time.

## The catalog

| Capability | Signature | Notes |
| :--- | :--- | :--- |
| `cfrt_crc32` | `u32(u32 crc, u32 word)` | Incremental CRC-32 over one byte, zlib-compatible: `cfrt_crc32(0, 'a')` is `0xE8B7BE43` and results chain. Eight rounds unrolled, no memory, no state. |
| `cfrt_sat_add_i16` | `i32(i32 a, i32 b)` | Saturating 16-bit add clamped to `[-32768, 32767]`, branch-free (`OP_MUX`). |
| `cfrt_ring_init` | `u32(u32 *ring, u32 cap)` | Resets a ring over `ring[0..]` and returns `cap`. |
| `cfrt_ring_push` | `u32(u32 *ring, u32 value)` | Appends one word; `1` stored, `0` when full. |
| `cfrt_ring_pop` | `u32(u32 *ring)` | Removes one word; `0` when empty, so check `cfrt_ring_count` first. |
| `cfrt_ring_count` | `u32(u32 *ring)` | Words currently buffered. |
| `cfrt_pool_init` | `u32(u32 *pool, u32 bytes)` | Resets an arena over `pool[0..]`, returns its byte capacity (rounded down to 4). |
| `cfrt_pool_alloc` | `u32 *(u32 *pool, u32 bytes)` | Bump-allocates `bytes`, four-byte aligned; `0` when full. |
| `cfrt_pool_used` | `u32(u32 *pool)` | Bytes handed out since `init`/`reset`. |
| `cfrt_pool_reset` | `u32(u32 *pool)` | Hands every allocation back; returns the capacity. |
| `cfrt_pool8_alloc` | `u32 *(u32 *pool, u32 bytes, u32 capacity)` | Eight-byte-aligned bump allocation with used counter at offset 0 and payload at offset 8; `0` when full or on overflow. |
| `cfrt_block_copy8` | `u32(u64 *dst, u64 *src, u32 words)` | Copies `words` 64-bit words forward; returns `words`. Shared helper core. |
| `cfrt_block_fill8` | `u32(u64 *dst, u32 words, u64 value)` | Fills `words` 64-bit words with `value`; returns `words`. Shared helper core. |
| `cfrt_fifo_init` | `u32(u32 *chan, u32 depth)` | Resets a channel; returns its depth. |
| `cfrt_fifo_push` | `u32(u32 *chan, u32 value)` | Enqueues one word; `1` stored, `0` when full. |
| `cfrt_fifo_pop` | `u32(u32 *chan)` | Dequeues one word; check `cfrt_fifo_count` first. |
| `cfrt_fifo_count` | `u32(u32 *chan)` | Words currently buffered. |
| `cfrt_sched_next` | `u32(u32 ready, u32 start)` | Round-robin: the first ready bit at or after `start`, wrapping once; `0xFFFFFFFF` when nothing is ready. **LOWERED** (`src/runtime/sched.c`). |
| `cfrt_actor_init` | `u32(u32 *chan, u32 depth)` | Resets an actor mailbox; returns its depth. **PORT** (same channel as FIFO). |
| `cfrt_actor_send` | `u32(u32 *chan, u32 value)` | Nonblocking send; `1` stored, `0` when full. **PORT** (same channel as FIFO). |
| `cfrt_actor_recv` | `u32(u32 *chan)` | Dequeues one message; check `cfrt_actor_ready` first. **PORT** (same channel as FIFO). |
| `cfrt_actor_ready` | `u32(u32 *chan)` | Whether the mailbox has a message (`count != 0`). **PORT**. |
| `cfrt_actor_next` | `u32(u32 ready, u32 cursor)` | Round-robin next ready actor; actor-facing alias of `cfrt_sched_next`. **LOWERED**. |
| `cfrt_gc_init`, `cfrt_gc_set_trace`, `cfrt_gc_set_root`, `cfrt_gc_set_stress`, `cfrt_gc_alloc`, `cfrt_gc_mark`, `cfrt_gc_collect` | `void *(void)`, `void(void *, void *, void *, void *)`, `void(void *, void *)`, `void(void *, u32)`, `void *(void *, u64, u32)`, `void(void *, void *)`, `void(void *)` | Shared precise mark-sweep tracing GC: heap creation, trace/cleanup/root hooks, stress switch, sized allocation, marking and collection. **CORE**; see [The shared tracing GC core](#the-shared-tracing-gc-core). |
| `cfrt_fiber_create`, `cfrt_fiber_resume`, `cfrt_fiber_yield`, `cfrt_fiber_switch`, `cfrt_fiber_done`, `cfrt_fiber_free` | `void *(void *, void *, u64)`, `void *(void *, void *)`, `void *(void *)`, `void(void *, void *)`, `u32(void *)`, `void(void *)` | Shared stackful fiber runtime with native arm64/x64 context switches, symmetric transfer and portable host fallback. **CORE**; see [The shared fiber/context runtime](#the-shared-fibercontext-runtime). |
| `cfrt_omap_create`, `cfrt_omap_free`, `cfrt_omap_get`, `cfrt_omap_set`, `cfrt_omap_count`, `cfrt_omap_key_at`, `cfrt_omap_val_at` | `void *(u64, u64, void *, void *)`, `void(void *)`, `void *(void *, void *)`, `void *(void *, void *, void *)`, `u64(void *)`, `void *(void *, u64)`, `void *(void *, u64)` | Shared insertion-ordered hash map over caller hashing/equality callbacks and cached key hashes. **CORE**; see [The shared ordered map core](#the-shared-ordered-map-core). |
| `cfrt_utf8_count`, `cfrt_utf8_decode_len`, `cfrt_utf8_decode`, `cfrt_utf8_encode_len`, `cfrt_utf8_encode`, `cfrt_utf8_cp_to_byte`, `cfrt_str_hash`, `cfrt_str_find`, `cfrt_str_contains` | `u64(void *, u64)`, `u64(u8)`, `i32(void *, u64)`, `u64(i32)`, `u64(i32, void *)`, `u64(void *, u64, u64)`, `u64(void *, u64)`, `u64(void *, u64, void *, u64)`, `u32(void *, u64, void *, u64)` | Shared UTF-8 code-point/byte helpers and FNV-1a/substring string primitives. **CORE**; see [The shared UTF-8 and string helpers](#the-shared-utf-8-and-string-helpers). |
| `cfrt_ic_get`, `cfrt_ic_clear` | `void *(void *, u64, u64, void *)`, `void(void *)` | Shared two-way inline-cache lookup/resolve/clear protocol. **CORE**; see [The shared inline-cache core](#the-shared-inline-cache-core). |
| `cfrt_ts_*` (26 helpers) | boxed values, strings, arrays, objects, JSON, bigint and host modules | The complete TypeScript runtime as catalog text. **CORE**; see [One runtime, compiled on demand](#one-runtime-compiled-on-demand). |
| `cfrt_lisp_init` | `u32(u32 *heap, u32 cells)` | Resets a caller-owned Lisp cell heap. **CORE**. |
| `cfrt_lisp_eval` | `u32(u32 *heap, void *text)` | Reads and evaluates one form in the heap. **CORE**. |
| `cfrt_lisp_compile` | `u32(u32 *heap, void *text, u32 *code, u32 cap)` | Reads a program and emits bytecode; returns the word count, or 0 outside the subset. **CORE**. |
| `cfrt_lisp_captures` | `u32(void)` | Whether the last `cfrt_lisp_compile` needs the capture evaluator. **CORE**. |
| `cfrt_lisp_to_int` | `i32(u32 value)` | Decodes a fixnum result; `0` for any other value. **CORE**. |
| `cfrt_lisp_print` | `u32(u32 *heap, u32 value, void *out, u32 cap)` | Formats a value into the caller's buffer. **CORE**. |
| `cfrt_lisp_vm` | `u32(u32 *code, u32 count)` | Evaluates a bytecode program in the untagged dialect. **LOWERED**. |
| `cfrt_lisp_vm_capture` | `u32(u32 *code, u32 count)` | The same, with tagged values and 16 captured words. **LOWERED**. |
| `cfrt_mix32` | `u32(u32 a, u32 b)` | 32-bit hash combine. **CORE**: implemented as C in the catalog, compiled and bound by the compiler. |

`--rt-list` prints them.

### The ring buffer

`cfrt_ring_*` is the first capability with state, and it takes the state from
the caller: an array of 32-bit words that the program declares.

```c
unsigned ring[16];                     /* 4 header words + 12 slots */
cfrt_ring_init(ring, 12);
cfrt_ring_push(ring, packet);
while (cfrt_ring_count(ring)) use(cfrt_ring_pop(ring));
```

| Word | Meaning |
| :--- | :--- |
| `ring[0]` | capacity |
| `ring[1]` | write index |
| `ring[2]` | read index |
| `ring[3]` | occupancy |
| `ring[4..]` | data |

The explicit occupancy word is why the ring holds exactly `cap` words; a
head/tail-only ring can distinguish full from empty only by wasting a slot.
Keeping the header in the array is also what makes it synthesizable: the
capability owns no static state, so a kernel that declares the array keeps the
whole ring in local BRAM.

## Adding a capability

Three edits, all in one place plus its callers' expectations:

1. An id in `src/ir/rt_caps.h`.
2. An entry in `s_caps[]` in `src/ir/rt_caps.c`: name, return/parameter base
   types, and a summary.
3. An emitter in `src/ir/rt_caps.c`. Start from the helpers `rt_param(slot)`,
   `rt_const(v)`, `rt_bin(op, a, b, bits, unsigned)` and finish with `OP_RET` on
   the result wire.

A `CORE` capability replaces step 3: the entry sets `kind = CF_RT_KIND_CORE` and
carries the C source in `.source`, and nothing is emitted. The frontend registers
the signature as an ordinary prototype and the unit's code is bound to it by
address. Nontrivial CORE runtimes are written as ordinary C under
`src/runtime/` and generated into their committed `.inc` unit with
`tools/gen_core_unit.py`; `test-rt` fails if the generated file is stale.

The registration in `src/frontend/c/c_synth.c` is generic: it reads the
signature, allocates one Flip-Flop per parameter (parameters occupy slots
`0..n-1`, the same convention every frontend uses), sets the HLS widths, and
calls the emitter. Nothing else needs to know the capability exists.

Rules the emitters follow:

- Read parameters with `OP_FFLOP_RD` and the parameter index.
- Mask incoming integers to their declared width; the ABI may leave junk above
  it.
- Prefer `OP_CMP` against a constant wire over `OP_CMP_IMM`; negative immediates
  are not encodable by every backend's compare-immediate form.
- Set `cf_ir_set_node_bits()` on results so the RTL stays narrow.

## Target policy

A capability declares whether it has an RTL form. A capability without one is
reported rather than silently miscompiled when a Verilog kernel requests it, and
the same rule keeps a tracing collector off the retro targets. `CORE`
capabilities are native-only by construction; `--rt-list` marks them `[native
only: compiled C]`.

## CORE: capabilities the netlist cannot carry

Everything above is `INLINE`, `LOWERED` or `PORT`: netlist, one body, every
backend.
Some runtimes cannot be nodes at all — the TypeScript runtime is 821 lines of C
that allocates, reference-counts and builds hash tables. `CORE` is the third
realization: **the catalog holds C source, the compiler compiles it with its own
frontend, and the result is bound into the image.**

```c
printf("%u\n", cfrt_mix32(1u, 2u));   /* still no header and no library */
```

```sh
CF_RT_CORE_TRACE=1 ./cfabric program.c
[rt-core] cfrt_mix32 @ slab+0
[rt-core] unit program.c: 96 bytes
```

Three hosts compile that unit, because all three already have somewhere to put
the code:

| Output | How the unit is bound |
| :--- | :--- |
| JIT | `cf_rt_core_prepare()` (or the group variants `cf_rt_core_prepare_group()`/`cf_rt_core_prepare_groups()`) compiles catalog text into a fresh slice at the top of the slab, advances the cursor, and registers each entry point with `cf_add_symbol()` — the table the resolver consults first. |
| `--exe` | on supported hosted targets (macOS arm64/x64, Linux arm64/x64) CFabric links the program and CORE unit in-process with its self-contained Mach-O/ELF writers (in-memory object/snapshot merge, or C unit fusion on x64); `--linker=system` and unsupported link shapes fall back to the external `cc` path with `cf_rt_core.o` as a second object. |
| `--link` | it is one more translation unit in the in-process link; the references are already recorded as relocations, so the unit can be compiled last and `cf_link_finalize()` resolves it. |

Frontend-owned runtimes select their CORE text explicitly: TypeScript uses
`cf_rt_core_group_text(CF_RT_GROUP_TS)` (reduced with
`cf_rt_core_symbols_text()` during hosted links), Wren native selects the GC,
fiber, map, UTF-8/string, inline-cache and aux sequence-helper groups with
`cf_rt_core_groups_text()` and only prepares the groups its program needs, and
the shared runtime sources are generated into committed `.inc` units by
`tools/gen_core_unit.py` (with `tools/gen_wren_rt.py` for the Wren standard
runtime) and kept in sync by `test-rt` freshness checks on the generated core
units. Reduced CORE units rely on the optimizer's root-reachability dead static
pruning: a prelude helper that is not reachable from the selected capability
roots is discarded together with its callees, so optional capability symbols
(such as TypeScript BigInt formatting) do not leak as undefined imports.

The scan reads the source, not the preprocessed text: a call produced by a macro
in an included header is reported as an unresolved symbol rather than guessed at.

It is **native-only by construction**, and that is the rule to keep:

> A capability that a hardware kernel can call must be `INLINE`, `LOWERED` or
> `PORT`. `CORE` is for what has no circuit.

`-c` is the one native mode that cannot carry a general CORE unit — one object
is one unit, and a CORE capability is a second one — and `--verilog` has no link
step at all. Both say so at the call site rather than leaving a symbol for a
backend to trip over. Wren-native `-c` is the deliberate exception: it emits an
object that references its selected CORE symbols so the caller can link the
matching CORE object alongside it. The diagnostic is:

```
cfabric: line 3: runtime capability 'cfrt_mix32' is CORE: it is compiled C with
no netlist body, so it needs a native link step (JIT, --exe or --link); not -c
or --verilog
```

`cfrt_mix32` was the first capability on this path. It is deliberately small:
the mechanism is what was being proven, and the bytes are the measurement — 96
bytes of machine code for the unit, with no archive staged and no `-l` on any
link line. The TypeScript runtime, Lisp runtime and shared Wren runtime groups
followed the same path; see [`rt-roadmap.md`](rt-roadmap.md) for the sequence.

### One runtime, compiled on demand

The TypeScript runtime is entirely catalog text now. There is no archive, no
`.inc` of object bytes, and no resolver table: a TS program's runtime is
compiled by the compiler, for that program, before the program is compiled.

26 capabilities, **17,816 bytes** of machine code, **4.7 ms** to compile:

```
CF_RT_CORE_TRACE=1 ./cfabric program.ts
[rt-core] __cf_ts_string_retain @ slab+0
[rt-core] __cf_ts_string_release @ slab+28
[rt-core] __cf_ts_any_empty @ slab+100
...
[rt-core] unit <ts runtime>: 17816 bytes, 4.71 ms
```

`CF_RT_CORE_DUMP=<path>` writes the exact unit the compiler compiled, which is
what a diagnostic inside it refers to.

The unit reaches every host that links:

| Output | How the unit is bound |
| :--- | :--- |
| JIT | compiled into a fresh slice at the top of the slab, entry points bound by address |
| `--exe` | when lowering needs runtime helpers, CFabric links the program and needed TS CORE sources in-process on supported hosted targets (arm64 object merge / x64 image-snapshot merge), pruning the catalog unit to the helpers the program references and their transitive dependencies; the x64 merge grows its fixup table for large batched outputs, and `--linker=system`/unsupported link shapes keep the external `cc` fallback with `cf_rt_core.o` |
| `--link` | one more translation unit; its references are recorded as relocations and the finalizer resolves them |
| `-c` | emits a single object for units without TypeScript runtime calls. Otherwise the diagnostic names the first required helper |

`--rt` still exists and still names the two forms, but only one exists for
TypeScript: `--rt=synth` is the path, and `--rt=embedded` says *this build has no
embedded TypeScript runtime*. C programs and the micro-language frontends are
unaffected: their capabilities are `INLINE` (netlist nodes) or compiled `CORE`
by name, and they never had an archive to embed.

Three things the port found, each of which only a real program could expose:

- **`? :` did not apply the integer promotions** (C99 6.5.15). The branching
  form stored the true arm at its own type, so `at < n ? table[at] : -1` with a
  `uint16_t` table produced 65535 for the `-1`. The JSON parser is built on that
  idiom. Fixed in `c_synth_expr.inc` and pinned by
  `tests/programs/51_ternary_integer_promotion.c`.
- **A unit cannot name `stdout`.** On Mach-O the symbol is `__stdoutp`, reached
  through a macro in `<stdio.h>`. Output goes through `fflush(0)` and fd 1
  (`write`, or `_write` guarded for a Windows host), which also keeps a native
  import's `printf` in order with `console.log`.
- **The formatter is shared with the compiler.** `ts.c` folds constant string
  conversions at compile time, so `cf_ts_format_number` lives in
  `src/frontend/ts/ts_number.h`; the generator embeds the same text in the unit.
  One implementation, two hosts.

JSON is embedded whole rather than ported function by function:
`tools/gen_ts_json_unit.py` turns `ts_json.c` into the unit text, applying the
one edit that compiling without a locale requires — `strtod_l` with a
`newlocale` C locale becomes plain `strtod`, which is the C locale unless a
program calls `setlocale` (this runtime never does).

### A second runtime: Lisp

The TypeScript runtime is ported; Lisp is *authored*. It is ordinary C in
`src/runtime/lisp/lisp_core.c`, generated into the unit by
`tools/gen_core_unit.py`, and it needs no prelude at all — no libc, no
allocation, only the caller's cells:

```c
unsigned heap[64];
cfrt_lisp_init(heap, 30);
printf("%d\n", cfrt_lisp_to_int(cfrt_lisp_eval(heap, "(+ 1 (* 2 3))")));  /* 7 */
```

A value is one 32-bit tagged word: fixnum, cons cell index, symbol, or nil/true.
The heap is the program's array (`heap[0]` capacity, `heap[1]` used, `heap[2]`
the global environment, then car/cdr pairs), so nothing is allocated and nothing
needs freeing; `cfrt_lisp_init` is the reset point.

The language is `+ - * <`, `if`, `quote`, `define` and `lambda`, with closures
and recursion:

```c
(def("(define sq (lambda (n) (* n n)))");   /* 49 */
ev("(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))");
ev("(fact 5)");                             /* 120 */
ev("(define twice (lambda (f x) (f (f x))))");
ev("(twice sq 3)");                         /* 81 */
```

An environment is an association list of `(symbol . value)` conses, and a
closure is a cons whose car is its defining environment and whose cdr is
`(params . body)` — no extra tag needed. A symbol resolves lexically first and
then in the global list, which is what lets a recursive `define` see its own
name without a mutation pass.

**User symbols live in the heap.** Fixed operators have small IDs. Each
occurrence of a user name stores a 32-bit byte length followed by the name
bytes, rounded up to whole eight-byte cells. A name of up to four bytes fits
in one cell. Lookup compares lengths and bytes, and printing uses the same
storage. The caller can reuse the input buffer after each evaluation.

The printer **formats into the caller's buffer** (`cfrt_lisp_print(heap, value,
buf, cap)`, snprintf-like) instead of calling `write`: the unit stays
freestanding, and the caller decides where characters go. Lists, dotted pairs,
symbols and negative numbers all print from the heap alone.

### The shared tracing GC core

Language runtimes that need cycles and heap values share one CORE group,
`CF_RT_GROUP_GC`, generated from `src/runtime/gc/gc_core.c` into
`src/ir/gc_core_unit.inc`:

```c
void *heap = cfrt_gc_init();
cfrt_gc_set_trace(heap, (void *)trace, (void *)cleanup, heap);
cfrt_gc_set_root(heap, (void *)scan_roots, heap);
Node *n = (Node *)cfrt_gc_alloc(heap, sizeof(Node), 1u);
```

The core owns opaque allocation headers, the object list, mark-stack state,
precise non-moving mark/sweep, thresholds, `cfrt_gc_set_stress` and 16-byte
size-class free lists for allocations up to 512 bytes. Languages only provide
callbacks:

- `trace(ctx, obj, kind)` calls `cfrt_gc_mark(heap, child)` for every reference
  in an object; `kind` is private to the language.
- `cleanup(ctx, obj, kind)` releases side arrays (such as map tables or list
  vectors) when an object is swept.
- `scan_roots(ctx)` marks module globals, shadow-stack slots or suspended fiber
  stacks.

`cfrt_gc_alloc` returns the payload pointer after the internal header, so
language value structs do not embed GC fields. The heap layout and inline
allocation fast path live in `src/runtime/gc/gc_core.h` (generated into
`src/ir/gc_core_header.inc`): a frontend that wants to avoid a cross-unit call
per allocation embeds that layout and calls `cf_gc_alloc_fast`, which reuses the
size-class free lists or mallocs directly and enters the CORE unit only when
collection is due. The GC core is CORE: it is compiled once and bound by the
JIT, merged/linked in-process for `-o`/`--exe` on supported hosted targets (or
passed as a second object on the system-linker fallback), or linked as an extra
TU under `--link`. The Wren native profile supplies the tracing hooks for strings,
objects, lists, maps, closures and upvalue cells and keeps its differential
suite running under `CF_WREN_NATIVE_GC_STRESS=1`.

### The shared fiber/context runtime

The companion CORE group `CF_RT_GROUP_FIBER` (`src/runtime/fiber/fiber_core.c`,
generated into `src/ir/fiber_core_unit.inc`) supplies stackful fibers to any
native frontend:

```c
void *f = cfrt_fiber_create((void *)entry, arg, 0);
void *yielded = cfrt_fiber_resume(f, &arg);
uint32_t finished = cfrt_fiber_done(f);
cfrt_fiber_free(f);
```

- `cfrt_fiber_create` owns the stack/context allocation and starts `entry` on
  the first `cfrt_fiber_resume`.
- `cfrt_fiber_yield` returns from the running fiber and later resumes with the
  next resume argument; fiber completion returns the entry's result and marks
  `cfrt_fiber_done` true.
- `cfrt_fiber_switch` saves the current context and resumes another fiber or
  main directly; it backs Wren's symmetric `transfer`/`transferError` paths in
  addition to the create/resume/yield bookkeeping.
- Wren's `WrnFiber` objects wrap the handles, save/restore per-fiber shadow-root
  stacks and mark suspended roots through the shared GC hooks.
- On arm64 and x86-64 hosts the switch primitive is a small native
  register/stack context-switch stub (`x19`-`x30`/`d8`-`d15` or
  `rbx`/`rbp`/`r12`-`r15`) copied into an executable mapping and invoked
  through `cfrt_fiber_*`; each fiber stack is pre-seeded with the initial
  register frame and trampoline address. Other targets retain the portable
  `ucontext_t`/`_setjmp`/`_longjmp` fallback. Wren preallocates each fiber's
  shadow-root slot array before first entry.

### The shared ordered map core

Language runtimes that need insertion-ordered maps share `CF_RT_GROUP_MAP`,
generated from `src/runtime/map/ordered_map.c` into
`src/ir/map_core_unit.inc`:

```c
void *m = cfrt_omap_create(sizeof(Key), sizeof(Val),
                           (void *)key_hash, (void *)key_eq);
cfrt_omap_set(m, &key, &value);
Val *v = (Val *)cfrt_omap_get(m, &key);
cfrt_omap_free(m);
```

The core stores opaque fixed-size key/value cells in insertion order alongside
an open-addressed hash index and a cached 64-bit hash per entry. The caller
supplies key hash and equality callbacks; lookups hash the probe key once,
compare cached entry hashes before calling equality, and retain insertion order
across updates. Growth rebuilds the index at a power-of-two capacity from the
cached hashes without rehashing existing keys. Wren's `WrnMap` is a GC object
holding only this handle, with callbacks over `WrnVal` cells and GC tracing
walking the ordered entry list.

### The shared UTF-8 and string helpers

`CF_RT_GROUP_STR` (`src/runtime/str/utf8_core.c`, generated into
`src/ir/utf8_core_unit.inc`) provides byte-oriented primitives that work on any
frontend's immutable string storage:

- `cfrt_utf8_count(bytes, length)` counts UTF-8 code points by counting bytes
  that are not continuation bytes (`0x80`..`0xBF`).
- `cfrt_utf8_decode_len(byte)` returns the encoded byte length implied by a
  lead byte (0 for a continuation byte); `cfrt_utf8_decode(bytes, length)`
  decodes one UTF-8 code point and returns `-1` for an invalid/truncated
  sequence.
- `cfrt_utf8_encode_len(code_point)` and `cfrt_utf8_encode(code_point, out)`
  report/write the UTF-8 encoding of a code point.
- `cfrt_utf8_cp_to_byte(bytes, length, cp_index)` maps a code-point index to a
  byte offset (or `length` when out of range).
- `cfrt_str_hash(bytes, length)` returns the stable FNV-1a hash used by map
  keys and symbol tables.
- `cfrt_str_find(haystack, length, needle, length)` returns the first byte
  offset of a substring (or all-ones when absent); `cfrt_str_contains(...)`
  is its boolean form behind `String.contains(_)`. An empty needle is present.

Wren's `WrnStr` stores its own UTF-8 bytes and calls these helpers for string
counting, decoding/encoding, slicing, trimming, searching, hashing and `contains`,
while keeping the same shared CORE ABI usable by future runtimes.

### The shared inline-cache core

`CF_RT_GROUP_IC` (`src/runtime/ic/ic_core.c` + `ic_core.h`, generated into
`src/ir/ic_core_unit.inc` and `src/ir/ic_core_header.inc`) provides a two-way
inline-cache protocol:

```c
CfRtICEntry slot = {0, 0, 0, 0};
void *m = cfrt_ic_get(&slot, key1, key2, (void *)resolve);
cfrt_ic_clear(&slot);
```

Frontends embed `CfRtICEntry` for each call-site or operator-cache slot. The
shared header also provides `cf_rt_ic_lookup` for an inline two-way hit check;
a miss calls `cfrt_ic_get`, which invokes the frontend's resolver once and
stores the result, promoting a secondary hit back to primary. `cfrt_ic_clear`
invalidates both slots. Wren uses it for both per-call-site method caches and
the direct-mapped operator cache, with `key1` as receiver class and `key2`
packing symbol and value tag.

### The shared module path resolver

Compile-time module loading uses the host-side helpers in
`src/frontend/module_path.c` (`src/frontend/module_path.h`), shared by
frontends rather than duplicated per language:

- `cf_module_path_normalize` folds `.` and `..` segments lexically.
- `cf_module_path_join` and `cf_module_resolve` resolve relative and bare
  module names beside the importer; `cf_module_name_from_path` derives the
  canonical module name for a root source file.
- `cf_module_file_path` appends `.wren` when absent, and
  `cf_module_read_file` reads the importer's bytes from the filesystem.

The native Wren loader uses these helpers for path resolution and file loading,
then parses each module and merges its classes, closures and top-level
statements into the closed-world program. Optional built-in `random` and `meta`
sources are parsed through the same path (without touching the filesystem), each
module's top-level statements stay in source order, and runtime import
execution initializes a dependency lazily once and copies imported values into
the importer's own module slots, supporting cyclic imports and repeatable
imports. When `meta` is imported, the generated runtime also enables
`WRN_FEAT_VM` and embeds the runtime Wren source compiler and prototype
interpreter: module metadata tables, a runtime symbol registry, GC-traced
runtime closure environments/cells, dynamic module/class slots and
caller-module tracking let `Meta.eval`/`Meta.compile*` execute source over the
same heap and class dispatch as compiled code without touching host compiler
tools. Non-`meta` programs omit that tier.

### The shape a circuit can run

A tree-walk recurses and an FSMD cannot, so the hardware-safe shape of the
evaluator is a **bytecode VM**: a program counter, a stack in a program array,
and jumps. `NUM/ADD/SUB/MUL/LT/JZ/JMP/HALT` is enough for the same expressions the
CORE runtime evaluates, and it is written in the HLS-safe C subset — no
recursion, no pointers, no external memory — so `--verilog` turns it into an
FSMD.

`make test-rt` checks it three ways, because two implementations agreeing is a
port and three is a differential:

```
CORE Lisp (native) == bytecode VM (native) == bytecode VM (Verilator)
```

Six expressions including `if` with a jump, at **2,529 LUTs and 0 BRAM** on
iCE40 — the measurement that motivated `LOWERED`, taken while the VM was still a
test program. The BRAM count is zero because the instruction and stack arrays are
small enough that Yosys maps them to LUTs and muxes; a larger program would infer
BRAM.

What that measurement could not claim, and what `LOWERED` then built: the VM was
a *program*, not a capability. A capability was either native compiled C
(`CORE`, no circuit) or netlist nodes (`INLINE`) hand-written as `rt_*` emitters.
Making the VM the third thing — a C body the compiler lowers into the netlist —
is the feature described at the top of this section, and it now ships:
`cfrt_lisp_vm` with frames, calls and recursion measured **3,520 LUTs and
0 BRAM** before the divider and the capture split; after vectors and the
synchronous local-BRAM frame the base evaluator now measures **4,623 LUTs and
4 BRAM** for a two-word program and **4,692 LUTs and 4 BRAM** for `(fib 8)`
(the price table above is the current number), and `cfrt_lisp_compile` puts
source in front of it.

Three things follow from that shape, and they are why it was chosen:

- the runtime is **portable integer arithmetic**, so it runs wherever the
  compiler does and a synthesizable evaluator remains possible;
- it is **3 capabilities, 2,768 bytes, 1.4 ms** — smaller than any single
  TypeScript slice, because there is nothing to port;
- it proves the authoring path: writing a runtime is now writing C, and the
  generated unit is checked for staleness by `make test-rt`.

## Values that cross state boundaries

The RTL below is verified in Verilator: one capability call, two sequential
pushes, a push loop, a round trip, a push loop followed by a pop loop, chained
calls over a variable, and u32 arrays with conditional stores in a kernel that
also prints.

Getting there needed one compiler fix. `slot = v; ...; slot` inside one basic
block must yield `v`; the native emitters execute the two in order, but the
Verilog emitter clocks the write (`next_ff_N`) and reads the current register, so
a read in the same state observed the *previous* value. An inlined call produces
exactly that shape — the caller writes an argument into the callee's parameter
slot and the body reads it immediately — which is why every stateful capability
was affected and why the same programs failed in plain C. `verilog.c` now emits
such a read as the value being written earlier in the same state. The rule lives
in the backend that needs it: doing the same forwarding in `opt.c` fixed these
programs too, but grew a >64 KiB computed-goto method past the JVM splitter's
budget, so the shared IR keeps its program-order form.

## The testbench memory model

A core with only private stack storage keeps its frame in synchronous local BRAM
and has no external memory port. A core that also reads a global, a string or a
pointer parameter gets both: stack accesses go through the BRAM wait-state path
and pointer/global accesses go out the external port. Until recently every core
that mentioned a global or string got only the external port, and the generated
testbench modelled that memory as 1024 64-bit words addressed by `mem_addr[12:3]`. Two 32-bit elements at byte offsets 0 and 4 therefore aliased
to the same word, and any u32 or u8 array in such a kernel produced wrong
results in simulation while being correct natively — which is what made the
first ring tests look like a scheduler bug.

The model is now byte-addressed (`reg [7:0] mem [0:8191]`) and the module
publishes `mem_size` (0 = 8, 1 = 16, 2 = 32, 3 = 64 bits) on every store so the
testbench writes exactly the addressed bytes. Reads are assembled from the
eight-byte little-endian window at `mem_addr`, so sub-word reads need no width.
The data arena is preloaded byte by byte.

Back-to-back memory operations also had to become width-correct: a narrow value
stored into a 32-bit local BRAM cell used to be sliced as `w38[31:0]` on an
8-bit wire, which Verilator rejects. The synchronous local-BRAM wait-state path
now captures the raw store value and slices it at its exact width (`[7:0]`,
`[15:0]` or `[31:0]`) before merging it into the 64-bit word.

## Related fix

`OP_MUX_CMP_IMM` used to emit `64'sd64'd100` — two width prefixes on one
literal — which is not valid Verilog, so any kernel whose control flow was
if-converted into a signed compare-against-immediate could not even be
simulated. The ring was the first caller to hit it (the branchless wrap-around
compare). `src/fpga/verilog.c` now emits a single correct prefix, and
`tests/backends/fpga/test_fpga_hls.py` has a `clamp_signed_imm` kernel covering
it.

## The width of a product

One backend defect came out of the division work, and it is fixed. The Verilog
emitter infers each wire's width from the widths of its operands, which is
Verilog's own truncating rule — for `*`, the result is `max(a, b)` bits wide. C
says the product of two `int`s is an `int`. Those disagree as soon as small
constants are involved:

```c
static int pack(int a, int b) {
    int q = a / b, r = a % b;
    return q * 10 + r;          /* 14 * 10 + 2, folded to constants */
}
pack(100, 7)                    /* 142 natively, -114 in Verilator */
```

The frontend folds the division into constants, inlining turns them into
constant wires, and `q * 10` at eight bits cannot hold 140: the result read back
as `$signed(8'h8c)` = -116. `compute_core_widths` now computes the *exact* width
of a product (the sum of the factors' widths, plus one for a fused addend) and
caps it at the width C would truncate to anyway — 32 bits for `int`, 64 once an
operand is wider. A sum gets one extra bit, for the same reason. The existing
kernels measured identically (672 LUTs for `control_gcd`, no change in the
synthesis report): the cap leaves 32-bit code exactly where it was.

`tests/backends/fpga/test_fpga_hls.py` covers both shapes — a division folded
through an inlined callee, and a product that needs nine bits.

### Speculation and the divide

The other defect the runtime found is a *host* one, and it stayed hidden for the
same reason a lot of things hide: two architectures disagree about what a bad
divide does.

```c
int f(int a, int d) { return d ? a / d : 7; }
```

A ternary whose arms are side-effect free is lowered as **both arms, then a
select** — good for hardware, where a branch costs states. So the division is
evaluated even when `d` is zero. On arm64 `sdiv` by zero yields 0 and the select
throws it away, so the program works; on x86-64 `idiv` raises **SIGFPE**, and the
process dies with no diagnostic at all. The same source, two answers, and the
difference is invisible on the machine the code was written on.

The IR-level if-conversion already refused to speculate a division. The
frontend's branchless ternary did not. `expr_tokens_are_pure` now rejects `/` and
`%`, so such a ternary takes the branching path: the netlist shows `BRNZ` before
`SDIV`, and the divide only runs when the divisor allows it. The runtime writes
its own divide as a statement for the same reason, as belt and braces.

This is the bug that failed the Linux CI job on `test-rt`: the `CORE` evaluator
answers `(/ 5 0)` through a ternary, and the job died compiling the driver — no
message, exit 2, which is what a signal looks like from a test harness.

## Tests

```sh
make test-rt            # the catalog, native JIT and Verilator
make test-fifo          # channels: SPSC, fan-in, fan-out, synthesis
make test-sched         # the scheduler over three queues, four threads
make test-actor         # actor mailboxes, backpressure, ready/next, synthesis
make test-fpga-hls      # kernels, including the two width regressions
```

`test-rt` checks the arithmetic against an independent Python reference, the
reserved-namespace error path, determinism of the synthesized netlist, that a
program using no capability is unchanged, the ring's wrap-around and full/empty
behaviour, the shared pool8/block-copy/block-fill helpers, the actor mailbox
edges and both scheduler spellings, the Lisp
differential (eleven expressions and eight programs, three ways each), the
scheduler's decision, and — when `verilator` is installed — that the same code
produces the same values in RTL as in the JIT. It also checks that the committed
GC, fiber, ordered-map, UTF-8, inline-cache, scheduler and Lisp `.inc` units are
byte-identical to `tools/gen_core_unit.py` output.

## RTL scalability notes

Phase 2 profiled small Swift/RTL designs and fixed two sources of artificial
bloat in `src/fpga/verilog.c` and Swift lowering:

- Call-result cross-block register updates were emitted inside the per-node
  clocked-block loop, producing O(nodes × calls) duplicate Verilog lines. They
  are now emitted once per call node.
- Swift dynamic and large constant copies/allocation zeroing are shared
  capability calls instead of per-call-site unrolled memory loops; on the
  generic-protocol RTL fixture this reduced generated Verilog from 6,240 lines
  to 3,437 lines, Verilator build time from ~15s to ~8s, and iCE40 Yosys time
  from ~27s to ~18s. `tests/performance/rtl_budgets.py` pins these ceilings
  together with the field/COW fixture (1,234 Verilog lines, ~6s Yosys).
- `OP_BREAKPOINT` now has a Verilog lowering (terminal error state with result
  `-1`), so allocation traps are not silently miscompiled in RTL.

The Phase 3 exit audit re-ran the shared capability suite (29/29 checks), RTL
tier (89.35s cold / 0.61s cached), synthesis budgets (generic protocol fixture
12.31s Yosys / 2,352 LUTs; field/COW fixture 3.48s / 1,295 LUTs), and ASan/UBSan
fuzz suite; see the readiness matrix in
[`M10_RELEASE_READINESS.md`](M10_RELEASE_READINESS.md#7-initial-phase-swift-exit-audit-phase-3).

## Where this is going

This page is the record. What comes next — `RT_CORE` for runtimes that are too
large and too pointer-shaped to be nodes, and the languages that need it — is
[`rt-roadmap.md`](rt-roadmap.md), which also defines the gate a port has to pass
before anyone calls it done.
