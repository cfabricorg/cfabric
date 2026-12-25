# Security Policy

## Supported versions

Security fixes land on the current `1.x` line. Older tags are not maintained.

## Reporting a vulnerability

Please report suspected vulnerabilities privately to **pedro@whistar.com**
rather than opening a public issue. Include:

- affected version (`cfabric --version`), host OS/architecture,
- the smallest C input or command that triggers the issue,
- what happens (crash, out-of-bounds write, code execution outside the JIT
  slab, etc.) and the expected behaviour.

You will get an acknowledgement within a few days. Once a fix exists, we will
coordinate disclosure and credit you unless you prefer otherwise.

## Scope

CFabric is a compiler and JIT: by design it compiles and executes C source
provided by the user, with the same trust level as running that source natively.
Reports that a malicious C program can execute arbitrary code are therefore not
vulnerabilities by themselves.

In scope:

- memory-safety bugs in the compiler or runtime that a *malformed C input* can
  trigger outside the JIT slab (out-of-bounds reads/writes, stack overflows,
  use-after-free),
- failures of the W^X/mprotect transitions that leave writable memory
  executable or corrupt the host process,
- incorrect resolution of FFI symbols that calls a different function than the
  source names,
- build or packaging issues that execute unintended code.

Out of scope:

- running untrusted C on purpose (that is what the compiler is for;
  `--safe` additionally refuses to execute or read outside the named
  roots while compiling, but it is a compiler policy, not an OS
  sandbox — see [`docs/safe-compile.md`](docs/safe-compile.md)),
- missing sandboxing around generated code,
- resource exhaustion from an intentionally huge input beyond the documented
  capacity limits (those are diagnosed).
