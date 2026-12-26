# Native Lua frontend

The default Make build includes the experimental Lua frontend. It uses
CFabric’s native code generators and linker. LuaJIT is optional and used
only for comparison tests. Build the compiler with just this frontend using
`make FRONTENDS=lua cfabric`. No Lua library, interpreter or generated C
is needed for native output.

```sh
make -j
./cfabric examples/lua/weighted.lua
./cfabric --stats -o weighted examples/lua/weighted.lua
./weighted
./cfabric -c -o weighted.o examples/lua/weighted.lua
./cfabric --lang=lua -e 'print(2^10)'
make test-lua
```

The script runs at top level. Defining a function named `main` does not
call it. Use `--lang=microlua` for the older translator and its implicit
entry point. Embedders can call `cf_compile_lua(source)` and retrieve the
script as `int (*)(void)` with `cf_get_fn("main")`.

For several independent scripts, use `./cfabric --lua-batch build examples/lua/*.lua`.
The output directory must exist. Each script produces a native executable
named after the file without its extension. Duplicate names are rejected.
A compile error stops the batch and leaves earlier outputs in place.

## How compilation works

The first pass identifies reachable calls and specializes each function
by argument types and dense table lengths. The second pass emits CFabric
IR nodes into an IPCore per specialization. Numeric loops with a proven
range can index tables directly. Other indices are checked at runtime.
Chunk variables shared with named functions use static storage. Tables
use stack storage and can be passed by reference.

## Compatibility

This is a subset of Lua with double precision numbers. It supports
conditionals, numeric loops, `ipairs`, repeat and while loops, parallel
assignment, named functions, some recursion, string literals, literal
concatenation, and selected `math`, `bit`, `string.len`, `print` and
`io.write` operations. See [the examples](../../../examples/lua).

Types and table lengths must stay fixed. Tables are dense numeric arrays.
Out-of-range literal indices are compile errors. Invalid dynamic indices
abort the process, including when embedding the JIT. Strings cannot contain NUL.
General dictionaries, metatables, escaping closures, multiple return
values, varargs, general module loading, coroutines and the full standard library are
unsupported. Uncalled function bodies are skipped during specialization.

## LuaJIT bit operations

The compiler resolves the built-in `bit` module and local aliases statically.
The supported operations are `band`, `bor`, `bxor`, `bnot`, `tobit`, `lshift`,
`rshift`, `arshift`, `rol`, `ror` and `bswap`. Use 32-bit integer inputs.

```lua
local bits = require("bit")
local function rotate(x)
    return bits.ror(x, 1)
end
print(rotate(3))
```

`--lang=luajit` is an alias for the native source frontend. LuaJIT bytecode,
FFI and JIT control APIs are outside this subset.

## Performance

Conditions branch directly on short-circuit operands. Small straight-line
inner loops over tables can be unrolled for up to 16 iterations. Assigning
to the index disables the transformation. On ARM64, a single assignment
over an even number of elements can use two double-precision NEON lanes
when all table accesses use the loop index directly. Other subscripts and
multi-statement bodies retain scalar ordering.

On native ARM64 and x86-64, a pure numeric function with one argument
and multiple self-calls in a return expression can reuse results for
integer arguments 1 through 63. A fresh 576-byte stack cache is shared
only within one call tree. Captures, I/O, other function calls and table
construction disable caching. Both caching and loop unrolling are disabled
by `--density`, `-O0` and debug builds. For short pure numeric recursions
with a base case and two recursive calls, the shared IR optimizer can inline one
level when caching is unavailable. The `calls.lua` benchmark exercises
this path with two changing arguments.

Run `python3 bench/lua/compare.py results.csv` with Lua, luac and LuaJIT
on PATH to measure fresh processes. Timings include process startup.
