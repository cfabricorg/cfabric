# CFabric — Milestone 9: Mojo Frontend (`micro_mojo.c`)

## Supported Subset
The Mojo frontend (`src/micro/micro_mojo.c`, `.mojo`, `--lang mojo`) targets procedural and numerical kernels:
- **Program structure**: `import ...`, `from ... import ...` (ignored), `#` line comments, Python-style indentation.
- **Functions**: `fn main():`, `fn name(a: Int, b: Int) -> Int:`, `def name(...):`.
- **Variables**: `var x = expr`, `let x = expr`, `var x: Int = expr`.
- **Control flow**:
  - `for i in range(n):`, `for i in range(a, b):`
  - `while cond:`
  - `if cond:` / `elif cond:` / `else:`
  - `return expr`
- **Operators**: Arithmetic (`+`, `-`, `*`, `/`, `//`, `%`), bitwise (`&`, `|`, `^`, `<<`, `>>`), comparisons, logical (`and`, `or`, `not`), `True`/`False`.
- **Output**: `print(expr)`.

## Example
See [micro_mojo_example.mojo](file:///Users/lasarux/ai/projects/compilers/cfabric/tests/programs/micro_mojo_example.mojo).

## Verification
Verified in `tests/frontends/micro/test_micro_conformance.py` across:
- `mojo_sum_sq` (`sum_sq(10) = 385`)
- `mojo_fib` (`fib(15) = 610`)
- `mojo_gcd` (`gcd(48, 18) = 6`)
- `mojo_popcount` (`popcount(0x5A5A5A5A) = 16`)
