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

## Why netlist, not generated C

Generating C and compiling it would need a second translation unit, a second
pipeline run, and a link step that does not exist on `--verilog`. Emitting nodes
instead means:

- the optimizer sees the runtime like any other code, so it is scheduled,
  inlined and register-allocated with the program;
- the Verilog emitter turns a capability into an ordinary module through the
  `OP_CORE_CALL` instantiation path;
- there is no ABI boundary and no symbol to resolve, so the same code works on
  bare metal and in the JIT.

## The catalog

| Capability | Signature | Notes |
| :--- | :--- | :--- |
| `cfrt_crc32` | `u32(u32 crc, u32 word)` | Incremental CRC-32 over one byte, zlib-compatible: `cfrt_crc32(0, 'a')` is `0xE8B7BE43` and results chain. Eight rounds unrolled, no memory, no state. |
| `cfrt_sat_add_i16` | `i32(i32 a, i32 b)` | Saturating 16-bit add clamped to `[-32768, 32767]`, branch-free (`OP_MUX`). |
| `cfrt_ring_init` | `u32(u32 *ring, u32 cap)` | Resets a ring over `ring[0..]` and returns `cap`. |
| `cfrt_ring_push` | `u32(u32 *ring, u32 value)` | Appends one word; `1` stored, `0` when full. |
| `cfrt_ring_pop` | `u32(u32 *ring)` | Removes one word; `0` when empty, so check `cfrt_ring_count` first. |
| `cfrt_ring_count` | `u32(u32 *ring)` | Words currently buffered. |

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
the same rule keeps a tracing collector off the retro targets. Nothing in the
catalog so far is native-only.

## Known limitation: values that cross several state boundaries

The RTL below is verified in Verilator: one capability call, two sequential
pushes, a push loop, a round trip, and u32 arrays with conditional stores in a
kernel that also prints.

Three shapes still diverge from the native build. Each is a plain C program
first, so the capability layer is not the cause — it only made the shape easy to
hit. `tests/backends/fpga/hls_known_issues.py` runs them and reports `KNOWN`; a
case that starts matching exits non-zero so a fix cannot land silently.

| Case | Native | RTL |
| :--- | ---: | ---: |
| push loop through a memory array, then a drain loop | 15 | 0 |
| `cfrt_ring` push loop followed by a pop loop | 15 | 10 |
| three chained `cfrt_crc32` calls over a variable | 891568578 | 112844655 |

What is known so far:

- **It is not the scheduler splitting at memory.** A single loop that updates a
  memory location is correct (`a[0] = a[0] + 1` five times → 5), as is a loop
  with a computed index, and two sequential loops that touch the same location
  without a helper call.
- **It is not SROA and not the inliner alone.** `CF_SKIP_PASS=sroa` changes
  nothing. `CF_SKIP_PASS=inline` and `CF_NO_OPT=1` change the *symptom* rather
  than fixing it (the chained CRC then returns one wrong value three times),
  which points at state/value preservation rather than at a single pass.
- **The netlist keeps two copies of one array element.** In the first case the
  dump shows `FFLOP_RD slot=2` feeding a store next to `MEM_LD`/`MEM_ST` at
  offset 0 for the same `a[0]`. Native keeps the pair in step; the emitted FSMD
  does not once the body spans states.
- **The chained-call case needs no memory at all**, so there are at least two
  distinct defects behind the table.

Both classes live in `src/fpga/verilog.c` and its interaction with the post-opt
netlist: a wire defined in one basic block and consumed in a later one, and a
value that has both a register and a memory home. `docs/fpga-hls.md` carries the
same note for readers who start from the HLS side.

## The testbench memory model

A kernel that mentions a global or a string (a `printf` format, for instance)
gets the external memory port instead of local BRAM, and until recently the
generated testbench modelled that memory as 1024 64-bit words addressed by
`mem_addr[12:3]`. Two 32-bit elements at byte offsets 0 and 4 therefore aliased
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
8-bit wire, which Verilator rejects. `emit_verilog_wire_bits()` now widens or
narrows a wire to an exact width before it enters a concatenation.

## Related fix

`OP_MUX_CMP_IMM` used to emit `64'sd64'd100` — two width prefixes on one
literal — which is not valid Verilog, so any kernel whose control flow was
if-converted into a signed compare-against-immediate could not even be
simulated. The ring was the first caller to hit it (the branchless wrap-around
compare). `src/fpga/verilog.c` now emits a single correct prefix, and
`tests/backends/fpga/test_fpga_hls.py` has a `clamp_signed_imm` kernel covering
it.

## Tests

```sh
make test-rt
```

The suite checks the arithmetic against an independent Python reference, the
reserved-namespace error path, determinism of the synthesized netlist, that a
program using no capability is unchanged, the ring's wrap-around and full/empty
behaviour, and — when `verilator` is installed — that the same nodes produce the
same values in RTL as in the JIT.
