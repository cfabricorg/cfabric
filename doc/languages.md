# CFabric — frontend matrix

One row per frontend: status, extension or `--lang`, and what it compiles.
The README links here instead of inlining the whole table.

## Languages

| Frontend | Status | Extensions / `--lang` | Scope & Role |
| :--- | :--- | :--- | :--- |
| **C99 + `libc` FFI** | **Mature (Primary)** | `.c`, `.h` / `--lang=c` | Full C99 compiler, micro-JIT, and primary `--verilog` HLS frontend. |
| **C++** | **Experimental** | `.cpp`, `.cc`, `.cxx` / `--lang=cpp` | Direct netlist-IR frontend with a self-hosted mini-STL (`iostream`, `std::vector`), classes/virtuals, inheritance, templates, exceptions, namespaces, lambdas and C++17/20/23 slices; JIT, native executables and objects. [Guide](../docs/cpp.md) · [Examples](../examples/cpp/) |
| **Ada** | **Experimental** | `.adb`, `.ads`, `.ada` / `--lang=ada` | Protected objects, guarded entries, tasks and scalar programs. [Guide](../docs/ada.md) · [Mailbox](../examples/ada/mailbox.adb) |
| **Objective-C** | **Experimental** | `.m`, `.objc` / `--lang=objc` | macOS Clang integration, native JIT subset and mixed Swift/C linking. [Guide](../docs/objc.md) · [Examples](../examples/objc/) |
| **Swift** | **Experimental** | `.swift` / `--lang=swift` | Direct netlist-IR frontend for a Swift 6 subset: functions, structs/classes, generics, protocols, enums with payloads, optionals, dictionaries, ObjC/Foundation interop, multi-file compilation, JIT/native/`--verilog`. [Guide](../docs/swift.md) · [Examples](../examples/swift/) |
| **Assembly** | **Experimental** | `.s` / `--lang=asm` | In-process encoder for ARM64, x86-64 and RV64 assembly (text labels, straight-line routines, exported symbols), also used for C inline assembly. [Guide](../docs/assembly.md) · [Examples](../examples/asm/) |
| **HolyC** | **Experimental** | `.HC`, `.hc`, `.holyc` / `--lang=holyc` | TempleOS-style core (`-std=holyc`) and [holyc-lang](https://github.com/Jamesbarford/holyc-lang) extensions (`-std=holyc-lang`, default), with direct IR generation, host-JIT `#exe` and native assembly. [Guide](../docs/holyc.md) · [Examples](../examples/holyc/) |
| **Chapel** | **Experimental** | `.chpl` / `--lang=chapel` | Typed numerical subset, strided input views, `forall`, reductions and CUDA/MLX projections. [Guide](../docs/chapel.md) · [Examples](../examples/chapel/) |
| **Fab** | **Stable** | `.fab` / `--lang=fab` | Indentation-based systems & HLS language lowering through the C frontend. |
| **Vala** | **Experimental** | `.vala` / `--lang=vala` | Direct netlist frontend (typed inference, structs/classes, native ABI, `--verilog`). [Guide](../docs/vala.md) |
| **V** | **Experimental** | `.v` / `--lang=v` | Direct netlist frontend (modules, cross-file C headers, joinable threads/`spawn`, collections/maps/moves/checked indexing, embedded-zero strings, sum-type reflection, generics, x86-64 `asm` blocks — compiles the Vinix kernel to an object, Darwin 64-bit inode ABI, JIT/objects, `--verilog`). [Roadmap](../src/frontend/v/ROADMAP.md) |
| **Rust** | **Experimental** | `.rs` / `--lang=rust` / `--lang=microrust` | Direct IR lowering from the typed, borrow-checked AST. Tiers 1–22 (`fn<T>`, `struct<T, const N>`, tagged `enum`, `match` guards/tuple patterns, `trait`/`Self`/`where`/assoc consts, `&[T]`/`&mut [T]` sub-slices, raw ptrs, `i128`/`u128`, endian/wrapping/saturating methods, move-aware `Drop`, multi-arm `macro_rules!`, `const fn`, `static`, `unsafe`, `#[hw]`/`--verilog`, self-contained `-o` exes). [Guide](../docs/rust.md) · [Benchmarks](../bench/rust/) |
| **CFPerl** | **Experimental** | `.pl`, `.pm` / `--lang=cfperl` | Perl 5 subset with regexes, modules, threads and native executables. [Guide](../docs/cfperl.md) · [grep.pl](../examples/cfperl/grep.pl) |
| **Python** | **Experimental** | `.py` / `--lang=python` | Direct netlist IR frontend (zero C transpilation) with reusable CORE runtime groups (`exc`, `vec`, `intern`, `obj`, `strops`, `rng`, `hash`, `re`, `json`, `async`, default-on optional `http` via `CF_RT_HTTP=1`): closures/`nonlocal`/`lambda`, classes/multi-base C3 MRO/`super()`/`__init_subclass__`/reflection, `async`/`await` + `yield` generators on `cfrt_fiber_*`, lists/dicts/sets/comprehensions, strings/f-strings, `f64` floats, `try`/`except`/`finally`/`raise`, `with`, keyword args, built-in `math`/`sys`/`time`/`random`/`os`/`string`/`hashlib`/`binascii`/`re`/`json`/`cf_http`/`open()`, native `-o` HTTP/1.1 servers (**`35 KB`**, **`8,321 RPS`** / **`26.4×`** vs FastAPI), opt-in `dlopen()` `libpython` hybrid auto-JIT (`--py-hybrid`, zero-`ctypes` `METH_FASTCALL` trampoline, `fallback=0`, `53.7 ns` `lerp` / `32.9×` `harmonic`), and `cfpkg --lang python` + `import pyproject` + `import requirements` (PyPI SHA-256), and `--build-py-ext` AOT CPython extensions from Python, C, Vala, TypeScript, Typed Forth, Rust, V, Fab and HolyC scalar functions. [Guide](../docs/python.md) |
| **Tier-1 FPGA Micro-Languages** | **Experimental** | **MicroZig** (`.zig`), **MicroMATLAB** (`.m`), **MicroPython** (`--lang=micropython` / `.py` + `--verilog`) | FPGA-focused subsets (`src/micro/`) with explicit `i8`–`u64` widths, `@hw`/`@hls` directives, and opt-in fixed-point helpers (`cf_q8_8_mul`, `cf_q16_16_mul`, `cf_q15_sat_add`). [HLS Guide](../docs/fpga-hls.md) |
| **MicroWren** | **Experimental** | `.wren` / `--lang=wren` | Closed-world Wren-syntax subset: classes, getters, methods and scalar fields, statically resolved for native and synthesizable integer HLS. [Guide](../docs/micro-wren.md) |
| **Hosted Wren** | **Baseline** | `--lang=wrenvm` | Full Wren on the embedded upstream VM (GC, fibers, closures, modules); semantic oracle and future fallback for native compilation. Direct host run only. [Guide](../docs/wren-hosted.md) |
| **Native Wren** | **Experimental** | `--lang=wren-native` | Closed-world dynamic Wren classes/methods with boxed values, shared CORE GC/fibers/maps/strings/IC, shadow-rooted frames, numeric fast paths with bytecode deopt, optional embedded `meta` runtime VM, and in-process hosted linking; tested differentially against hosted Wren and upstream suites. [Guide](../docs/wren-native.md) |
| **TypeScript & Typed Forth** | **Experimental** | `.ts` / `--lang=ts`, `.tforth` / `--lang=tforth` | Native TS with packed dense arrays, speculative `int64` loop versioning, unboxed masked `bigint`, `JSON.parse`/`JSON.stringify`, 128-bit ARM64 NEON / x86-64 SSE2 vectorization, and `--parallel[=N]` multi-threading ([Codegen & Bun benchmark](../docs/typescript-codegen.md), [TS examples](../examples/ts/)); stack-effect checked Forth ([Guide](../docs/tforth/README.md)). |
| **Ruby** | **Experimental** | `.rb` / `--lang=ruby` | Direct IR, JIT, objects and native executables for a statically specialized subset with methods, classes, interpolation, arrays, hashes and inline blocks. [Guide](../docs/ruby.md) · [squares.rb](../examples/ruby/squares.rb) |
| **Lua** | **Experimental** | `.lua` / `--lang=lua` | Direct CFabric IR, JIT, objects and native executables for a statically specialized subset. [Guide](../src/frontend/lua/README.md) |
| **Lisp** | **Experimental** | `.lisp` / `--lang=lisp` | [Direct IR](../docs/rt-runtime.md#the-lisp-frontend) with native recursion optimizations and an explicit RTL stack. Capturing closures use `cfrt_lisp_vm_capture`. See `examples/lisp/`. |
| **OpenQASM 2** | **Experimental** | `.qasm` / `--lang=qasm` | Quantum circuits with selectable backends: `--qasm-backend=state|stab|dm|auto` (statevector ≤24, stabilizer ≤1024 Clifford, density matrix ≤10), `--qasm-noise=P`/`--qasm-noise-model`, recursive `include` files; `qreg`/`creg`, `measure`, `reset`, `barrier`, `if (creg == N)`, user-defined `gate` definitions with parameter substitution, `h x y z s sdg t tdg id rx ry rz p u1 u2 u3 cx cz cy swap crz cp cu1 ch cu3 ccz ccx cswap`, `sin/cos/sqrt/^` parameters, OpenQASM 3 `qubit`/`bit` declarations, `ctrl`/`negctrl`/`ctrl(n)` modifiers, `gphase`, `U`, `def` subroutines (qubit and classical parameters), runtime classical variables/assignments, `while`, `for` loops (unrolled), boolean `if` blocks, register broadcast and `measure`/`reset` forms, `--qasm-shots=N` histograms and `--qasm-seed=N`; states verified against [itsubaki/qasm](https://github.com/itsubaki/qasm). Hybrid C examples `chsh.c`, `qaoa.c`, noise-trajectory `bitflip_code.c`, exact density-matrix `bitflip_code_dm.c` and 32-qubit Clifford `ghz_stabilizer.c` in [`examples/q/`](../examples/q/). [Guide](../docs/qasm.md) · [QASM examples](../examples/qasm/) |
| **Lean model output** | **Experimental** | `--lean` (any frontend) | Emits a checkable Lean mirror of the compiled IR (combinational subset, fail-closed) with GENERATED/HUMAN regions so proofs survive regeneration; `--lean-check` elaborates and axiom-audits before publishing. The model describes the IR, not a proof about the source. [Guide](../docs/lean-output.md) |
| **19 Legacy Micro-Languages** | **Experimental** | `.go`, `.js`, `.java`, `.php`, `.bas`, `.fs`/`.fth`, `.jl`, `--lang=microlua`, `.r`, `.f90`, `.pas`, `.cpp`, `.cs`, `.nim`, `.chpl`, `.odin`, `.d`, `--lang=microada`, `.mojo` | Best-effort numeric/HLS translators (`src/micro/`), verified by `tests/frontends/micro/test_micro_samples.py` and `tests/frontends/micro/test_micro_conformance.py` (55/55). [Matrix](../docs/M10_RELEASE_READINESS.md) |
| **DYNAMO** | **Experimental** | `.dyn`, `.dynamo` / `--lang=dynamo` | DYNAMO II/III system-dynamics decks: level/rate/aux/constant/table cards, `SPEC`, `PRINT`/`PLOT`, multi-run `RUN`/`EDIT` models, `SMOOTH`/`DELAY3`/`DLINF3`/table functions. Runs World2 and World3; `--dynamo-run`, `SELECT` and `INCLUDE` split large decks for cfpkg. [Guide](../docs/dynamo.md) |

For a less formal, animal-based view of the same frontends — chosen from
their code shape and file layout — see
[`docs/frontend-zoo.md`](../docs/frontend-zoo.md). For the per-frontend
traffic-light audit and remediation queue, see
[`docs/audits/frontends/README.md`](../docs/audits/frontends/README.md).

## Building a single frontend

```sh
make FRONTENDS=rust     # or: vala, v, holyc, chapel, ...
```

## Notes

- HolyC runs `#exe` blocks as native code during compilation, including when
  emitting an object or cross-compiling. Compile only trusted sources, or use
  `--safe`.
- For untrusted sources of any language, `--safe` compiles without executing
  the program or compile-time blocks, spawning host tools, reading the
  environment, or reading outside the input roots (`--safe-root` adds more).
  See [`safe-compile.md`](../docs/safe-compile.md).
- Java-specific limitations live in [`micro-java.md`](../docs/micro-java.md) and
  [`jcl-reuse.md`](../docs/jcl-reuse.md).
