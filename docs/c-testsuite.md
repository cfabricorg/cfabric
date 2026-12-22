# c-testsuite conformance

[c-testsuite](https://github.com/c-testsuite/c-testsuite) is a community-maintained
database of small C compiler test cases with a TAP-compatible runner interface.
Its `single-exec` suite contains 220 self-contained C programs. Each test consists
of:

- `tests/single-exec/NNNNN.c` — the program, with `main` as the entry point;
- `tests/single-exec/NNNNN.c.expected` — the exact combined stdout and stderr;
- `tests/single-exec/NNNNN.c.tags` — requirements such as `portable`, `c89`, `c99`,
  `needs-libc`, and `needs-cpp`.

A test passes when the compiler builds it, the resulting program exits with status
0, and its combined stdout and stderr match `.expected` byte-for-byte. The suite is
a useful, independent check of C99 preprocessing, declarations, type rules, and
runtime lowering that complements CFabric's differential corpus.

## Status

CFabric passes **220/220** `single-exec` tests on macOS ARM64 using hosted native
executables produced by `cfabric -o`.

## How it improved the compiler

Running the suite from a 206/220 baseline exposed 14 independent bugs and gaps.
Each one now has a regression in the C frontend or object writer:

| Test | Missing behavior | Fix |
| :--- | :--- | :--- |
| `00051` | `switch` body without braces | Accept a single statement as a `switch` body and make statement skipping understand labelled/nested forms. |
| `00104` | Hex literal `0xffffffff` typed as a 64-bit `long` | Implement C99 6.4.4.1 literal typing: unsuffixed hex/octal/binary constants may become `unsigned int` before a wider signed type. |
| `00121` | `int f(int), g(int), a;` | Support mixed function and object declarators at file scope. |
| `00152` | `#line` ignored and not macro-expanded | Macro-expand the `#line` operand and shift the line map used by `__LINE__` and token locations. |
| `00162` | `int x[const *]` array parameter | Accept qualified and `*` array parameter declarators. |
| `00170` | Forward enum tag conflicting with its definition | Complete forward-declared enum tags consistently with earlier declarations. |
| `00201` | `CAT(A,B)(x)` did not rescan to `xy` | Match standard hide-set behavior when a macro's argument list comes from the surrounding token stream. |
| `00202` | `A ## B+` produced `++` | Keep pasted/substituted arguments as distinct tokens from following body tokens. |
| `00204` | `va_arg(ap, struct s7)` rejected | Support `va_arg` of struct/union values under the internal by-address variadic convention. |
| `00206` | `#pragma push_macro`/`pop_macro` ignored | Implement a macro-definition save stack for both pragmas. |
| `00209` | Function-type parameter declarators | Parse abstract and grouped parameter declarators such as `int f1(int (), int)` and array-of-function-pointer parameters. |
| `00210` | `__attribute__` inside a cast's abstract declarator | Parse attributes inside grouped abstract declarators and type names. |
| `00216` | Empty struct size and overlapping pointer initializers | Give empty structs size zero and let later designators replace earlier pointer initializers in the object writer. |
| `00219` | `_Generic` qualifier matching and `_Generic(... )()` | Track `const` per pointer depth for `_Generic` matching, apply lvalue conversion to the controlling expression, and allow postfix calls on the selected expression. |

The fixes were validated against the existing differential suite (53/53) and the
C, linker, object, switch, preprocessor, and redeclaration regression suites.

## Running the suite

### One command

```sh
make
make test-c-testsuite
```

`test-c-testsuite` clones c-testsuite into `build/c-testsuite` on first use, writes
a `cfabric` runner under the suite's `runners/single-exec/` directory, and runs
the TAP suite. It needs `git`, `python3`, and network access the first time.

To refresh an existing clone and rerun:

```sh
python3 tests/external/c-testsuite/run.py --refresh
```

Useful options:

```sh
python3 tests/external/c-testsuite/run.py \
  --cfabric ./cfabric \
  --suite-dir build/c-testsuite
```

`CF_CTESTSUITE_DIR` can also select the clone directory. The command exits 0 only
when every test passes; failures are reported as TAP `not ok` lines.

### Manual run

If you already have a checkout of the suite, you can run it directly. Create an
executable runner at `runners/single-exec/cfabric` in the c-testsuite checkout:

```sh
#!/bin/sh
set -u
t="$1"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/cfabric-ctest.XXXXXX") || exit 1
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

if ! /path/to/cfabric -o "$tmp/a.out" "$t" >"$tmp/compile" 2>&1; then
    cat "$tmp/compile" >&2
    exit 1
fi
if ! "$tmp/a.out" >"$tmp/out" 2>&1; then
    cat "$tmp/out"
    exit 1
fi
diff -u "$t.expected" "$tmp/out"
```

Then from the c-testsuite root:

```sh
chmod +x runners/single-exec/cfabric
./single-exec cfabric
```

The generated TAP output reports `ok`/`not ok` for every `single-exec` test.
