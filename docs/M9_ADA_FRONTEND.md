# CFabric — Milestone 9: Ada Frontend (`micro_ada.c`)

## Supported Subset
For protected objects and tasks, see the [Ada frontend](ada.md).

The legacy Ada translator (`src/micro/micro_ada.c`, `--lang=microada`) targets procedural, embedded, and numerical kernels:
- **Program structure**: `with ...;`, `use ...;` (ignored), `--` line comments.
- **Subprograms**: `procedure Main is ... begin ... end Main;`, `function Name(A, B : Integer) return Integer is ... begin ... end Name;`.
- **Variables**: `X : Integer := Expr;`, `X : Integer;`, `X := Expr;`.
- **Control flow**:
  - `for I in A .. B loop ... end loop;`
  - `while Cond loop ... end loop;`
  - `if Cond then ... elsif Cond then ... else ... end if;`
  - `return Expr;`
- **Operators**: `+`, `-`, `*`, `/`, `mod`, `rem`, `/=`, `=`, `<`, `<=`, `>`, `>=`, `and`, `or`, `not`, `16#...#` hex literals, `True`/`False`.
- **Output**: `Put_Line(Integer'Image(Expr));`, `Put_Line(Expr);`.

## Example
See [micro_ada_example.adb](../tests/programs/micro_ada_example.adb).

## Verification
Verified in `tests/frontends/micro/test_micro_conformance.py --sim` across:
- `ada_sum_sq` (`sum_sq(10) = 385`)
- `ada_fib` (`fib(15) = 610`)
- `ada_gcd` (`gcd(48, 18) = 6`)
