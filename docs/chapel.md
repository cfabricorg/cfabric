# Chapel in CFabric

CFabric has an experimental [Chapel frontend](../src/frontend/chapel/).
It tokenizes Chapel, resolves scoped bindings, checks a typed syntax tree
and emits internal C for CFabric's existing compiler pipeline. It needs no
external Chapel compiler. It implements a numerical subset of standard
Chapel. The [roadmap](../src/frontend/chapel/PLAN.md) tracks compatibility.

## Run the examples

From the repository root, use the default build or build with only C
and Chapel in a clean checkout.

```sh
make -j8 FRONTENDS='c chapel' LEGACY_MICRO=0 cfabric
./cfabric examples/chapel/sum_sq.chpl
./cfabric --parallel=4 --explain-parallel examples/chapel/relu.chpl
python3 tests/frontends/chapel/test_chapel.py
```

The [sum of squares](../examples/chapel/sum_sq.chpl) prints 385. The
[ReLU program](../examples/chapel/relu.chpl) checks 1,048,579 elements
and prints the mismatch count, expected to be zero. The procedure borrows
both arrays and queries their shared domain.

```chapel
proc relu(const ref x: [?D] real(32), ref y: [D] real(32)) {
    forall i in D do y[i] = max(x[i], 0.0:real(32));
}
```

`--lang=chapel`, `--lang=chpl` and the old `--lang=microchapel` alias
select the same frontend. The legacy translator has been removed.

## Supported subset

| Construct | Current limits |
|---|---|
| Scalar expressions | Decimal literals, arithmetic, comparisons, logical operators, casts, matching numeric `min` and `max`. Types include `bool`, signed `int` and `real` at 32 or 64 bits. |
| Declarations | Scoped `var`, `const` and scalar `param` with restricted constant expressions. No param specialization. |
| Procedures | Define before use. Typed scalar arguments, scalar or void returns and scalar C exports. Use module statements or a zero-argument `proc main()`. |
| Control flow | Blocks, `if`, `while`, `for` and `forall` with braces or single statements. Unit ranges use `..` or `..<`. |
| Domains | Constant rectangular domains with one or two dimensions. Nonzero origins, empty ranges and tuple iteration are supported. Each extent must fit a signed 32-bit integer. |
| Arrays | Zero-initialized local dense storage, indexed reads and writes, `.size`, scalar fills and same-domain whole-array arithmetic. One queried rank-one domain per procedure with explicit `ref` or `const ref` arrays. |
| Reductions | Direct scalar results such as `return + reduce (x * y);` over one shared domain. Elements are visited in flat storage order before optimization. |
| Output | One scalar per `writeln`. Formatting uses the C runtime and may differ from upstream. |

Array arguments and promoted operands currently require the same declared
domain. Equal extents in independently declared domains are insufficient.
The compiler uses a checked offset for general subscripts and can reuse a
known domain coordinate directly. Hosted array programs use `calloc` and
`free`. Invalid extents, bounds errors and allocation failures terminate
the generated process. Avoid these paths inside a long-lived embedded host.

The current implementation lowers supported `forall` bodies to serializable
loops. Use `--parallel=N` to enable CFabric's automatic CPU loop dispatch.
Only eligible loops are outlined. Check actual dispatch in diagnostics.
This is not a general implementation of task intents or a race detector.

Modules, overloads, general generics, slicing, user-defined iterators,
`coforall`, synchronization variables, distributed locales and GPU placement
remain open. Full Chapel compatibility and numerical parity across targets
have not been established.
