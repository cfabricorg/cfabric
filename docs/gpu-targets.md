# GPU targets (first stage)

CFabric can now emit GPU kernel source from the flat netlist:

```sh
./cfabric --gpu=cuda   tests/programs/01_arithmetic.c --gpu-dump=kernel.ptx
./cfabric --gpu=hip    tests/programs/01_arithmetic.c -o kernel.hip
./cfabric --gpu=metal  tests/programs/01_arithmetic.c -o kernel.metal
```

`--gpu=cuda` emits PTX loaded in-process through the CUDA driver
(`cuModuleLoadData`). `--gpu=hip` emits HIP C compiled in-process by `hiprtc`
and loaded with `hipModuleLoadData`. `--gpu=metal` emits Metal Shading Language
compiled in-process with `newLibraryWithSource:` and launched via a compute
command encoder. All three take the **in-process** path: no external compiler is
invoked and no build-time GPU SDK is required — the vendor libraries are
resolved with `dlopen` at run time, the same way CFabric resolves libm/libdl
functions.

### Metal and HIP are validated end-to-end

The Metal backend has an end-to-end test on Apple Silicon (macOS with the Metal
Toolchain installed):

- emitted MSL is compiled offline with `xcrun metal` + `xcrun metallib`;
- `tests/backends/gpu/metal_launch_probe.c` launches the generated `cf_k_0` kernel through
  `cf_metal_launch()` with arguments `{3, 4}` and checks the result is `14`.

The HIP backend is validated on AMD hardware (Raphael iGPU, `gfx1036`, Debian
Trixie ROCm 5.7.1):

- emitted HIP C is compiled offline through the real `hiprtc` API by
  `tests/backends/gpu/hiprtc_compile.c` (no `hipcc` or ROCm headers required);
- `tests/backends/gpu/hip_launch_probe.c` launches the generated `cf_k_0` kernel through
  `cf_hip_launch()` with arguments `{3, 4}` and checks the result is `14`;
- recursion, indirect calls, 128-bit SIMD, native FP64, device `malloc`, stack
  frames, auto-loop mapping, batch/resident buffers and persistent kernels all
  run on the device (see `tests/backends/gpu/test_gpu_targets.py`).

`make test-gpu` skips the offline compile checks when no ROCm library is found
and the live checks when `/dev/kfd` is absent. Set `CF_ROCM_LIB_DIR` when the
libraries are not in a standard directory, and `CF_HIP_ARCH` to override the
compiler's native `gfx` target (for example `gfx1036`).

On Debian Trixie the user-space stack is packaged directly by the distribution:

```sh
sudo apt install hipcc rocminfo libamdhip64-dev libhiprtc-builtins5
sudo usermod -aG video,render "$USER"   # then log in again
rocminfo | grep gfx                     # Raphael reports gfx1036
```

The in-process launcher needs only `libamdhip64` (which exports `hiprtc*` on
Debian) and the `amdgpu` kernel driver; `hipcc` is not invoked at run time.

## What is implemented

- New target ids `ARCH_CUDA` / `ARCH_HIP` / `ARCH_METAL`; CLI
  `--gpu=cuda|hip|metal` (aliases `--arch=...`), `--gpu-dump=<path>`,
  `-o <path>`; output defaults to
  stdout. GPU targets conflict with `--link`, `-shared`, `--exe`, `-c`,
  `--bare-metal`, `--verilog` and `--parallel`.
- `src/gpu_emitter.c`: one kernel per defined IP core. Wire indices become
  virtual registers (`%rN` in PTX, `rN` in HIP); `OP_ARG` reads `args[i]`,
  `OP_GLOB_ADDR` offsets the device globals pointer, `OP_RET` writes the return
  value to `args[255]`. FFLOP slots become a per-kernel local array (slots with
  a writer in the core) or argument reads (parameter slots). The compiler's
  text buffer is static: zero `malloc` still holds.
- `src/gpu_runtime.c`: `cf_gpu_launch()` (public in `cfabric.h`) loads the
  vendor libraries lazily, allocates/copies arguments and globals, launches a
  grid of `blocks × threads`, synchronizes, copies results back. Missing libraries or
  devices produce a clear `cf_last_error()` instead of a crash. The HIP path
  mirrors the Metal launcher: modules/functions and host-mapped argument and
  globals buffers are cached, compile logs are reported, and batch/resident and
  persistent APIs dispatch through the same entry points.
- `src/gpu_metal.c`: pure-C Metal launcher. `dlopen`s `libobjc` and
  `Metal.framework` and calls Objective-C through typed `objc_msgSend` casts —
  there is no Objective-C source and no `-framework` link flag. An autorelease
  pool brackets each launch; every device buffer argument is bound, including
  the globals buffer for programs without globals.
- Both MSL and HIP C lower branches to a `switch (pc)` state machine (Metal
  rejects `goto`/labels; the same structured-C lowering also gives HIP device
  calls and recursion for free). PTX keeps its native branch forms.
- HIP resolves `hiprtc`/`hipModule*` symbols from `libamdhip64.so` or a separate
  `libhiprtc.so`, including versioned sonames; the code object is heap-sized
  from `hiprtcGetCodeSize()` (there is no fixed 4 KiB cap).
- `tests/backends/gpu/test_gpu_targets.py` (`make test-gpu`, also in `make test` and
  `make test-portable`): checks emitted PTX/HIP/MSL text, dump flags, conflicts,
  unsupported-op diagnostics, offline MSL and `hiprtc` compilation, live Metal
  and HIP kernel runs, and the no-driver failure path.

## Supported netlist subset

`CONST`, `COPY`, `ADD/SUB/MUL/AND/OR/XOR/SHL`, `SHL/ASR/LSR/ADD/SUB/AND_IMM`,
`CMP/CMP_IMM`, `MUX`, `GLOB_ADDR`, `MEM_LD`/`MEM_ST` (all widths, C-like
backends), `ARG`, `LABEL/JMP/BRZ/BRNZ/BR_CMP/BR_CMP_IMM`, `FFLOP_RD/WR`,
`RET`, plus FP add/sub/mul/div/neg/abs/sqrt/floor/fcmp, integer div/mod and
`DSP_*` fused ops (C-like backends only). PTX still accepts only 64-bit loads
and integer ops; FP and narrow loads are diagnosed there.

Metal and HIP additionally lower device-side calls and recursion (an explicit
frame stack in the per-thread region), indirect calls (function pointers encoded
as core id + 1), 128-bit SIMD lanes, leading and trailing zero counts, and FP64
memory. Metal stores binary64 bits and uses software binary64 arithmetic. HIP
uses native `double`. PTX supports string literals and CUDA device `printf`.
It rejects internal calls, SIMD and FP memory with a diagnostic naming the
op, node and core. Metal supports pointers to string
literals in device code and supports `puts` in ordinary kernels. Bare-metal intrinsics remain
unsupported everywhere.

Metal lowers 32-bit atomic loads, stores, fetch operations, exchange and
compare-exchange. Ordered atomics and device fences require Metal Shading
Language 4.1. Other object widths are diagnosed during emission.

Metal maps common single-precision math calls such as `sinf`, `cosf`, `logf`
and `powf` to the corresponding MSL functions.

### Running a kernel from the CLI

`__cf_tid()` (declared in the virtual `<stdlib.h>`) returns the GPU thread
index. The GPU emitter lowers it to `thread_position_in_grid` (MSL),
`blockIdx.x * blockDim.x + threadIdx.x` (HIP) or `ctaid.x` (PTX); it has no host
symbol and is skipped by the FFI audit.
`--gpu-threads=<N>` selects the launch width, so a kernel can do real
data-parallel work:

```c
#include <stdlib.h>
static int a[1024];
int k(void) { int i = (int)__cf_tid(); if (i < 1024) a[i] = a[i] * 3 + 1; return a[1023]; }
```

`--gpu-run` launches the emitted kernel in-process and prints `args[255]`;
`--gpu-arg=<int>` supplies up to 16 scalar arguments (options must precede the
source file):

```sh
./cfabric --gpu=metal --gpu-run --gpu-arg=3 --gpu-arg=4 program.c
```

CUDA device `printf` writes to stdout when the launcher synchronizes the
kernel. It accepts up to 32 scalar arguments after the format string and
returns the number of arguments parsed, following the
[CUDA device printf semantics](https://docs.nvidia.com/cuda/cuda-programming-guide/05-appendices/cpp-language-support.html#printf).

Metal supports literal or runtime `printf` formats with integer, string,
character, pointer and binary64 conversions, field widths and precisions,
`%n` and `%%`.
Each call appends bytes to a shared 64 KiB buffer and returns the byte count, or
`-1` if the message would exceed the available space. The launcher writes the
buffer to stdout after synchronization, before the CLI prints `result=`. With
multiple threads, the order between threads can vary. Long-double, positional,
and locale-specific conversions are unsupported. `printf` and `puts` are
unavailable in persistent kernels.

The program's data arena is passed as the kernel's device globals buffer. The
flagship examples in `examples/c/` still need extern calls, MMIO and multi-TU
linking, so they cannot be emitted yet. `examples/c/gpu/` instead holds small
kernels that work on both paths: `__CF_GPU__` selects a per-thread body on the
device and the equivalent serial loop on the CPU, while `main()`/I/O exist only
in the CPU build. `make bench-gpu-examples` runs them on both and prints
timings; `make bench-gpu` compares CPU JIT and Metal compile
and execution times for a 1024-element array kernel: the CPU uses a serial
loop, the GPU uses one thread per element via `__cf_tid()`. The launcher caches
the compiled Metal library/function/pipeline by source hash, plus the command
queue and device buffers, so MSL is compiled only on the first launch and a
later 1024-thread launch costs ~0.3 ms (down from ~1 ms). That is still far
slower than the CPU kernel (~0.9 µs); dispatch/synchronization dominate, so
these are not speedup numbers.

## Kernel execution quality

MSL lowers each netlist node to a `switch (pc)` case because Metal has no
`goto`. The emitter now groups straight-line nodes into **basic blocks**, so
one switch iteration runs a whole block rather than one node: the Mandelbrot
kernel went from **163 cases to 29**, and its GPU time from ~30 ms to ~2 ms.
Branch targets always start their own case.

MSL compilation explicitly sets `fastMathEnabled = NO` via `MTLCompileOptions`;
without it, FMA contraction changes a few escape-time boundary pixels and the
GPU PPM is not byte-identical to the CPU one.

`make bench-cpu-gpu-parallel` compares CPU serial, CPU `--parallel`, GPU serial
(one thread running the serial kernel body) and GPU parallel (one thread per
element) on the dual-path examples. On Apple Silicon the 256×256 Mandelbrot
kernel is about **1.7× faster on the GPU than the CPU JIT** (1.95 ms vs
3.28 ms); small kernels remain overhead-bound.

`make bench-cpu-gpu-parallel-hip` runs the same four-way matrix on AMD. On a
Raphael `gfx1036` iGPU (2 CUs, Debian Trixie, ROCm 5.7.1):

| Example | CPU serial | CPU par (8) | GPU, 1 thread | GPU parallel |
|---|---:|---:|---:|---:|
| `vector_update` (1,024 elems) | 0.34 µs | 0.34 µs | 544 µs | **356 µs** (1,024 threads) |
| `branchy_update` (1,024 elems) | 0.47 µs | 0.46 µs | 1.49 ms | **356 µs** (1,024 threads) |
| `mandelbrot` (256×256) | 1.28 ms | 1.28 ms | 1.21 s | **15.5 ms** (65,536 threads) |

Times are per kernel call after warm-up; the first-call `hiprtc` compile
(~0.3 s) is excluded. `mandelbrot` is spread over 64 blocks of 1,024 threads.
On this 2-CU integrated GPU launch/synchronization (~0.35 ms) dominates the
small kernels, so the CPU wins there by three orders of magnitude; the
compute-heavy Mandelbrot kernel is **78× faster in parallel than on one GPU
thread**, but still ~12× slower than the CPU JIT. CPU `--parallel` shows no gain
for these tiny kernels.

## Avoiding a launch per call

The compiled program, command queue and device buffers are cached. Three
invocation strategies are available:

1. `cf_metal_launch()` with host `args`/`globals` copies (the default).
2. **Resident buffers:** write directly into `cf_gpu_args_ptr()` /
   `cf_gpu_globals_ptr()` once, then call `cf_metal_launch()` with `NULL`
   arguments and globals — no host/device copies and the cached pipeline is
   reused. Each call still submits one command buffer.
3. **Batched submission:** `cf_gpu_launch_batch()` encodes up to 64 dispatches
   into one command buffer and waits once. `make bench-gpu-batch` measures all
   three; typical per-call costs on this machine are ~1.3 ms (copies),
   ~0.3–0.5 ms (resident) and ~0.03–0.04 ms (batched).

Batching is the practical way to amortize dispatch/synchronization.

### Automatic loop → thread mapping (first stage)

`--gpu-auto-loop` rewrites simple counted loops in the source before synthesis:

```c
for (int i = 0; i < N; i++) a[i] = a[i] * 2 + 1;
```
becomes
```c
int i = (int)__cf_tid(); if (i < N) { a[i] = a[i] * 2 + 1; }
```

This lets a plain C kernel run data-parallel on the GPU without spelling out
the thread index. It handles one induction variable, `<` or `<=` bounds, `i++`
and `i += K` (stride), with either a braced or single-statement body; anything
else is left untouched. Multiple independent loops in one kernel are rewritten
individually. On Metal, a scalar reduction such as `sum += a[i]` falls back to
one active thread. Array loops still require independent iterations.
Use `--gpu-kernel=<name>` to emit only one kernel function from an ordinary C file
(such as `tests/programs/03_dsp_fusion.c`: `poly_mac` returns 52 on the GPU)
that also defines `main()`; the filtered-out host cores are never compiled for
the device.

### Persistent kernel (experimental, opt-in)

`--gpu-persistent-dump` emits a worker kernel that spins on an atomic generation
counter; `cf_gpu_persistent_start/submit/wait/stop` load it once and submit jobs
without a command submission per call. Device uses `device coherent atomic_uint`
and explicit `mem_device` barriers; host uses matching `__atomic` operations.
The generation handshake is still timing-sensitive on this GPU and the
path is not part of the regression suite; treat it as experimental.

It is **not a performance win on this machine**: the host/device handoff costs
roughly 66–100 ms per job, far worse than batching (~0.03 ms). It is kept as a
demonstration of the load-once model; use batching for throughput. The
generation counter must change on every submit — the worker resets its program
counter only when a new generation is observed.

## Verification boundary

**Metal and HIP are validated end-to-end** (see above; `make test-gpu` on Apple
Silicon with the Metal Toolchain installed, and the HIP `hiprtc` runs on the
AMD `gfx1036` iGPU): emitted code compiles with the vendor toolchain and a
generated kernel runs on the device with the expected result. CUDA remains
text- and failure-path-only here: its tests prove emission and clean failures
but not execution. Before CUDA is used for real work:

1. Assemble the PTX with `ptxas`.
2. Run the differential corpus on an NVIDIA GPU and compare against the CPU JIT
   (use a tolerance for floating point: GPU FMA contraction can change exact
   bits).
3. Add that run to a CI runner that has CUDA installed.

Known first-stage limitations: loops are not automatically mapped to threads
(use `__cf_tid()` explicitly), the MSL pipeline is recompiled on every launch
(no cache), the PTX target is `sm_70`, the HIP code object buffer is bounded at
4 KiB, and the argument array is a flat `uint64_t` buffer. These are scaffolding,
not a finished automatic SIMT mapping.

## Next phase

Map outlined `--parallel` cores (`src/opt.c:16-140`) to thread blocks (Metal
`thread_position_in_grid`, CUDA `threadIdx`, HIP `hipThreadIdx_x`), add FP
and division ops, device math intrinsics for externs, reductions/atomics, and
grow the launch API beyond a single kernel. Only after hardware validation
should any of this be considered production-ready.

`malloc`/`free` in device code are lowered to a static bump allocator in the
device globals buffer (atomic offset counter; `free` is a no-op). The compiler
itself stays zero-malloc — this is device memory, and the CLI reserves a 1 MiB
heap region next to the program's data arena. `prime_sieve(100)` returns 25 on
both CPU and GPU. `STACK_ADDR` is lowered to a per-thread private frame carved
from the same buffer (64 KiB stride per thread, sized by
`cf_gpu_device_extra_bytes()`); the upper half holds call frames, so local
arrays and recursion work in the same kernel. `checksum_chain(16)` returns 1222
and `fib(15)` returns 610 on both CPU and GPU.

Metal implements binary64 arithmetic, comparisons, square root, floor, and
conversions with integer operations. This preserves double precision and handles
subnormal values. Fused multiply-add rounds the combined result once.
The host argument and result slots keep their numeric `uint64_t` interface.

## Corpus survey

`make bench-gpu-all-kernels` attempts every function in `tests/programs/`:
emit MSL, compile it offline, then compare a CPU call with a GPU launch. The
`tests/backends/gpu/unified_probe.c` scenario table passes pointer/struct arguments and
copies initialized globals into the device buffer so both sides see identical
state. On this machine **all 53 kernels are fully verified**, including
recursion (`fib`, `gcd_tail`, `sum_tail`), indirect calls (`apply_op`), SIMD
dot/saxpy kernels, FP64 memory (`dot3`, `dot_f64`, `out_helper`) and local-array
kernels (`nested`, `checksum_chain`).

## Runtime comparison matrix

`make bench-cpu-gpu-matrix` (set `MATRIX_ITERS=N` to change the sample count)
emits MSL once, then times repeated executions of each workload on the CPU JIT
and on Metal through `tests/backends/gpu/unified_probe.c`. Compilation and buffer setup are
outside the timed loops; the GPU path uses resident buffers with no per-launch
host copies. Cases include a 128x96 raytracer, 256^2 Mandelbrot, prime sieve,
recursive `fib`, a SIMD dot product and `poly_mac`. Each row also compares the
returned value so a timing run doubles as a correctness check. The GPU column
includes per-launch command-buffer creation, so one-shot launches are slower
than the batched path measured by `make bench-gpu-batch`.

## Pi-digit benchmark

`make bench-pi-digits` computes hexadecimal π digits with an integer-only BBP
kernel (`bench/pi_kernel.c`) for 1 s, 10 s and 60 s on four engines: CPU JIT,
CPU with 8 pthreads, one Metal thread, and 256 Metal threads. It prints digits
produced, hex digits/s, the decimal-equivalent count and a human-readable
decimal prefix (`3.14159...`) converted from the computed hex digits. Set
`PI_DURATIONS=0.1` for a quick smoke test. Batched Metal submission is not
included: the batch launcher stalls on the large per-call globals buffers this
kernel needs.
