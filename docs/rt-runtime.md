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

`--rt-list` prints them.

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

## Known limitation

Consecutive inlined copies of a multi-state body are not yet schedulable by the
Verilog emitter: a kernel that chains one capability call into another produces
a divergence from the native build. The plain-C equivalent of the same
computation diverges identically, so this is an existing HLS scheduling
limitation rather than a property of synthesized capabilities. One capability
call per kernel is unaffected and is covered by `tests/rt/test_rt_caps.py`.

## Tests

```sh
make test-rt
```

The suite checks the arithmetic against an independent Python reference, the
reserved-namespace error path, determinism of the synthesized netlist, that a
program using no capability is unchanged, and — when `verilator` is installed —
that the same nodes produce the same values in RTL as in the JIT.
