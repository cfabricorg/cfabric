# CFabric — Milestone 9: D Frontend (`micro_d.c`)

## Supported Subset
The D frontend (`src/micro/micro_d.c`, `.d`, `--lang d`) targets procedural, systems, and numerical kernels:
- **Program structure**: `import ...;`, `module ...;` (ignored), `//` and `/* ... */` comments.
- **Entry & Functions**: `void main()`, `int main()`, and C-compatible typed functions (`int`, `long`, `uint`, `ulong`, `void`).
- **Variables & Arrays**: `auto x = expr;`, standard C-style declarations, and D static arrays `int[N] a = [1, 2, ...];` / `long[N] a = [...];`.
- **Control flow**:
  - `foreach (i; a .. b) { ... }`
  - `for (...) { ... }`, `while (...) { ... }`, `if (...) { ... } else { ... }`, `return expr;`
- **Operators**: Full C arithmetic, bitwise (`&`, `|`, `^`, `<<`, `>>`), comparison, logical, and compound assignment operators; `true`/`false`.
- **Output**: `writeln(expr);`.

## Example
See [micro_d_example.d](file:///Users/lasarux/ai/projects/compilers/cfabric/tests/programs/micro_d_example.d).

## Verification
Verified in `tests/frontends/micro/test_micro_conformance.py --sim` across:
- `d_sum_sq` (`sum_sq(10) = 385`)
- `d_fib` (`fib(15) = 610`)
- `d_gcd` (`gcd(48, 18) = 6`)
- `d_popcount` (`popcount(0x5A5A5A5A) = 16`)
- `d_dot` (`dot([1,2,3,4], [5,6,7,8]) = 70`)
