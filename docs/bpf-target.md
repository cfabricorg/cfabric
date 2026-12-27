# Linux eBPF and Solana sBPF

CFabric emits little-endian 64-bit BPF instructions and ELF files directly
from the scalar IR. Both experimental targets run on little-endian hosts
and build without LLVM, a cross-linker or a target SDK.

```sh
make
./cfabric --arch=bpf -c examples/bpf/pass.c -o pass.o
./cfabric --target=bpfel-linux -c examples/bpf/count.c -o count.o
./cfabric --target=sbpf-solana examples/solana/entrypoint.c -o program.so
```

Compile one freestanding C function per file. Use integer arithmetic,
comparisons, shifts, branches, loops, local variables and typed pointer
accesses. Division and remainder currently support unsigned operands.
Keep memory accesses naturally aligned. Avoid floating point, variadic
functions, C library calls, function pointers and calls to other C functions.
The backend reports unsupported IR operations. Successful compilation alone
does not guarantee acceptance by the target verifier.

## Linux

`--arch=bpf`, `--arch=ebpf` and `--arch=bpfel` select Linux eBPF. The
compiler defines `__bpf__` and `__BPF__` and emits a relocatable ELF
object (default `a.o`). The stack limit is 512 bytes including spill slots.
Classic BPF and big-endian output are outside this target.

Use an integer return and at most one context pointer. The function's
section attribute sets the program section. The default is `.text`.
For example, [pass.c](../examples/bpf/pass.c) emits two instructions in
`xdp` and returns XDP_PASS. Inspect it with `llvm-objdump -dr pass.o`
if LLVM tools are installed.

[count.c](../examples/bpf/count.c) increments a per-CPU array entry. It
shows the current CFabric map declaration convention. Supply one array of
four unsigned 32-bit constants in `.maps`, in order of map type, key size
in bytes, value size in bytes and maximum entries. The compiler translates
these constants into a [BTF](https://docs.kernel.org/bpf/btf.html) map
definition. Pass the map address to a helper. The loader resolves the
[R_BPF_64_64 relocation](https://docs.kernel.org/bpf/llvm_reloc.html).
A single optional NUL-terminated character array in `license` supplies
the program license. Choose a license appropriate for the program.

Declare helpers as external functions with matching prototypes. Supported
names are `bpf_map_lookup_elem`, `bpf_map_update_elem`, `bpf_map_delete_elem`,
`bpf_ktime_get_ns`, `bpf_get_prandom_u32`, `bpf_get_smp_processor_id`,
`bpf_get_current_pid_tgid`, `bpf_get_current_uid_gid`, `bpf_get_current_comm`,
`bpf_redirect` and `bpf_redirect_map`. The kernel checks helper availability
and argument types for the selected program type. BTF generation covers
the map only. CO-RE, general globals and kernel type metadata are unsupported.

## Solana

`--arch=sbpf` selects `--target=sbpf-solana` and defines `__sbpf__`
and `__solana__`. Omit `-c`. The result is a self-contained sBPF v0
ELF shared object (default `a.so`) with a 4096-byte stack frame limit.

Use `unsigned long entrypoint(unsigned char *input)`. The
[example](../examples/solana/entrypoint.c) reads the account count and
returns success for zero accounts. It illustrates the serialized input
ABI. It does not deserialize account records or perform transactions.
Only self-contained entrypoints are supported. Solana syscalls, SDK linking,
global data and newer instruction set versions are unsupported.

## Tests

`make test-bpf` checks both ELF formats, instructions, map relocations and
diagnostics using Python. To additionally load, verify and interpret the
Solana examples, run the following with Cargo installed. The first run
may download the pinned solana-sbpf crate and its test dependencies.

```sh
python3 tests/backends/test_bpf.py --vm
```

These tests do not load programs into the host kernel or deploy anything.
