# miniperl

`miniperl` is the reduced Perl 5 interpreter Perl uses to bootstrap its own
build. CFabric's frontend implements the *language subset* such scripts need,
lowered directly to CFabric IR — there is no interpreter and no Perl runtime.

Use `.pl` (or `.pm`) files, or `--lang=miniperl` (aliases `perl`, `perl5`).
The Makefile builds this frontend by default.

```sh
make
./cfabric examples/miniperl/hello.pl
./cfabric --lang=miniperl -e 'my $x = 6 * 7; print $x; print "\n";'
```

## What the subset covers

| Feature | Notes |
|---|---|
| Scalars | `$x`, arithmetic `+ - * / %`, comparisons, `&&` and `||`, ternary |
| Strings | `"..."` with `\n \t \r \\ \"`, `'...'` literal, `.` concatenation |
| `print` / `say` | A literal or string-typed variable prints with `%s`, everything else as an integer |
| Control flow | `if` / `elsif` / `else`, `unless`, `while`, `until`, `next`, `last` |
| Arrays | `@a`, `push`, `pop`, `for my $x (@a)`, `@a` yields its length |
| Subroutines | `sub f { ... }`, `sub f($a) { ... }`, `my ($a, $b) = @_;`, recursion |
| Misc | `length`, `exit`, `die`, `++`/`--`, `+= -= *= /= .=`, `my`/`our`/`local` |

Top-level scalars live in the data arena, so a subroutine and the main chunk
share one location. Parameters bind to the first argument slots; a sub with no
signature takes its parameter names from the leading `my (...) = @_;`.

## What it does not do

Hashes (`%h`), references, list literals other than `@_`, regexps, `foreach`
over a range, `sort`/`map`/`grep`, file I/O, and module loading are outside the
subset. Each is diagnosed at compile time rather than miscompiled. Floating
point numbers are also rejected for now.

String values are pointers into the literal pool. `print` chooses `%s` from a
small static type: a string literal, a string-typed variable, or a `.`
concatenation. Concatenating an integer operand is a bug in the current
subset — convert it first or print the parts separately.

## Tests

```sh
make test-miniperl
```
