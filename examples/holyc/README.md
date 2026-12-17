# HolyC examples

Run these commands from the repository root after `make`. Both versions
of `readings.HC` skip missing samples and print a mean of `10.75`.

```sh
./cfabric -std=holyc examples/holyc/standard/readings.HC
./cfabric -std=holyc-lang examples/holyc/extensions/readings.HC
```

## Standard HolyC subset

Use `-std=holyc` to check these examples without extensions.

| Program | What it shows |
| --- | --- |
| [readings.HC](standard/readings.HC) | Average an array using `F64`, an index and an explicit element count. |
| [transpose.HC](standard/transpose.HC) | Print a two-dimensional array by column and call a function without parentheses. |
| [grades.HC](standard/grades.HC) | Read variadic arguments, match score ranges and catch a packed exception code. |

## holyc-lang extensions

Use `-std=holyc-lang` for these examples. This is the default mode.

| Program | What it shows |
| --- | --- |
| [readings.HC](extensions/readings.HC) | Average `F32` entries using `auto`, a range loop and `continue`. |
| [palette.HC](extensions/palette.HC) | Invert RGB values passed by value, preserving the original palette. |
| [primes.HC](extensions/primes.HC) | Grow an `IntVec` and iterate over known primes. |
| [initials.HC](extensions/initials.HC) | Pass `holy code` as arguments to hosted `Main` to print `HC`. |
| [mode.HC](extensions/mode.HC) | Select code with `#ifjit`, call C's `sqrtf` and inspect its return type. |

```sh
./cfabric -std=holyc-lang examples/holyc/extensions/initials.HC holy code
./cfabric -std=holyc-lang examples/holyc/extensions/mode.HC
./cfabric -std=holyc-lang --exe -o /tmp/mode examples/holyc/extensions/mode.HC
/tmp/mode
```

## CFabric host integration

The original examples work in both modes. [hello.HC](hello.HC) reads
script arguments, [inline.HC](inline.HC) selects target assembly and
[squares.HC](squares.HC) generates source with `#exe`. Compile only trusted
files and includes because `#exe` runs native code during compilation.

See the [HolyC guide](../../docs/holyc.md) for dialect and runtime details.
