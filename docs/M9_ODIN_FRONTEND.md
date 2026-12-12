# CFabric — Milestone 9: Odin Frontend (`micro_odin.c`)

## Supported Subset
The Odin frontend (`src/micro/micro_odin.c`, `.odin`, `--lang odin`) targets procedural, systems, and numerical kernels:
- **Program structure**: `package main`, `import "..."` (ignored), `//` and `/* ... */` comments.
- **Procedures**: `main :: proc() { ... }`, `name :: proc(a: int, b: int) -> int { ... }`, and shared-type parameter lists `name :: proc(a, b: int) -> int { ... }`.
- **Variables & Arrays**: `x := expr`, `x: int = expr`, `x: int`, `arr := [N]int{...}`, `arr: [N]int`.
- **Control flow**:
  - `for i in a..=b { ... }` (inclusive range)
  - `for i in a..<b { ... }` (exclusive range)
  - `for i := 0; i < n; i += 1 { ... }` (C-style loop)
  - `for cond { ... }` and `for { ... }` (while / infinite loop)
  - `if cond { ... } else if cond { ... } else { ... }`
  - `return expr`
- **Operators**: Arithmetic (`+`, `-`, `*`, `/`, `%`), bitwise (`&`, `|`, `^`, `<<`, `>>`), comparisons, logical (`&&`, `||`, `!`), compound assignments (`+=`, `-=`, etc.), `true`/`false`.
- **Output**: `fmt.println(expr)`, `fmt.printf(...)`.

## Example
See [micro_odin_example.odin](file:///Users/lasarux/ai/projects/compilers/cfabric/tests/programs/micro_odin_example.odin).

## Verification
Verified in `tests/frontends/micro/test_micro_conformance.py --sim` across:
- `odin_sum_sq` (`sum_sq(10) = 385`)
- `odin_fib` (`fib(15) = 610`)
- `odin_gcd` (`gcd(48, 18) = 6`)
- `odin_popcount` (`popcount(0x5A5A5A5A) = 16`)
- `odin_dot` (`dot([1,2,3,4], [5,6,7,8]) = 70`)
