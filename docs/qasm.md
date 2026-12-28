# OpenQASM 2 in CFabric

A quantum circuit frontend on a small statevector runtime. No external
simulator: the compiler embeds `src/runtime/q/q_core.c` as the `CF_RT_GROUP_Q`
CORE capability and translates the circuit into C that drives it, so JIT,
`--exe`, `-e` and stdin all work.

```sh
make
./cfabric examples/qasm/bell.qasm
./cfabric --qasm-shots=200 --qasm-seed=7 examples/qasm/bell.qasm
make test-qasm
```

The four `.qasm` examples are `bell.qasm`, `ghz.qasm`, `grover2.qasm`
(2-qubit search for `|11>` in one iteration) and `teleport.qasm` (with
`if (c == N)` feed-forward). Two hybrid C programs drive `cfrt_q_*` directly
with a classical loop:

```sh
./cfabric examples/q/chsh.c   # CHSH inequality, 2000 shots per setting -> S ~ 2.85
./cfabric examples/q/qaoa.c   # p=1 QAOA for triangle Max-Cut, exact <cut> ~ 2
```

## Backends and noise

`.qasm` compiles to one of three embedded runtimes:

| Flag | Runtime | Qubit cap | Gates / notes |
| :--- | :--- | :--- | :--- |
| `--qasm-backend=state` (default) | `cfrt_q_*` | 24 | all gates; `CF_QASM_STATE` amplitude dump |
| `--qasm-backend=stab` | `cfrt_st_*` | 1024 | Clifford only: `h x y z s sdg cx cz cy swap id`; `ctrl @` of X/Z/Y; non-Clifford gates give a diagnostic |
| `--qasm-backend=dm` | `cfrt_dm_*` | 10 | all gates, exact density-matrix noise |
| `--qasm-backend=auto` | probe → `stab` or `state` | 1024 / 24 | uses the stabilizer backend when the circuit is Clifford; falls back to the statevector for non-Clifford circuits ≤24 qubits and diagnoses larger ones. Noise or `CF_QASM_STATE` forces the statevector backend. |

`--qasm-noise=P` (default 0) applies a channel after every primitive gate call
on each qubit that gate touches (controls included): `--qasm-noise-model`
selects `depolarizing` (default), `bitflip` or `phaseflip`. With `state` the
channels are stochastic trajectories (`cfrt_q_*`), with `dm` they are exact
(`cfrt_dm_*`); `stab` rejects noise and `CF_QASM_STATE` requires `state`.

```sh
./cfabric --qasm-backend=stab examples/qasm/ghz.qasm        # Clifford path
./cfabric --qasm-backend=dm --qasm-noise=0.05 examples/qasm/bell.qasm
./cfabric --qasm-backend=stab --qasm-shots=200 examples/qasm/grover2.qasm
```

## Shots and seeding

- `--qasm-shots=N` (1..10,000,000, default 1) runs the circuit `N` times and
  prints a histogram per classical register: `c=11 503/1000`, in first-seen
  order.
- `--qasm-seed=N` seeds the measurement PRNG once before the first shot. The
  default (0) is the runtime's fixed default seed, so a run is reproducible.
- With `--qasm-shots=1` the output is the bare register value, one line per
  register: `c=11`.

## Language subset

- `OPENQASM 2.0;` / `OPENQASM 3.0;`, `include "file";`, `barrier`.
- `include "lib.qasm";` is resolved relative to the including file's directory
  (then the working directory), recursively with a depth cap of 16 and cycle
  detection; missing files are an error. `stdgates.inc` and `qelib1.inc` are
  built-in no-ops (their gates are already in the built-in table).
- `qreg name[n];`, `creg name[n];`, or OpenQASM 3 declarations
  `qubit[n] name;` / `qubit name;` and `bit[n] name;` / `bit name;` /
  `bit name = measure q[i];` (multiple registers; quantum cap depends on
  `--qasm-backend`, classical registers up to 64 bits).
- `measure q[i] -> c[j];`, `measure q -> c;`, `measure q;` (discard),
  `c = measure q;`, `reset q[i];`, `reset q;`,
  `if (creg == N) <gate|measure|reset>;`.
- Broadcast: a bare register as a gate operand applies the gate to every
  element (`h q;`, `x q;`), pairwise for equal-sized registers (`cx a, b;`), or
  repeating a single qubit across a register (`cx ctrl, tgt;`).
- Gates: `h x y z s sdg t tdg id rx ry rz p u1 u2 u3 cx cz cy swap crz cp cu1
  ch cu3 ccz ccx cswap` plus the `U`/`CX` primitives and aliases `cnot`,
  `toffoli`, `fredkin`, `cphase`, `cnot`.
- OpenQASM 3 modifiers and phases: `ctrl @ g`, `negctrl @ g`, `ctrl(n) @ g`,
  `negctrl(n) @ g` (chainable, broadcast over registers), `gphase(theta)`, and
  the OpenQASM 3 `U(theta, phi, lambda)` primitive with its `e^{i theta/2}`
  phase (so `U(...) ; gphase(...)` and `ctrl @ U(...) ; ctrl @ gphase(...)`
  compose exactly). Single-qubit gates under controls lower to
  `cfrt_q_cgate`, phases to `cfrt_q_phase_mask`.
- User-defined `gate` definitions may shadow built-in gate names (the
  itsubaki `stdgates` style); `def name(qubit a, qubit[n] r, int k, float t) { ... }`
  subroutines take qubit, qubit-register or classical parameters; `return;` is
  accepted as a no-op (value returns are diagnosed).
- `const <type> name = <expr>;` compile-time constants; `int`/`float`/`double`/
  `bool`/`angle` variable declarations create runtime classical variables
  (`long long`/`double` in the generated C) usable in gate parameters,
  classical conditions and assignments (`=`, `+=`, `-=`, `*=`, `/=`, `%=`).
  Declarations inside `if`/`while` blocks are hoisted; names may not shadow.
  Compile-time values of initializers are still used for register sizes, qubit
  indices and `for` bounds (keep those `const` or unmodified).
- `if (<classical expr>) { ... }` with `! && || == != < > <= >=` over classical
  bits/registers/variables, or a single conditional statement.
- `while (<classical expr>) { ... }` emits a real C loop (runtime exit, no
  unrolling limit).
- `for int i in [start:end] { ... }` loops (inclusive bounds, compile-time
  unrolled; nested loops, `<<`, `**`, `int(...)`, `float(...)`, `sqrt` and
  `pow` in bounds). Loop variables work in qarg indices and parameters.
- User-defined gates: `gate name(params) a, b { ... }` are expanded by inlining
  with parameter substitution; bodies may call built-ins or earlier user gates.
  Recursion is rejected. `opaque` and custom definitions with the same name as
  a built-in are rejected.
- Parameter expressions: numbers, `pi`, `+ - * / ^`, parentheses, and
  `sin cos tan exp ln sqrt`. They are emitted as C expressions (calling libm
  when needed).
- Gate/qubit aliasing is rejected (`cx q[0], q[0];` is a diagnostic, not a
  no-op).

## Bit ordering and output

- Basis index is little-endian: qubit `q` is bit `q` of the amplitude index,
  matching the OpenQASM specification.
- A classical register is printed as `name=bits` with the highest classical
  index on the left (`c[2]c[1]c[0]`), matching Qiskit. The `if (c == N)`
  comparison uses the same integer value (`c[0]` is the least significant bit).
- `CF_QASM_STATE=1` prints `state <index> <re> <im>` for every amplitude before
  measurement; `CF_QASM_DUMP_C=1` prints the generated C program to stderr.

## Runtime API (`cfrt_q_*`)

| Function | Meaning |
| :--- | :--- |
| `void *cfrt_q_alloc(i64 n)` | statevector for `n` qubits (1..24), `NULL` otherwise |
| `cfrt_q_free(h)` | release |
| `cfrt_q_gate1(h, q, code, theta)` | 0 H, 1 X, 2 Y, 3 Z, 4 S, 5 T, 6 Rx, 7 Ry, 8 Rz, 9 P |
| `cfrt_q_u3(h, q, theta, phi, lambda)` | arbitrary single-qubit U3 in one pass |
| `cfrt_q_gate2(h, q0, q1, code, theta)` | 0 CX, 1 CZ, 2 CY, 3 SWAP, 4 CRz, 5 CP, 6 CH, 7 CRy, 8 CRx |
| `cfrt_q_gate3(h, q0, q1, q2, code)` | 0 CCX, 1 CSWAP |
| `cfrt_q_measure(h, q)` | sample, collapse, renormalize; returns 0 or 1 |
| `cfrt_q_reset(h, q)` | measure and flip back to `|0>` |
| `cfrt_q_prob(h, q)` | `P(qubit == 1)` without collapse |
| `cfrt_q_re(h, i)`, `cfrt_q_im(h, i)` | amplitude at basis index `i` |
| `cfrt_q_sample(h, mask)` | sample all qubits in `mask` at once, collapse; returns bits in place |
| `cfrt_q_bitflip(h, q, p)` | stochastic X channel with probability `p` |
| `cfrt_q_phaseflip(h, q, p)` | stochastic Z channel with probability `p` |
| `cfrt_q_depolarize(h, q, p)` | stochastic X/Y/Z each with probability `p/3`, total `p` |
| `cfrt_q_seed(u64)` | seed the measurement and noise PRNG |

The noise channels are statevector trajectories: each call samples the channel
once with the runtime PRNG, so run many shots (or `--qasm-shots`/a C loop) to
estimate noisy expectation values. The channels are not reachable from `.qasm`
source, only from a C host. See `examples/q/bitflip_code.c` for the 3-qubit
repetition code under bit-flip noise (logical error rate `3p^2 - 2p^3` vs raw
`1-(1-p)^3`).

For exact noisy expectations there is a second runtime group
`CF_RT_GROUP_QDM` (`src/runtime/q/qdm_core.c`, native-only, ≤10 qubits) that
propagates a density matrix `rho` as `U rho U^dagger` and applies channels as
exact Pauli blends:

| Function | Meaning |
| :--- | :--- |
| `void *cfrt_dm_alloc(i64 n)` / `cfrt_dm_free(h)` | 2^n × 2^n density matrix, `NULL` past 10 qubits |
| `cfrt_dm_gate1(h, q, code, theta)` | same 1-qubit codes as `cfrt_q_gate1` |
| `cfrt_dm_u3(h, q, theta, phi, lambda)` | U3 on the density matrix |
| `cfrt_dm_gate2(h, q0, q1, code, theta)` | CX CZ CY SWAP CRz CP CH CRy CRx |
| `cfrt_dm_bitflip(h, q, p)` / `phaseflip` / `depolarize` | exact Pauli channels |
| `cfrt_dm_prob(h, q)` | `P(qubit == 1)` from the diagonal |
| `cfrt_dm_prob_index(h, i)` | diagonal population of basis state `i` |
| `cfrt_dm_purity(h)` | `Tr(rho^2)` |
| `cfrt_dm_seed(u64)` | seed the projective measurement RNG |
| `cfrt_dm_cgate(h, mask, target, code, theta)` | 1-qubit gate on target when all mask bits are 1 |
| `cfrt_dm_phase_mask(h, mask, theta)` | masked phase unitary `U rho U^dagger` |
| `cfrt_dm_gate3(h, q0, q1, q2, code)` | 0 CCX, 1 CSWAP |
| `cfrt_dm_reset(h, q)` | trace out qubit `q` and re-prepare `|0>` |
| `cfrt_dm_amplitude_damp(h, q, gamma)` | amplitude-damping channel with rate `gamma` |
| `cfrt_dm_measure(h, q)` | sample and collapse a projective Z measurement; returns 0/1 |
| `cfrt_dm_re(h, i, j)`, `cfrt_dm_im(h, i, j)` | entry `rho[i][j]` |
| `cfrt_dm_linear_entropy(h)` | `1 - Tr(rho^2)` |

`examples/q/bitflip_code_dm.c` runs the same repetition code exactly and prints
raw `0.142625` / logical `0.007250` for `p = 0.05` (matching `1-(1-p)^3` and
`3p^2-2p^3` to the printed digits), plus the purity after the channels.

2-qubit and 3-qubit gates iterate only the `2^(n-2)` / `2^(n-3)` amplitudes
they touch; `cfrt_q_cgate` and `cfrt_q_phase_mask` use the sparse `N/4` / `N/8`
subspace for one or two controls (`N/2` / `N/4` for phases) and scan only for
three or more. The `.qasm` frontend also has a peephole pass on the emitted
body that cancels self-inverse single-qubit pairs (`H H`, `X X`, `Y Y`, `Z Z`),
merges same-axis rotations (`Rx/Ry/Rz/P` with equal codes, `S S → Z`,
`T T → S`) on the same qubit while no other gate touches it, for `state` and
`dm`. The catalog is available to any frontend that mentions the names;
`--rt-list` lists them. It is a CORE capability: native link step only (JIT,
`--exe`, `--link`), not `-c` or `--verilog`.

## Oracle

`tests/frontends/qasm/oracle_itsubaki.py` cross-checks amplitudes against
[itsubaki/qasm](https://github.com/itsubaki/qasm) (Go, OpenQASM 3). Its bit
display puts qubit 0 on the left, so the script reverses its bitstrings when
mapping onto our little-endian index and compares up to a global phase. The
same states are committed in `tests/frontends/qasm/oracle_golden.json`, so
`make test-qasm` verifies against the oracle without Go; the live check is:

```sh
git clone --depth 1 https://github.com/itsubaki/qasm /tmp/qasm-src
(cd /tmp/qasm-src && go build -o /tmp/qasm-go .)
make test-qasm-oracle QASM_ORACLE=/tmp/qasm-go
# regenerate the golden file:
QASM_ORACLE=/tmp/qasm-go python3 tests/frontends/qasm/oracle_itsubaki.py --write-golden tests/frontends/qasm/oracle_golden.json
# run the unmodified upstream testdata files (statevector comparison):
make test-qasm-itsubaki QASM_ORACLE=/tmp/qasm-go ITSIBAKI_DIR=/tmp/qasm-src
# or directly:
QASM_ORACLE=/tmp/qasm-go python3 tests/frontends/qasm/oracle_itsubaki.py --itsubaki-dir /tmp/qasm-src
```

`examples/qasm/error_correct.qasm` exercises the OpenQASM 3 forms (gate
definitions with `U`/`gphase`/`ctrl @`, `bit m = measure`, boolean `if` blocks)
with the 3-qubit bit-flip code; it always prints `out=1`.

## Stabilizer backend

A third native runtime group `CF_RT_GROUP_STAB`
(`src/runtime/q/stab_core.c`, ≤1024 qubits) simulates Clifford circuits with an
Aaronson–Gottesman tableau over multi-word bitvectors. Cost is polynomial in
the qubit count, so 32-, 100- or 1024-qubit Clifford circuits run and sample
where the statevector would need terabytes.

| Function | Meaning |
| :--- | :--- |
| `void *cfrt_st_alloc(i64 n)` / `cfrt_st_free(h)` | 1..1024 Clifford qubits |
| `void *cfrt_st_clone(h)` | copy a handle (for shot sampling) |
| `cfrt_st_seed(u64)` | seed measurement outcomes |
| `cfrt_st_gate1(h, q, code)` | 0 H, 1 X, 2 Y, 3 Z, 4 S, 5 SDG |
| `cfrt_st_gate2(h, q0, q1, code)` | 0 CX, 1 CZ, 2 SWAP, 3 CY |
| `cfrt_st_measure(h, q, basis)` | measure and collapse in basis 0 Z, 1 X, 2 Y; returns 0/1 |
| `cfrt_st_reset(h, q)` | measure Z and flip back to `|0>` |
| `cfrt_st_prob(h, q)` | `P(qubit == 1)`: 0, 0.5 or 1, no collapse |
| `cfrt_st_sample(h, mask)` | sample qubits 0..62 without modifying the state (returns bits in place) |
| `cfrt_st_expect(h, xmask, zmask)` | Pauli expectation on qubits 0..63: +1, -1 or 0 |

`examples/q/ghz_stabilizer.c` builds and measures a 32-qubit GHZ state
(`P = 0.50` for qubit 0 and qubit 31, then all 32 measurements agree). For
shots of wider states clone the handle and measure the clone. The stabilizer
runtime has no noise channels and no non-Clifford gates (T, Rx, Ry, Rz,
arbitrary U3); use the statevector or density-matrix groups for those.

## Limits

- 24 qubits (256 MB statevector) for `cfrt_q_*`, 10 qubits for exact
  density-matrix `cfrt_dm_*`, 1024 qubits for Clifford-only `cfrt_st_*`;
  statevector noise is stochastic trajectories
  (`cfrt_q_bitflip`/`phaseflip`/`depolarize`), density-matrix noise is exact
  (`cfrt_dm_*`). `cfrt_st_sample` and `cfrt_st_expect` cover qubits 0..62 and
  0..63 respectively; for wider states clone and measure.
- `--qasm-backend=stab` requires direct Clifford gates; a user-defined
  `gate` that expands to `U`+`gphase` is (correctly) rejected as non-Clifford
  even if the resulting map happens to be Clifford.
- Single-shot semantics for hybrid programs beyond `--qasm-shots`; for classical
  loops around circuits call the `cfrt_q_*` functions directly from C.
- Classical values used for register sizes, qubit indices and `for` loop
  bounds are compile-time: `for` is unrolled with a cap of one million
  iterations, and assignments to a compile-time variable do not update the
  extent used by sizes/bounds. `while` loops run at run time. `def` bodies
  support gate/`def` calls, barriers, and `return;`; local variable
  declarations/`if`/`while` inside `def` bodies are not supported (use
  top-level or block statements). All 22 circuit files in the upstream
  itsubaki `testdata`/`svg` directories compile and run; 11 of them (those
  without measurements) are statevector-verified against itsubaki/qasm
  (`--itsubaki-dir`, see below).

## TODO

- [ ] **Stabilizer gate-body recognition**: classify user `gate` definitions
  built from `U`/`gphase`/`ctrl @` (e.g. the itsubaki `stdgates.qasm` H/X/CX)
  as Clifford so `--qasm-backend=stab` and `auto` can use them instead of
  rejecting or falling back.
- [ ] **Def bodies**: local variable declarations, `if`/`while`, and
  value-returning `def ... -> T` subroutines.
- [ ] **Compile-time refresh**: update size/index/`for`-bound values when a
  variable is reassigned before use, or reject such assignments explicitly.
- [ ] **Include source maps**: keep per-token file/line so diagnostics inside
  included files report the included path and line rather than the top-level
  file's combined line number; add `-I` include search directories.
- [ ] **Noise breadth**: amplitude-damping/dephasing/readout-error models and
  per-qubit probabilities for `--qasm-noise`; wire the new QASM noise models
  into the density-matrix backend for exact results where applicable.
- [ ] **Runtime API polish**: multi-word masks for `cfrt_st_sample` (currently
  0..62) and `cfrt_st_expect` (0..63), direct joint sampling without clone,
  and Pauli-expectation helpers for the density matrix.
- [ ] **Density-matrix observables**: partial trace / reduced density matrices,
  fidelity, von Neumann entropy, arbitrary Pauli-string expectations, and
  larger qubit counts (sparse or hybrid with the stabilizer backend).
- [ ] **Statevector performance**: parallelise large gates with the pthread
  runtime, fuse arbitrary consecutive single-qubit gates through a
  matrix-argument capability, and add 20–24-qubit benchmarks showing
  before/after timings.
- [ ] **Hardening**: fuzz malformed `.qasm` inputs, run ASAN/UBSAN on the
  parser and runtime CORE units, and cover `--exe`/hosted paths for all
  backends and large stabilizer circuits in CI.
- [ ] **Upstream conformance**: run more of itsubaki/qasm's executor test
  corpus through the frontend, not just the 11 statevector-compared
  `testdata` files.
