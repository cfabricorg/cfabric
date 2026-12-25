# Safe compilation of untrusted sources (`--safe`)

`--safe` compiles a source tree you do not trust without letting the
source reach the host. It is a **capability policy inside the compiler**,
not an operating-system sandbox: safe mode removes the ways a malicious
source can make the *compiler process* execute code, spawn tools, read
the environment, or read/write files outside the places you name. It
does not make the emitted program memory-safe (that is what
`--checked` / `--overflow-checks` are for), and it does not protect
against a memory-safety bug in the compiler itself — run `--safe`
inside your usual OS sandbox/container for hostile input.

```sh
./cfabric --safe -c -o out.o untrusted/main.c
./cfabric --safe --exe -o app untrusted/main.c
./cfabric --safe --verilog -o out.v untrusted/kernel.c
./cfabric --safe --link --emit-only untrusted/a.c untrusted/b.c
./cfabric --safe --safe-root=untrusted/deps -I untrusted/deps -c -o out.o untrusted/main.c
```

## What safe mode guarantees

- **Nothing runs.** Safe mode is compile-only: the generated program,
  its global initializers, test harnesses, GPU kernels and the hosted
  Wren VM never execute. An explicit output mode is required (`-o`,
  `-c`, `--exe`, `--emit-only`, `--verilog`, `--bare-metal`, wasm/JVM/
  LLVM/GPU source emission, `--link -o`, …) and program arguments are
  refused.
- **No compile-time code execution.** HolyC `#exe` blocks are rejected
  with a diagnostic, `--tforth-unsafe` is refused, and Rust `env!`
  cannot embed host environment values into artifacts.
- **No host tools, no dynamic loading.** Only CFabric's own emitters
  and in-process linkers run. Anything that would need `cc`, `clang`,
  `ld`, `codesign`, `objcopy`, `v`, or Lean fails with a
  `--safe: host tool ... is not available` diagnostic instead of
  falling back. That includes `--linker=system`, `--build-py-ext`,
  `--pkg`, `--lean-check`, Vala/V C-header bridges, the V ccache probe
  (`v env VROOT`), and the macOS early-link child. If your target
  shape has no in-process writer, safe mode says so rather than
  spawning a compiler.
- **Reads stay inside the roots.** Every source, header, module, VAPI
  and manifest read is canonicalized with `realpath` and must land
  under an allowed root:
  - the directory of each input file (whole subtree),
  - each `-I` directory,
  - each `--safe-root=<dir>` (repeatable),
  - explicit operator paths such as `--vapidir`, `--py-site-packages`,
    `--py-pkg-graph`, `--crate-graph`, `--n64-ipl3`.
  Absolute paths, `..` escapes and symlinks pointing outside a root
  are refused. Virtual libc headers (`<stdio.h>`, …) are embedded and
  need no root. Standard input has no implicit root; pass `-I .` or
  `--safe-root=.` if stdin source includes headers.
- **The environment is ignored.** `CF_*` knobs (cache dirs, dumps,
  worker counts, buffer growth, pass toggles), `HOME`/`XDG_*` search
  paths, `VROOT`/`VLIBROOT` and `PKG_CONFIG_*` have no effect, so
  artifacts do not depend on — or leak — host environment. Address
  sanitizer-style overrides such as `CF_ASSEMBLER` are likewise off.
- **Bounded, serial work.** `--grow-buffers` is refused (the default
  static input/token limits stay in force) and multi-TU linking runs
  serially in-process instead of forking workers.
- **Outputs cannot clobber inputs.** An output, debug or metadata
  path that resolves to an input file is refused. The only files
  written are the requested artifacts (plus private staging
  directories next to them, published by rename).

## What safe mode does not do

- It is not an OS sandbox: it does not confine the compiler process
  with seccomp/Landlock/namespaces, cap CPU or memory, or block
  network access. Wrap it in your container/sandbox for hostile
  input.
- It does not make emitted code safe. Generated C can still overflow
  buffers at *run* time; combine `--safe` with `--checked` or
  `--overflow-checks` when you want those guarantees.
- `cfpkg` build scripts are trusted build code and are out of scope;
  do not run them on untrusted packages expecting `--safe` semantics.
- Library (`libcfabric`) safe mode is a policy for compilation calls,
  not a sandbox around the host process: embedders remain responsible
  for whatever they do with returned function pointers.

## Library API

```c
typedef struct {
    int enabled;
    const char *const *roots;   /* directories sources may read */
    int n_roots;
} CfSafePolicy;

int cf_set_safe_policy(const CfSafePolicy *policy);
int cf_session_set_safe_policy(CfSession *session, const CfSafePolicy *policy);
void cf_run_global_initializers(void);   /* explicit opt-in; refused in safe mode */
```

With a policy enabled, `cf_compile*` does not run the global
initializer core (call `cf_run_global_initializers()` yourself when
you are ready), and `cf_link_files(..., emit_only=0)` fails — pass
`emit_only=1`. Input directories and link include directories are
added as roots automatically. Policies are per-session. Once you trust
the result, disable the policy on that session and call
`cf_session_run_global_initializers(session)`. It returns -1 while safe
mode is enabled or if the last build failed.

## Examples

Compile a hostile HolyC file that tries to run code at compile time:

```sh
$ ./cfabric --safe --emit-only evil.HC
cfabric: evil.HC:1: holyc: #exe is disabled in safe mode
```

Compile a tree whose headers live next to the sources, plus one extra
dependency directory:

```sh
./cfabric --safe --safe-root=vendor/include -I vendor/include \
    -c -o build/app.o src/main.c
```

Tests: `python3 tests/core/test_safe_mode.py` (also in `make test` /
`make test-portable`).
