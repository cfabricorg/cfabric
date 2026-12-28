# Reference V compatibility notes

**All 44 findings from the December 26 review have upstream fixes.**
On December 27, 2026, we checked the 14 previously open findings on
[V `48c29ff913`](https://github.com/vlang/v/commit/48c29ff91337ab70897af1bceca1d59652fcda20).
All 12 standalone examples produced the expected output with Clang and
native ARM64 on macOS. Both autofree tests passed with `VJOBS=1` and `VJOBS=4`.

The failure descriptions for those findings refer to
[V `b4ad92c93d`](https://github.com/vlang/v/commit/b4ad92c93de2c670acf414feaa7d338189a7c3ad)
unless another revision is named.

Unless specified, the checks use macOS ARM64 with
`v -gc none -cc clang run main.v` and `v -gc none -b arm64 run main.v`.

The previous 30 fixes are in
[V `2f982fb48c`](https://github.com/vlang/v/commit/2f982fb48c6d7a9d81771a6400477a2310908da9).
The 31 example programs for those findings produced matching output with
Clang, native ARM64 and CFabric on macOS ARM64.

## Reference checks on V `2893a7cc8c`

On December 28 we reproduced the following issues on macOS ARM64 with
[V `2893a7cc8c`](https://github.com/vlang/v/commit/2893a7cc8ca02304b3dd1ddbca4b7b94bd242bc3).
This checkout predates the December 27 review. The examples use
`v -gc none -cc clang run main.v` and
`v -gc none -b arm64 run main.v`.

On December 28 we checked the PRs and retested the reflection, empty map
and result tuple examples on
[V `fd6662fa22`](https://github.com/vlang/v/commit/fd6662fa22f7fecfbf554cb71310b6a664daf65c).
All seven findings below have a PR. Five were open and two had merged.

| Finding | Upstream PR | Status at review |
|---|---|---|
| Quoted field attributes | [#38178](https://github.com/vlang/v/pull/38178) | Open |
| Native struct lookup | [#38180](https://github.com/vlang/v/pull/38180) | Open |
| Empty generic option map | [#38179](https://github.com/vlang/v/pull/38179) | Open |
| Generic inequality | [#38153](https://github.com/vlang/v/pull/38153) | Open |
| Specialized map alias equality | [#38159](https://github.com/vlang/v/pull/38159) | Open |
| Option payload in a result tuple | [#35356](https://github.com/vlang/v/pull/35356) | Merged |
| Zero payload printed as nil | [#35836](https://github.com/vlang/v/pull/35836) | Merged |

The three new fixes passed focused tests on their branches. The native
lookup change covers direct struct queries. It leaves method enumeration
and global registry population outside its scope.

### Runtime reflection splits quoted attribute names at a colon

On this revision, V with Clang reports the same field attribute differently
through two APIs. The distinction matters for consumers that compare a
reflected name to a string literal or use `has_arg` to validate a schema.
CFabric reproduces both views for compatibility. The native ARM64 backend
fails before printing either view, as shown in the smaller example below.

```v
import v.reflection

struct Example {
    x int @['key: value']
}

fn main() {
    info := reflection.type_of(Example{}).sym.info as reflection.Struct
    println(info.fields[0].attrs)
    $for field in Example.fields {
        println(field.attributes)
    }
}
```

| API | name | has_arg | arg | kind |
|---|---|---|---|---|
| Runtime `v.reflection` | `key` | true | `value` | `plain` |
| Compile-time `field.attributes` | `key: value` | false | empty | `string` |

### Native ARM64 fails to look up a struct with reflection.type_of

V with Clang and CFabric both print `Example`. V with `-gc none -b arm64`
exits with status 1 and reports `array.get: index out of range (i,a.len):0, 0`.
The failure persists after removing the attributes and field access.

```v
import v.reflection

struct Example { x int }

fn main() {
    println(reflection.type_of(Example{}).name)
}
```

### An empty generic option literal for a map crashes with Clang

The Clang build below exits with status 139 (SIGSEGV). The native ARM64
backend and CFabric print `0` followed by `{}`. The fallback handles an
absent option, so the caller only reads a map reported as present.
This standalone check is outside the language suite counts.

```v
fn initial[T]() ?T {
    return ?T{}
}
fn main() {
    m := initial[map[string]int]() or {
        println('absent')
        return
    }
    println(m.len)
    println(m)
}
```

### A generic equality overload can make both comparisons true

Both reference backends print `true` twice. CFabric prints `true` and
`false`. The two values have the same key, which is the only field the
overload compares. The inequality operator should negate that result.
The [option operator test](https://github.com/vlang/v/blob/2893a7cc8ca02304b3dd1ddbca4b7b94bd242bc3/vlib/v/tests/options/option_operator_overload_test.v)
expects inequality when only the ignored field differs.

```v
struct Pair[T] {
    key string
    value T
}
fn (a Pair[T]) == (b Pair[T]) bool {
    return a.key == b.key
}
fn main() {
    a := Pair[int]{'same', 1}
    b := Pair[int]{'same', 2}
    println(a == b)
    println(a != b)
}
```

### Both backends skip equality on a specialized map alias

The [alias equality test](https://github.com/vlang/v/blob/2893a7cc8ca02304b3dd1ddbca4b7b94bd242bc3/vlib/v/tests/operators/alias_eq_operator_overload_test.v#L137-L159)
defines equality by length but expects two one-entry maps to differ.
With a print inside the overload, Clang and native ARM64 print only
`false` and `true`. Neither invokes the method. CFabric prints `called`,
`true`, `called`, `false`. Upstream should clarify whether this overload
is supported and align the compiler and test with that decision.

```v
type SizedOf[T] = map[string]T

fn (a SizedOf[int]) == (b SizedOf[int]) bool {
    println('called')
    return a.len == b.len
}

fn main() {
    a := SizedOf[int]({'a': 1})
    b := SizedOf[int]({'b': 2})
    println(a == b)
    println(a != b)
}
```

### ARM64 loses the present option in a result tuple

**Fixed on `fd6662fa22`.** Both backends print `1` twice there.
The results below describe the older checkout.

Clang and CFabric print `1` twice. Native ARM64 prints `1` then `0`.
The fallback for an absent option would print `-1`. The native backend
therefore reports a present option with the wrong payload. This reduces
the last case in the [tuple option test](https://github.com/vlang/v/blob/2893a7cc8ca02304b3dd1ddbca4b7b94bd242bc3/vlib/v/tests/options/option_concatexpr_test.v)
without unwrapping any absent value.

```v
fn pair(n int) !(int, ?int) {
    if n < 0 { return error('negative') }
    if n > 0 { return 1, n }
    return 0, none
}
fn main() {
    a, b := pair(1) or { 2, 2 }
    println(a)
    println(b or { -1 })
}
```

### Older test still expects a zero payload to print as nil

Both reference backends printed `&nil` for the [narrowed sum alias
example](#printing-a-narrowed-sum-alias-pointer-mistakes-zero-for-nil)
with both `int | string` and `int | i64 | string`. The
[test on this revision](https://github.com/vlang/v/blob/2893a7cc8ca02304b3dd1ddbca4b7b94bd242bc3/vlib/v/tests/aliases/alias_smartcast_str_test.v)
explicitly expects that output. This checkout predates the fix in
[vlang/v#35836](https://github.com/vlang/v/pull/35836).

## Language suite on V `2893a7cc8c`

### December 28, 2026

CFabric passed **2,560 of 2,598 executed files (98.54%)** on macOS ARM64.
The full run on V `2893a7cc8c` used eight workers and a 180-second timeout.
There were 38 failures, no timeouts and 114 unchanged skips. Including
skips, 2,560 of 2,712 discovered files passed (94.40%).

Comparing `build/v-repair16.jsonl` with `build/v-repair15-complete.jsonl`
by path confirmed all 2,556 previous passes. Four more files now pass.

- `comptime/comptime_module_enum_member_collision/main_test.v` evaluates
  module-level calls and assertions after collecting declarations.
- `comptime/comptime_fn_library_generic_instances_test.v` evaluates a
  generic binary search from the arrays module at compile time.
- `consts/const_fixed_array_containing_references_to_itself_test.v`
  resolves pointers between elements of the same fixed array.
- `same_name_types_str_methods/same_name_types_str_methods_test.v` keeps
  TOML parser updates visible through borrowed maps and exercises TOML
  and JSON2 in the same program.

The local V suite and SQLite checks passed. A separate three-element
array check followed two links in both the native JIT and a linked
executable. The compiler also rejected an out-of-bounds link.

#### Earlier run after pointer and fixed matrix fixes

CFabric passed **2,556 of 2,598 executed files (98.38%)** on macOS ARM64.
There were 42 failures, no timeouts and 114 unchanged skips. Including
skips, 2,556 of 2,712 discovered files passed (94.25%).

The full run on V `2893a7cc8c` used eight workers and a 180-second
timeout. It found two regressions in generic pointer forwarding and
optional pointer narrowing. After correcting both, we reran 1,839 files,
including all changed outcomes, the generics and options directories,
and files containing `mut` or `nil`. The combined report
`build/v-repair15-complete.jsonl` overlays `build/v-repair15b.jsonl` on
`build/v-repair15.jsonl`. A path comparison with `build/v-repair14.jsonl`
confirmed all 2,551 previous passes. The local V suite and SQLite bound
value checks passed on the corrected build.

Five more files pass.

- `inferred_anonymous_array_storage_test.v` reads contiguous fixed matrix
  rows through an element pointer.
- `concurrency/discarded_spawn_result_drop_test.v` drops temporary worker
  results in comparisons and conditional expressions.
- `pointers/translated_fixed_array_first_element_test.c.v` uses compatible
  C string and byte pointer declarations for `strlen`.
- `serialisation/json_serialisation_test.v` decodes pointer fields through
  mutable generic parameters and checks optional pointers against `nil`.
- `unions/union_implementing_interface_test.v` formats active interface
  members and handles unknown tags in inactive members.

#### Earlier run after symbolic enum fixes

CFabric passed **2,551 of 2,598 executed files (98.19%)** on macOS ARM64.
The full run used eight workers and a 180-second timeout. There were
47 failures, no timeouts and 114 unchanged skips. Including skips,
2,551 of 2,712 discovered files passed (94.06%).

Comparing `build/v-repair14.jsonl` with `build/v-repair13.jsonl` by path
confirmed all 2,546 previous passes. Five more files now pass.

- `c_enums/symbolic_c_enums_test.c.v` covers C headers from the entry
  module, enum backing widths and imported compile-time functions.
- `defer/defer_in_comptime_if_expr_and_fn_var_test.v` passes result values
  through a generic block with deferred work.
- `module_test.v` reads private constants from a test file, as permitted
  by V's type checker. Ordinary source files still enforce visibility.
- `multi_return_boxed_container_slot_test.v` forwards a map of interface
  values through a tuple with a different interface type.
- `translated_c_string_fixed_char_array_struct_init_test.v` checks exact
  fits, zero padding and embedded NULs in fixed character arrays.

Two remaining failures now reach later stages. Global fixed-array pointer
inference handles multi-statement unsafe blocks. Indexing a chained alias
still fails at line 255 of `pointers/global_fixed_array_pointer_init_test.v`.
The Sokol headers now compile as Objective-C with ARC, but
`fixed_array_update_c_struct_alias_test.v` still encounters an unsupported
by-value C return type, `C.sg_trace_hooks`.

#### Earlier run after shared map and recursive generic fixes

CFabric passed **2,546 of 2,598 executed files (98.00%)** on macOS ARM64.
The full run used eight workers and a 180-second timeout. There were
52 failures, no timeouts and 114 unchanged skips. Including skips,
2,546 of 2,712 discovered files passed (93.88%).

Comparing `build/v-repair13.jsonl` with `build/v-repair12.jsonl` by path
confirmed all 2,542 previous passes. Four more files now pass.

- `concurrency/break_in_lock_test.v` passes shared parameters to a spawned
  function literal and verifies that breaking out of a loop releases the lock.
- `concurrency/shared_map_autolock_test.v` covers concurrent updates,
  generic shared arguments and conditional select. The test also passed
  five consecutive focused reruns after synchronizing map reads and deletes.
- `fns/fn_test.c.v` accepts consecutive bodyless prototypes.
- `generic_array_alias_main_type/project/generic_array_alias_main_type_test.c.v`
  resolves recursive generic records through dynamic arrays.

The global fixed-array pointer test still fails at line 63. CFabric can
now scan array addresses and match initializers, but type inference fails
for the multi-statement `unsafe` block returning `&global_shared_array`.

#### Earlier run after named variant fixes

CFabric passed **2,542 of 2,598 executed files (97.84%)** on macOS ARM64.
The full run used eight workers and a 180-second timeout. There were
56 failures, no timeouts and 114 unchanged skips. Including skips,
2,542 of 2,712 discovered files passed (93.73%).

Comparing `build/v-repair12.jsonl` with `build/v-repair11-complete.jsonl`
by path confirmed all 2,537 earlier passes. The three named variant tests
now pass, along with the field attribute and heap lifetime tests. There
are no remaining failures in `sumtypes/`. The largest remaining groups
are `comptime/` and `concurrency/`, with four failures each.

#### Earlier run after reflection and floating-point receiver fixes

CFabric passed **2,537 of 2,598 executed files (97.65%)** on macOS ARM64.
All 2,532 earlier passes held. Both reflection tests now pass, along with
the backtrace, floating-point alias method and scoped defer tests. There
were 61 failures, no timeouts and 114 unchanged skips. Including skips,
2,537 of 2,712 discovered files passed (93.55%).

The eight-worker full run with a 180-second timeout recorded 2,536 passes.
Selecting the Clang conditional exposed a regression in the reported size
of empty structs. After fixing it, we repeated 352 files including every
changed outcome, the structs directory and files mentioning `sizeof`,
`clang` or `gcc`. The combined report `build/v-repair11-complete.jsonl`
uses the latest result per path from `build/v-repair11.jsonl` and
`build/v-repair11b.jsonl`.

#### Earlier run after source location and closure fixes

CFabric passed **2,532 of 2,598 executed files (97.46%)** on macOS ARM64.
All 2,526 previous passes held. There were 66 failures, no timeouts and
114 unchanged skips. Including skips, 2,532 of 2,712 files passed (93.36%).

Three new passes cover logical source locations, literal interpolation
and compile-time strings. One covers shared and atomic closure captures.
The WebSocket and Redis tests also passed with the callback ABI changes
in `75bee795e`. Five files still fail in `comptime/`, four in
`concurrency/` and three each in `interfaces/`, `options/` and `sumtypes/`.

The eight-worker full run with a 180-second timeout recorded 2,530 passes
and two regressions. After fixing platform flag precedence, Unicode case
conversion and multibyte trimming, we repeated 114 files including every
changed outcome. Both regressions passed. The combined report
`build/v-repair10-complete.jsonl` uses the latest result per path from
`build/v-repair10.jsonl` and `build/v-repair10c.jsonl`.

#### Earlier run after SQLite relation and compile-time fixes

CFabric passed **2,526 of 2,598 executed files (97.23%)** on macOS ARM64.
The full run used eight workers and a 180-second timeout. It recorded
72 failures, no timeouts and 114 unchanged skips. Including skips,
2,526 of 2,712 discovered files passed (93.14%).

Comparing `build/v-repair9.jsonl` with `build/v-repair8-complete.jsonl`
by path confirmed all 2,515 previous passes. Nine more SQLite ORM files
passed, bringing the top-level `orm_*` group to 23 of 23. The two other
new passes cover composed template paths and compile-time conditionals.
The largest remaining groups are `comptime/` (8), `concurrency/` (5)
and `interfaces/` (4).

The separate `test_v.py --vroot` list names 246 fixtures, of which 34
are absent from this checkout. Running the 212 available fixtures
individually gave 209 exact stdout matches. The three remaining files
(`casts/cast_to_array_test.v`, `enums/enum_bitfield_64bit_test.v` and
`enums/enum_bitfield_test.v`) contain additional `println` calls on this
revision. All three passed their own assertions in the full run.

#### Earlier run after schema and array fixes

CFabric passed **2,515 of 2,598 executed files (96.81%)** on macOS ARM64.
All 2,504 previous passes held. Eleven additional files passed, covering
attribute schemas, generic defaults and reflection, result references,
array updates and sum projections. There were 83 failures, no timeouts
and 114 unchanged skips. Including skips, 2,515 of 2,712 files passed
(92.74%).

The full run used eight workers and a 150-second timeout. It recorded
2,511 passes and four regressions. After fixing enum arguments, compile-time
comparisons and deferred field updates, we repeated 733 files including
every changed status. All four regressions passed. The combined report
`build/v-repair8-complete.jsonl` uses the latest result per path from
`build/v-repair8.jsonl` and `build/v-repair8f.jsonl`.

The largest remaining groups include ten files in `comptime/`, nine
top-level `orm_*` files, five in `concurrency/` and four in `interfaces/`.

#### Earlier run after embedded callback fixes

CFabric passed **2,504 of 2,598 executed files (96.38%)** on macOS ARM64.
All 2,485 previous passes held. Nineteen more files passed, including
cases for escaping array elements, generic specialization, error handling
and interface dispatch. There were 94 failures, no timeouts and 114
unchanged skips. Including skips, 2,504 of 2,712 files passed (92.33%).

The full run used eight workers and a 120-second timeout. It recorded
2,503 passes in `build/v-repair7.jsonl`. After correcting ownership of
interface wrappers over pointers, we repeated 483 files with unchanged
statuses. After fixing dispatch to embedded callbacks, we expanded that
selection to 577 files covering interfaces, pointer casts, spawn and
`C.free`. Only `structs/struct_embed_fn_type_test.v` changed status.
It now passes instead of exiting with SIGBUS. The combined report
`build/v-repair7-complete.jsonl` uses the latest result for each path.

The remaining failures include 12 files in `comptime/`, nine top-level
`orm_*` files, five in `concurrency/` and five in `sumtypes/`. All four
tests linked in the reference checks above remain in the failure count.

#### Earlier run after array and pointer fixes

CFabric passed **2,485 of 2,598 executed files (95.65%)** on macOS ARM64.
All 2,474 previous passes held. Eleven more files passed, including both
cases that previously exited with status 139. There were 113 failures,
no timeouts and 114 unchanged skips. Including skips, 2,485 of 2,712
discovered files passed (91.63%).

A concurrent rebuild interrupted the run after 2,495 files. We used a
separate executable with the full string descriptor fix to run the last
217 files and repeat 124 cases selected by `string`, `voidptr` or
`aligned_allocation` in the path. All repeated statuses agreed.
`build/v-repair6-complete.jsonl` combines the two reports by path.

The largest remaining groups include 14 files in `comptime/`, nine
top-level `orm_*` files, eight in `interfaces/` and seven in `generics/`.

#### Earlier run after indexing the C bridge

CFabric passed **2,474 of 2,598 executed files (95.23%)** on macOS ARM64.
The full run recorded 124 failures, no timeouts and 114
skips. All 2,392 previous passes held and 82 additional files passed.
The skip list was unchanged. Including skips, 2,474 of 2,712 discovered
files passed (91.22%). A second full run after indexing C bridge declarations
produced the same status for every file.

```sh
python3 tests/frontends/v/run_upstream.py --compiler ./cfabric --vroot ../v \
    --jobs 8 --timeout 120 --report build/v-repair5-indexed.jsonl --report-only
```

Two tests exited with status 139 in that run,
`concurrency/sync_channel_push_string_literal_test.v` and
`pointers/aligned_allocation_and_pointer_casts_test.c.v`.
Both now pass after fixes to pointer casts and fixed array storage.

### December 27, 2026

On December 27, 2026, we ran the native language tests from
[V `2893a7cc8c`](https://github.com/vlang/v/commit/2893a7cc8ca02304b3dd1ddbca4b7b94bd242bc3)
on macOS ARM64 with CFabric. The checkout differs from the older suite
below, so the comparison uses the preceding run on the same revision.

```sh
python3 tests/frontends/v/run_upstream.py --compiler ./cfabric --vroot ../v \
    --jobs 8 --timeout 60 --report build/v-repair4.jsonl --report-only
```

| Run | Passed | Failed | Timed out | Skipped |
| --- | ---: | ---: | ---: | ---: |
| Previous results including four permission retries | 2,366 | 230 | 2 | 114 |
| Full run | 2,383 | 215 | 0 | 114 |
| Full run with 28 focused results replaced | 2,392 | 206 | 0 | 114 |

After follow-up SQLite and constant inference fixes, we reran files whose
names start with `orm_`, `sql_statement_`, `comptime_string_`,
`cached_declarations_` or `websocket_const_`. Of these, 17 passed and
11 failed. Nine changed from failing to passing. The combined result is
**2,392 of 2,598 executed files (92.07%)**. The other files were not
rerun after those fixes. All 2,366 previous passes held in the comparison.
The two cache tests that previously timed out passed with access to
the checkout for temporary build outputs.

Remaining failures include compile-time evaluation, generic and interface
methods, nested sum types, concurrency, and SQL relationships and joins.
These results track CFabric compatibility. No new reference compiler
defect was confirmed in this run.

## Language suite on V `b4ad92c93d`

On macOS ARM64, `make test-v-upstream VROOT=/path/to/v V_TEST_JOBS=8 V_TEST_TIMEOUT=60`
discovered 2,819 files in `vlib/v/tests`. CFabric passed **2,440 of 2,703
executed files (90.27%)**. There were 263 failures, no timeouts and 116
skips. The two autofree failures below are included in the 263.
Compared with the previous 2,328 passes, 112 more files passed and no
previously passing file regressed. The same 116 files were skipped.
A CFabric failure alone does not establish an upstream issue.

## ARM64 fails to recognize a map in an empty interface

**Fixed in [vlang/v#36272](https://github.com/vlang/v/pull/36272)**

Native ARM64 prints `-1` because the type check fails. Clang and CFabric
print `2`. Passing `Value(values)` explicitly gives the same discrepancy.
Reading `values.len` before the call gives `2` on all three.

```v
interface Value {}

fn size(v Value) int {
	if v is map[string]int {
		return v.len
	}
	return -1
}

fn main() {
	values := {'one': 1, 'two': 2}
	println(size(values))
}
```

## ARM64 crashes when a capturing closure passes through voidptr

**Fixed in [vlang/v#36274](https://github.com/vlang/v/pull/36274)**

On two runs, `v -gc none -b arm64 run main.v` exited with status 139
without printing a result. Clang and CFabric print `42`. Calling `cb(2)`
directly or passing a named function that returns `40 + n` through
`invoke` gives `42` on all three.

```v
type Callback = fn (int) int

fn invoke(p voidptr) int {
	cb := Callback(p)
	return cb(2)
}

fn main() {
	base := 40
	cb := fn [base] (n int) int {
		return base + n
	}
	println(invoke(cb))
}
```

## ARM64 rejects saved return values in defer

**Fixed in [vlang/v#36273](https://github.com/vlang/v/pull/36273)**

The native backend reports that `$res()` is unsupported at the first
indexed read. Clang and CFabric print `41`, `42` and `83` on separate
lines. A single integer return with `println($res())` in the deferred
block produces the same ARM64 diagnostic. The upstream file
`vlib/v/tests/defer/defer_use_returned_value_test.v` fails at line 9
with `-gc none -b arm64` and passes with `-gc none -cc clang` and CFabric.

```v
fn compute(x int) (int, int) {
	defer {
		println($res(0))
		println($res(1))
	}
	return x, x + 1
}

fn main() {
	a, b := compute(41)
	println(a + b)
}
```

## ARM64 reads the first embedded struct when a call needs the second

**Fixed in [vlang/v#36263](https://github.com/vlang/v/pull/36263)**

On V `b4ad92c93d`, native ARM64 prints `11` twice, taking the value from
`Padding`. Clang and CFabric print `42` twice. Explicitly selecting the
embedded field with `read(&x.Base)` and `by_value(x.Base)` gives `42` on
both V backends. The same issue occurs through another level of embedding.

```v
struct Padding { pad int }
struct Base { n int }
struct Pair {
    Padding
    Base
}

fn read(b &Base) int { return b.n }
fn by_value(b Base) int { return b.n }

fn main() {
    x := &Pair{Padding{11}, Base{42}}
    println(read(x))
    println(by_value(*x))
}
```

The upstream [embedded argument test](https://github.com/vlang/v/blob/b4ad92c93d/vlib/v/tests/structs/embedded_struct_call_arg_upcast_test.v#L75)
fails at line 75 with `./v -gc none -b arm64 vlib/v/tests/structs/embedded_struct_call_arg_upcast_test.v`.
It passes with `-cc clang` and under CFabric.

## A second record alias loses static methods

**Fixed in [vlang/v#36264](https://github.com/vlang/v/pull/36264)**

The upstream [static method test](https://github.com/vlang/v/blob/b4ad92c93d/vlib/v/tests/fns/static_method_as_map_arg_test.v)
checks one alias. On V `b4ad92c93d`, changing `Second.from` below to
`Alias.from` prints `[1, 2]` with both backends. Using `Second.from`
makes both reject the final selector, reporting that `it` does not
return a value.
CFabric prints `[1, 2]` in both cases.

```v
struct Item {
    n int
}
type Alias = Item
type Second = Alias

fn Item.from(n int) Item {
    return Item{n}
}

fn main() {
    println([1, 2].map(Second.from).map(it.n))
}
```

The same lookup fails outside `map`. Replacing the whole print statement
with `println(Second.from(7).n)` makes both V backends report that
`Second` must be initialized. CFabric prints `7`.

## ARM64 drops positional values in generic initializers

**Fixed in [vlang/v#36265](https://github.com/vlang/v/pull/36265)**

On V `b4ad92c93d`, Clang and CFabric print `3`, `3.0` and `[3, 5]`.
Native ARM64 prints `0`, `0.0` and `[0, 0]`. The nonzero initializers
distinguish this case from `T{}`, which requests the default value.

```v
fn scalar[T]() T {
    return T{3}
}

fn pair[T]() T {
    return T{3, 5}
}

fn main() {
    println(scalar[int]())
    println(scalar[f64]())
    println(pair[[2]int]())
}
```

With `pair[[]int]()` both V backends print `[]`. CFabric keeps the two
elements and prints `[3, 5]`. The upstream
[generic array initializer test](https://github.com/vlang/v/blob/b4ad92c93d/vlib/v/tests/generics/generics_array_init_test.v)
compares `T{123}` with `T{u8(123)}` for `T = []u8`. That comparison also
passes when both arrays are empty.

## Autofree counts change with the number of compiler jobs

**Fixed in [vlang/v#36413](https://github.com/vlang/v/pull/36413)**

The merged fix adapts [vlang/v#35873](https://github.com/vlang/v/pull/35873),
which closed without merging.

The upstream [pop loop test](https://github.com/vlang/v/blob/b4ad92c93d/vlib/v/tests/autofree_pop_in_loop_test.v)
compiles the same program twice. Between `BEGIN pop` and `END pop`,
`VJOBS=1` gives 54 allocations and 54 frees. With `VJOBS=4`, the trace
has 54 allocations and 45 frees. The inner program prints `ok` in both
runs. The outer test fails at line 98 when it checks the counts.

## Autofree counts disagree for a returned array alias

**Fixed in [vlang/v#36268](https://github.com/vlang/v/pull/36268)**

The [returned columns test](https://github.com/vlang/v/blob/b4ad92c93d/vlib/v/tests/autofree_returned_columns_fresh_test.v)
fails at line 174. In the `alias` region, `alias_columns()` reserves
space for two columns in a `Cols` array, appends them and returns it.
The caller reads its length. The trace shows five allocations and three
frees with either one or four compiler jobs. The imbalance also reproduces
with just the column types, `names`, `alias()` and `alias_columns()`
and a main function that calls `assert alias() == 2` between the markers.

Both autofree tests failed under CFabric and directly under V `b4ad92c93d`.
Run them from the V checkout to check the reference compiler directly.

```sh
./v -gc none -cc clang vlib/v/tests/autofree_pop_in_loop_test.v
./v -gc none -cc clang vlib/v/tests/autofree_returned_columns_fresh_test.v
```

The tests launch the V compiler via `@VEXE` with `-autofree -gc none`
and allocation tracing. The counts above describe the marked regions
only. They do not establish which allocations survive program exit.

## Clang sign-extends high octal rune escapes

**Fixed in [vlang/v#36267](https://github.com/vlang/v/pull/36267)**

CFabric and native ARM64 print `128`, `255`, `255`. V with Clang prints
`-128`, `-1`, `255`. The generated C emits the octal literals as
`'\200'` and `'\377'`, which Clang treats as negative on this target.
It emits the equivalent hexadecimal escape as the integer `255`.
The same discrepancy occurs when the octal rune is a module constant.

```v
fn main() {
    println(int(`\200`))
    println(int(`\377`))
    println(int(`\xff`))
}
```

## Returning a converted interface pointer loses its fields

**Fixed in [vlang/v#35835](https://github.com/vlang/v/pull/35835)**

CFabric prints `one` and `second`. On macOS ARM64, both
`v -gc none -cc clang run main.v` and `v -gc none -b arm64 run main.v`
print two empty lines. In the generated C, `view` copies the converted
interface with `memdup`, then copies the pointer variable itself as if it
were another `HasText` value.

```v
interface Context {}

struct BoxedText {
    text string
}

interface HasText {
    text string
}

fn view(item Context) &HasText {
    return item as &HasText
}

fn main() {
    first := view(Context(&BoxedText{'one'}))
    second := view(Context(&BoxedText{'second'}))
    println(first.text)
    println(second.text)
}
```

## Printing a narrowed sum alias pointer mistakes zero for nil

**Fixed in [vlang/v#35836](https://github.com/vlang/v/pull/35836)**

On macOS ARM64, both `v -gc none -cc clang run main.v` and
`v -gc none -b arm64 run main.v` print `&nil`. The pointer refers to a
sum containing the integer zero. CFabric prints the narrowed value `0`.
The upstream [alias smart cast test](https://github.com/vlang/v/blob/2f982fb48c/vlib/v/tests/aliases/alias_smartcast_str_test.v)
explicitly preserves the incorrect output in its last assertion.

```v
type Value = int | string
type AliasValue = Value

fn main() {
    a := unsafe { &AliasValue(Value(int(0))) }
    if a is int {
        println(a)
    }
}
```

On V `b4ad92c93d`, changing `int(0)` to `int(256)` makes **both backends
exit with signal 11**. CFabric prints `256`. With zero, interpolation
(`println('value = ${a}')`) also prints `value = &nil` in V. Calling
`println(a.str())` explicitly prints the expected `0` on both backends.

## A computed u128 range bound loses its high word

**Fixed in [vlang/v#35837](https://github.com/vlang/v/pull/35837)**

The three values in this half-open range straddle 2^64. CFabric prints
`3`. On macOS ARM64, `v -gc none -cc clang run main.v` prints `0`.
The generated C stores the upper bound in an `i64` temporary and widens
it back to `u128` for the comparison. With `-b arm64` the compiler panics
in `ssa.Builder.wide_integer_from_scalar`.

```v
fn main() {
    start := (u128(1) << 64) - 1
    mut count := 0
    for _ in start .. start + 3 {
        count++
    }
    println(count)
}
```

On V `b4ad92c93d`, replacing `u128` with `i128` gives the same failures.
Binding `end := start + 3` before the loop and iterating over
`start .. end` prints `3` on both V backends for the unsigned case.

## ARM64 loses the sum type tag when printing a mutable loop binding

**Fixed in [vlang/v#35838](https://github.com/vlang/v/pull/35838)**

The [mutable iteration case](https://github.com/vlang/v/blob/aa13c8111c/vlib/v/tests/aliases/alias_smartcast_str_test.v)
expects `AliasValue(Value(5))`. With `-gc none`, Clang prints that value and
native ARM64 prints `AliasValue(unknown sum type value)`. Both outputs are
unchanged by [vlang/v#35836](https://github.com/vlang/v/pull/35836), which
addresses the direct pointer case. CFabric matches Clang for the loop binding.

```v
type Value = int | i64 | string
type AliasValue = Value
fn main() {
	mut values := [unsafe { &AliasValue(Value(int(5))) }]
	for mut item in values {
		if mut item is int {
			println(item)
		}
	}
}
```

## Compound assignment to a mutable sum parameter updates the wrong value

**Fixed in [vlang/v#36266](https://github.com/vlang/v/pull/36266)**

On macOS ARM64, CFabric prints `true`. With V `aa13c8111c`,
`v -gc none -cc clang run main.v` generates `*value += (CounterValue){...}`.
Clang rejects the addition of two structs. With `v -gc none -b arm64 run main.v`,
the program prints `false`. The update should add two to the integer payload
and preserve the sum tag.

```v
type CounterValue = int | string

fn increment(mut value CounterValue) {
	if mut value is int {
		value += 2
	}
}

fn main() {
	mut value := CounterValue(3)
	increment(mut value)
	println(value == CounterValue(5))
}
```

V `b4ad92c93d` also mishandles postfix increment. Replace `value += 2`
with `value++` and compare against `CounterValue(4)`. Clang rejects
incrementing a `CounterValue` struct and ARM64 prints `false`. CFabric
prints `true`. For the original example, spelling the update as
`value = value + 2` prints `true` on both V backends.

## A concrete field loop loses its binding in a mutable option argument

**Fixed in [vlang/v#35641](https://github.com/vlang/v/pull/35641)**

On macOS ARM64, V `324d49a5c9` rejects the call to `bump` with both
`v -gc none -cc clang run main.v` and `v -gc none -b arm64 run main.v`.
The checker says `field` is an unknown `$for` variable even though the
call is inside the loop over `Row.fields`. CFabric prints `Option(7)`.

```v
struct Row {
mut:
    n ?int
}

fn bump[T](mut x T) {
    $if T is int {
        x += 2
    }
}

fn update() {
    mut row := Row{n: 5}
    $for field in Row.fields {
        $if field.typ is $option {
            bump(mut row.$(field.name)?)
        }
    }
    println(row.n)
}

fn main() { update() }
```

Changing the declaration to `fn update[T]()`, using `T{n: 5}` and
`T.fields`, and calling `update[Row]()` makes both V backends print
`Option(7)` as well.

## ARM64 drops writes through a captured reflected field

**Fixed in [vlang/v#35643](https://github.com/vlang/v/pull/35643)**

The write fix restores both increments. [vlang/v#35659](https://github.com/vlang/v/pull/35659)
removes the `FieldData` diagnostics on both backends.

On macOS ARM64, V `324d49a5c9` built with `-compile-backend arm64`
prints `1` and `2` with `v -gc none -b arm64 run main.v`. It reports
`build_stmt: unsupported node kind: struct_init` twice and exits
successfully. Both increments are missing.

```v
struct Row {
mut:
    a int
    b int
}

fn main() {
    row := &Row{1, 2}
    $for field in Row.fields {
        inc := fn [row, field] () {
            (*row).$(field.name) += 1
        }
        inc()
    }
    println(row.a)
    println(row.b)
}
```

Both CFabric and `v -gc none -cc clang run main.v` print `2` and `3`.
The C backend also emits two unsupported `struct_init` diagnostics for
`FieldData`. Changing the selector to `row.$(field.name)` restores the
increments on ARM64, though the diagnostics remain.

## Compile-time comparisons and reflection on V `324d49a5c9`

I built V 0.5.3 from this revision on macOS ARM64, including its ARM64
backend with `-compile-backend arm64`. Both backends give the same result
for each example below. Run each as `main.v` with these commands.

```sh
v -gc none -cc clang run main.v
v -gc none -b arm64 run main.v
cfabric main.v
```

### A compile-time comparison rejects equality at the lower bound

**Fixed in [vlang/v#35637](https://github.com/vlang/v/pull/35637)**

V prints `true`, `no`, and `equal`. The middle line disagrees with both
the ordinary comparison and the compile-time equality check. CFabric
prints `true`, `yes`, and `equal`.

```v
fn main() {
	x := 42
	println(x >= 42)
	$if x >= 42 {
		println('yes')
	} $else {
		println('no')
	}
	$if x == 42 {
		println('equal')
	}
}
```

### A nested field loses its type in a generic condition

**Fixed in [vlang/v#35638](https://github.com/vlang/v/pull/35638)**

V prints `int` and then `other` for the same field. CFabric prints
`int` twice. This extends the direct field checks in
`vlib/v/tests/var_type_is_checking_test.v` by one selector.

```v
struct Item {
	code int
}

struct Row {
	item Item
}

fn inspect[T](row T) {
	println(typeof(row.item.code).name)
	$if row.item.code is int {
		println('int')
	} $else {
		println('other')
	}
}

fn main() {
	inspect(Row{})
}
```

### Iterating over a reflected sum field fails for a concrete struct

**Fixed in [vlang/v#35640](https://github.com/vlang/v/pull/35640)**

V `324d49a5c9` rejected `field.typ.variants` with
`field is not Sum type to use with .variants` even inside the sum type guard.
The original example used `variant.name`, which V rejects because
`VariantData` has no `name` member. The corrected example uses
`typeof(variant.typ).name`, as in `vlib/v/tests/comptime/concrete_field_variants_test.v`.
Both V backends and CFabric print `int`, `string`, and `2`.

```v
type Choice = int | string

struct Example {
	choice Choice
}

fn main() {
	mut n := 0
	$for field in Example.fields {
		$if field.typ is $sumtype {
			$for variant in field.typ.variants {
				println(typeof(variant.typ).name)
				n++
			}
		}
	}
	println(n)
}
```

## Mutable options, error payloads and numeric aliases on V `ddfe518035`

I built V 0.5.3 from the same checkout as the tests on macOS ARM64.
Save each example as `main.v` and run it with each compiler.

```sh
v -gc none -cc clang run main.v
v -gc none -b arm64 run main.v
cfabric main.v
```

### ARM64 crashes when appending through a mutable option guard

**Fixed in [vlang/v#35647](https://github.com/vlang/v/pull/35647)**

Clang and CFabric print `[1, 2, 4]`. With `v -gc none -b arm64 -o probe main.v`,
compilation succeeds, but running `./probe` exits with status 139 before
printing anything. This reduces the first case in
`vlib/v/tests/options/option_mut_param_guard_binding_test.v`.

```v
fn push(mut a ?[]int) {
	if mut xs := a {
		xs << 4
	}
}

fn main() {
	mut opt := ?[]int([1, 2])
	push(mut opt)
	println(opt or { []int{} })
}
```

### ARM64 treats a stored IError payload as a failure

**Fixed in [vlang/v#35642](https://github.com/vlang/v/pull/35642)**

Clang and CFabric print `success stored`. ARM64 prints `error stored`.
Returning `error('stored')` directly instead of binding it to `x` makes
all three take the failure branch.

```v
fn payload() !IError {
	x := error('stored')
	return x
}

fn main() {
	if v := payload() {
		println('success ${v.msg()}')
	} else {
		println('error ${err.msg()}')
	}
}
```

The same difference occurs in
`vlib/v/tests/options/result_error_shadow_multi_assign_test.v`. In this
reduction the local `err` shadows the fallback binding. Clang and CFabric
print `success: payload`, while ARM64 prints `failure: payload`. The
message shows that ARM64 selected the local value but returned it through
the failure branch.

```v
fn fail() !IError {
	return error('outer')
}

fn recover_error() !IError {
	fail() or {
		return unsafe {
			_, err := 1, error('payload')
			err
		}
	}
	return error('unreachable')
}

fn main() {
	e := recover_error() or {
		println('failure: ${err.msg()}')
		return
	}
	println('success: ${e.msg()}')
}
```

### ARM64 loses the methods and type tag of an integer alias in an IError array

**Fixed in [vlang/v#35650](https://github.com/vlang/v/pull/35650)**

Clang and CFabric print `code 7`, `7`, `true` for each of the first two
entries and `code 9`, `9`, `true` for the third. ARM64 prints an empty
line, `0` and `false` for every entry. This covers both a value and its
address, as in `vlib/v/tests/interfaces/ierror_nonstruct_implementer_test.v`.

```v
type Code = int

fn (x Code) msg() string { return 'code ${int(x)}' }
fn (x Code) code() int { return int(x) }

fn main() {
	x := Code(7)
	values := [IError(x), IError(&x), IError(Code(9))]
	for e in values {
		println(e.msg())
		println(e.code())
		println(e is Code)
	}
}
```

### typeof loses the return type of an overloaded numeric operator

**Fixed in [vlang/v#35639](https://github.com/vlang/v/pull/35639)**

Both V backends print `Counter`, `int` and `2003`. The assigned value has
the operator's declared return type, but applying `typeof` directly to
the same expression gives the underlying integer type. Reversing the
operands gives the same type discrepancy and the value `3002`. CFabric
reports `Counter` in both forms.

`vlib/v/tests/aliases/alias_operator_literal_operand_test.v` compares the
two expression types to each other. Both can therefore lose the alias
without failing that assertion.

```v
type Counter = int

fn (a Counter) * (b Counter) Counter {
	return Counter(int(a) * 1000 + int(b))
}

fn main() {
	c := Counter(3)
	product := 2 * c
	println(typeof(product).name)
	println(typeof(2 * c).name)
	println(int(product))
}
```

## Slice bounds failures bypass result propagation on V `ddfe518035`

**Fixed in [vlang/v#35649](https://github.com/vlang/v/pull/35649)**

Reproduced on macOS ARM64 with V 0.5.3 built from the same checkout as
`vlib/v/tests/fixed_array_slice_propagation_test.v`. That test covers valid
bounds. This example exercises the error path.

```v
fn head(n int) ![]int {
    a := [1, 2]!
    return a[..n]!
}

fn main() {
    println(head(3) or {
        println('caught')
        return
    })
}
```

With `v -gc none -cc clang run main.v`, V accepts the program and panics in
`array.slice` with `slice bounds out of range (3 >= 2)`. The native ARM64
backend also reports the bounds failure without entering the caller’s
`or` block. CFabric prints `caught`, as expected when `!` propagates the
failure. Changing the array to `[1, 2]` reproduces the panic with Clang,
even with `return a[..n] or { return error('slice') }`. As a control,
changing the return type to `!int` and the expression to `a[n]!` prints
`caught` with both V’s C backend and CFabric.

## Resolved findings on V `cab2e7f328`

These standalone programs reproduced differences on macOS ARM64 with V
0.5.3 built from the same checkout as the language tests. Save each as
`main.v` and run the following commands from its directory.

```sh
v -gc none -cc clang run main.v
v -gc none -b arm64 run main.v
cfabric main.v
```

The test paths below are relative to `vlib/v/tests`. Each example was
checked with both V backends and CFabric. Variable results are examples
from individual runs.

### ARM64 loses an indexed write when the right-hand side grows the array

**Fixed in [vlang/v#35645](https://github.com/vlang/v/pull/35645)**

Clang and CFabric print `10001` and `42`. ARM64 prints `10001` and `1`.
The call to `grow` reallocates the array before the assignment stores its
result. Replacing `(*base(mut a))[0]` with `a[0]` makes ARM64 print `42`
as well.

Upstream test `array_scalar_store_test.v`.

```v
fn grow(mut a []i64) i64 {
	for i in 0 .. 10000 {
		a << i64(i)
	}
	return 42
}

fn base(mut a []i64) &[]i64 {
	return &a
}

fn main() {
	mut a := []i64{cap: 1}
	a << 1
	unsafe { (*base(mut a))[0] = grow(mut a) }
	println(a.len)
	println(a[0])
}
```

### ARM64 loses the closed-channel error in a receive fallback

**Fixed in [vlang/v#35372](https://github.com/vlang/v/pull/35372)**

Clang and CFabric print `channel closed`, `false` and `99`. ARM64 prints an
empty line, `true` and `99`. A channel receive binds `err` in the fallback
even though an ordinary option does not.

```v
fn main() {
	ch := chan int{}
	ch.close()
	n := <-ch or {
		println(err.msg())
		println(err is none)
		99
	}
	println(n)
}
```

### ARM64 tries to join empty thread handles in an array

**Fixed in [vlang/v#35368](https://github.com/vlang/v/pull/35368)**

Clang and CFabric print `[0, 0, 7]`. ARM64 exits with
`native thread operation failed`. The two handles created by `len: 2`
have no workers. The result should preserve their positions.

Upstream test `builtin_arrays/array_of_threads_wait_test.v`.

```v
fn worker() int {
	return 7
}
fn main() {
	mut workers := []thread int{len: 2}
	workers << go worker()
	println(workers.wait())
}
```

### A generic method return loses a string alias during interpolation

**Fixed in [vlang/v#35648](https://github.com/vlang/v/pull/35648)**

Both V backends print `string`, `label:test`, `test`. The direct `str()`
call uses the custom method but interpolation ignores it. CFabric prints
`DisplayLabel`, `label:test`, `label:test`. Replacing the first two lines
of `main` with `value := DisplayLabel('test')` gives the CFabric output
on both V backends as well. Both backends still reproduce the discrepancy
on V `4c65f5923f`.

Related upstream test `generics/generic_receiver_param_named_like_main_alias_test.v`
returns a named alias directly. This example returns the type parameter.

```v
type DisplayLabel = string

fn (text DisplayLabel) str() string {
	return 'label:' + string(text)
}

struct ShadowBox[D] {
	item D
}

fn (box ShadowBox[D]) get() D {
	return box.item
}

fn main() {
	box := ShadowBox[DisplayLabel]{DisplayLabel('test')}
	value := box.get()
	println(typeof(value).name)
	println(value.str())
	println('${value}')
}
```

### Comparing a nil struct pointer with a value crashes both backends

**Fixed in [vlang/v#35357](https://github.com/vlang/v/pull/35357)**

Both V backends print `true` twice, then exit with status 139 on
`absent == value`. CFabric treats a nil pointer as unequal to any struct
value and prints `true`, `true`, `false`, `true`.

Related upstream test `struct_pointer_eq_operand_order_test.v` covers
non-nil operands in both orders.

```v
struct Point {
	x int
}
fn main() {
	p := &Point{1}
	value := Point{1}
	absent := unsafe { &Point(nil) }
	println(p == value)
	println(value == p)
	println(absent == value)
	println(value != absent)
}
```

### ARM64 crashes when calling a bound mutable method

**Fixed in [vlang/v#35364](https://github.com/vlang/v/pull/35364)**

This fix includes the native method binding changes from
[vlang/v#35344](https://github.com/vlang/v/pull/35344).

Clang and CFabric print `7`. The ARM64 executable exits with status 138
before printing the updated value. Compiling with `-o` and running the
executable separately gives the same result as `run`.

Related upstream test `generics/generic_program_inplace_annotations_test.v`.

```v
struct Counter {
mut:
	n int
}
fn (mut c Counter) bump(by int) { c.n += by }
fn main() {
	mut c := &Counter{2}
	bump := c.bump
	bump(5)
	println(c.n)
}
```

### A generic method value on a pointer receiver fails on both backends

**Fixed in [vlang/v#35363](https://github.com/vlang/v/pull/35363)**

The ARM64 case also requires the method binding fix in
[vlang/v#35364](https://github.com/vlang/v/pull/35364).

CFabric prints `[3, 3]`. V generates the C expression `box->items[v_int]`,
which Clang rejects because `Box` has no field named `items` and `v_int`
is undeclared. The ARM64 executable exits with status 139. Changing
`&Box{2}` to `Box{2}` makes the Clang build print `[3, 3]`.

Related upstream test `generics/generic_method_value_type_args_test.v`.

```v
struct Box {
	n int
}

fn (b Box) items[T](item T) []T {
	return []T{len: b.n, init: item}
}

fn main() {
	box := &Box{2}
	items := box.items[int]
	println(items(3))
}
```

### Subtracting two references with an overloaded operator

**Fixed in [vlang/v#35360](https://github.com/vlang/v/pull/35360)**

Both V backends reject the following program at `.value` with
`` `int` has no property `value` ``. V treats the difference between two
references as an integer. CFabric selects the overloaded subtraction
method and prints `5`.
The upstream `structs/operator_overloading_with_reference_operands_test.v`
covers addition on references, where the compilers agree.

```v
struct Distance {
	value int
}

fn (a &Distance) - (b &Distance) Distance {
	return Distance{a.value - b.value}
}

fn main() {
	a := &Distance{9}
	b := &Distance{4}
	println((a - b).value)
}
```

### ARM64 panics while compiling a channel print

**Fixed in [vlang/v#35312](https://github.com/vlang/v/pull/35312)**

The ARM64 compiler exits with status 1 during SSA generation. It reports
``unknown function `v_chan_str``. Clang and CFabric both print the channel
with capacity 2 and `closed: true`.

Upstream test `concurrency/channels_test.v`.

```v
fn main() {
	c := chan string{cap: 2}
	c.close()
	println(c)
}
```

### ARM64 loses a mutation through an embedded interface receiver

**Fixed in [vlang/v#35311](https://github.com/vlang/v/pull/35311)**

The interface method increments the second embedded field. Clang and
CFabric print `7` and `1`. ARM64 prints `7` and `0`, leaving the original
counter unchanged.

Related upstream test `interfaces/interface_struct_embedding_mut_order_regression_test.v`
checks a read from the second embedded field. This example also checks
that a write reaches the original object.

```v
struct Padding {
	x i64
}

struct Counter {
mut:
	value int
}

struct Holder {
	Padding
	Counter
}

fn (mut c Counter) increment() {
	c.value++
}

interface Incrementer {
mut:
	increment()
}

fn main() {
	mut holder := Holder{ x: 7 }
	mut counter := Incrementer(&holder)
	counter.increment()
	println(holder.x)
	println(holder.value)
}
```

### C backend compares matching nested arrays as unequal after map

**Fixed in [vlang/v#35355](https://github.com/vlang/v/pull/35355)**

The Clang build prints `false`. ARM64 and CFabric print `true`. The mapped
rows contain `[4, 5]`, `[5, 6]` and `[6, 7]`. Storing the mapped rows in
a local before comparing gives the same discrepancy. The upstream
`builtin_arrays/array_lambda_local_scope_test.v` checks the string form
of nested maps, which succeeds.

```v
fn main() {
	data := [1, 2, 3]
	println(data.map(|x| [3, 4].map(|y| x + y)) == [[4, 5], [5, 6], [6, 7]])
}
```

### ARM64 compares a copied fixed array element unequal

**Fixed in [vlang/v#35358](https://github.com/vlang/v/pull/35358)**

ARM64 prints `false` after copying the second row to the first. Clang
and CFabric print `true`.

Upstream test `builtin_arrays/array_with_fixed_array_test.v`.

```v
fn main() {
	mut rows := [][2]int{len: 2}
	rows[1] = [1, 2]!
	rows[0] = rows[1]
	println(rows[0] == [1, 2]!)
}
```

### ARM64 interpolates incorrect bytes for an optional fixed array

**Fixed in [vlang/v#35361](https://github.com/vlang/v/pull/35361)**

Clang and CFabric print `Option([1, 2, 3])`. ARM64 printed
`Option([56, 232, 19])` and `Option([56, 104, 20])` on separate runs.

Upstream test `builtin_arrays/array_of_option_fixed_array_test.v`.

```v
fn main() {
	mut items := []?[3]u8{}
	items << [u8(1), 2, 3]!
	println('${items[0]}')
}
```

### ARM64 reads an incorrect field in a nested fixed array

**Fixed in [vlang/v#35365](https://github.com/vlang/v/pull/35365)**

Clang and CFabric print the field default `10`. ARM64 printed
`105553175380752` and `105553182819088` on separate runs.

Upstream test `builtin_arrays/multiple_fixed_array_var_init_test.v`.

```v
struct Cell {
	value int = 10
}

fn main() {
	cells := [2][2]Cell{}
	println(cells[0][0].value)
}
```

### ARM64 compares an enum reference incorrectly with a shorthand member

**Fixed in [vlang/v#35352](https://github.com/vlang/v/pull/35352)**

ARM64 prints `false` twice. Clang and CFabric print `true` twice. Both
operand orders compare the referenced value with the same enum member.

Upstream test `builtin_maps/map_reference_enum_comparison_test.v`.

```v
enum Status {
	off
	on
}

fn main() {
	value := Status.on
	p := &value
	println(p == .on)
	println(.on == p)
}
```

### ARM64 loses a postfix increment on a map value field

**Fixed in [vlang/v#35353](https://github.com/vlang/v/pull/35353)**

ARM64 prints `0`. Clang and CFabric print `1`. The key exists before
the increment.

Upstream test `builtin_maps/map_value_field_postfix_test.v`.

```v
struct Counter {
mut:
	value int
}

fn main() {
	mut counters := {'a': Counter{}}
	counters['a'].value++
	println(counters['a'].value)
}
```

### ARM64 fails the successful branch of an f32 option comparison

**Fixed in [vlang/v#35354](https://github.com/vlang/v/pull/35354)**

ARM64 prints `true` then `false`. Clang and CFabric print `true` twice.
The integer fallback works for `none`. The comparison fails when the
function returns `1.5`.

Upstream test `options/or_block_negative_int_literal_float_test.v`.

```v
fn maybe(ok bool) ?f32 {
	if ok { return 1.5 }
	return none
}

fn main() {
	println((maybe(false) or { -1 }) == f32(-1))
	println((maybe(true) or { -1 }) == f32(1.5))
}
```

### ARM64 misreads an optional field after tuple assignment

**Fixed in [vlang/v#35356](https://github.com/vlang/v/pull/35356)**

Clang and CFabric print `456`. ARM64 printed `6168602464` in one run.
The first tuple element already has type `?int`.

Upstream test `options/option_multi_ret_test.v`.

```v
struct Pair {
mut:
	a ?int
	b ?string
}

fn parts() (?int, string) { return 456, 'foo' }

fn main() {
	mut p := Pair{}
	p.a, p.b = parts()
	println(p.a or { -1 })
}
```

### ARM64 crashes when invoking a returned closure with a result

**Fixed in [vlang/v#35359](https://github.com/vlang/v/pull/35359)**

The ARM64 program exits with status 139 before printing anything.
Clang and CFabric print `VLang`. The returned function captures a string
and returns `!string`.

Upstream test `fns/call_on_anon_test.v`.

```v
fn greet(s string) fn (string) !string {
	return fn [s] (name string) !string { return s + name }
}

fn main() {
	println(greet('V')('Lang')!)
}
```

### ARM64 calls to user functions named like file lock helpers return zero

**Fixed in [vlang/v#35362](https://github.com/vlang/v/pull/35362)**

ARM64 prints `0`. Clang and CFabric print `7`. Both functions are
defined in the program, which imports no modules.

Upstream test `fns/fn_named_like_runtime_helper_test.v`.

```v
fn v_filelock_lock() int { return 3 }

fn v_filelock_unlock() int { return 4 }

fn main() {
	println(v_filelock_lock() + v_filelock_unlock())
}
```

## Signed fallback expressions on V `cab2e7f328`

Both V backends print `empty`, `-1` and `3`. CFabric used to parse the
negative fallback as subtraction from the preceding void call. It now
starts a new expression at the same indentation and continues subtraction
on a more deeply indented line.

Upstream test `options/or_expr_with_multi_stmts_test.v`.

```v
fn main() {
	x := ?int(none)
	n := x or {
		println('empty')
		-1
	}
	total := 4
		- 1
	println(n)
	println(total)
}
```

## Spawning callbacks on V `cab2e7f328`

Both V backends print `42`, `43` and `44`. CFabric previously rejected
the local callback, inline closure and generic function as spawn targets.
It now accepts all three and returns the same results.

```v
fn twice[T](x T) T {
	return x + x
}
fn main() {
	base := 40
	add := fn [base] (n int) int {
		return base + n
	}
	a := spawn add(2)
	b := spawn fn [base] () int {
		return base + 3
	}()
	c := spawn twice[int](22)
	println(a.wait())
	println(b.wait())
	println(c.wait())
}
```

## Floating-point closure captures on V `cab2e7f328`

The C and ARM64 backends both print `1.25`. CFabric previously crashed
with an illegal instruction on ARM64 because it stored the capture's
address in a floating-point slot. It now stores the address in a pointer
slot and loads the captured value as `f64`.

```v
fn main() {
	base := 2.5
	half := fn [base] () f64 {
		return base / 2
	}
	println(half())
}
```

## Optional pointers on V `cab2e7f328`

Both V backends distinguish an absent `?&Tag` from a present pointer
whose address is zero. Comparing with `unsafe { nil }` tests absence.
CFabric previously rejected the zero initializer and ignored the pointer
depth in `$if T.indirections != 0`. It now matches both backends.

```v
struct Tag {
	child ?&Tag
}
fn main() {
	t := Tag{child: 0}
	println(t.child == none)
	println(t.child == unsafe { nil })
}
```

All three print `false` twice. With `Tag{}` both comparisons are true.
Related tests are `options/option_ptr_zero_test.v` and
`options/option_generic_method_ret_ptr_none_assert_test.v`.

## CFabric array compatibility on macOS ARM64

### Appending a struct shares nested array storage

Both V backends at `cab2e7f328` and CFabric print `2`. Appending the
struct copies its array header but keeps the shared backing storage.

Related test `arrays/array_append_last_use_nested_test.v`.

```v
struct Node {
mut:
	n int
	children []Node
}

fn main() {
	mut value := Node{children: [Node{n: 1}]}
	mut out := []Node{}
	out << value
	value.children[0].n = 2
	println(out[0].children[0].n)
}
```

### Appending through a rebound field

The right side of `outer.child.cmd_buf << replace_child(mut outer, second).bytes()`
can replace `outer.child`. Both V backends append to the new child in
`builtin_arrays/array_append_string_bytes_test.v`. CFabric previously
appended to the original child and now matches V on that test.

### Dropping elements advances the offset by the byte count

On macOS ARM64, both V backends and CFabric print `8`, `8`, `16`.
The default `int` is eight bytes, so dropping two elements advances the
array offset by sixteen bytes. An explicit `i32` element occupies four bytes.

```v
fn main() {
	mut a := [11, 22, 33, 44]
	a.drop(2)
	println(sizeof(int))
	println(a.element_size)
	println(a.offset)
}
```

## Historical reports

The entries below preserve prior reproductions and links to upstream
changes. Their output describes the cited revisions.

## The ARM64 backend rejects immediately invoked closure chains

**Fixed in https://github.com/vlang/v/pull/34548**

Reference V `7db554fe71` on macOS ARM64 panics during compilation with
`v -gc none -b arm64 run main.v`. The SSA builder reports an unnamed unknown
function in `main`. The Clang backend and CFabric print `5`.

```v
fn main() {
	println(fn (a int) fn (int) int {
		return fn [a] (b int) int { return a - b }
	}(9)(4))
}
```

## The ARM64 backend misses a write through an array data cast

**Fixed in https://github.com/vlang/v/pull/34549**

Reference V `7db554fe71` on macOS ARM64 prints `0` with
`v -gc none -b arm64 run main.v`. The Clang backend and CFabric print `42`.
The cast takes a pointer to the array's byte storage, so assigning through
it is visible through the original array.

```v
fn main() {
	mut bytes := []u8{len: 2}
	address := unsafe { &u8(&bytes) }
	unsafe { address[0] = 42 }
	println(bytes[0])
}
```

## The C backend loses the first optional value in an optional tuple

**Fixed in https://github.com/vlang/v/pull/34550**

Reference V `7db554fe71` on macOS ARM64 prints `0` and `true` with
`v -gc none -cc clang run main.v`. The ARM64 backend and CFabric print
`1` and `true`.

```v
fn values() ?(?int, ?int) {
	return ?int(1), none
}

fn main() {
	a, b := values() or { panic('missing tuple') }
	println(a or { -1 })
	println(b == none)
}
```

## The ARM64 backend compares an untyped float sum at `f64` precision

**Fixed in https://github.com/vlang/v/pull/34551**

Reference V `7db554fe71` on macOS ARM64 prints three `false` values with
`v -gc none -b arm64 run main.v`. The Clang backend and CFabric print three
`true` values. In these comparisons, V converts the untyped sum to `f32`
after evaluating its terms. The ARM64 result also fails the upstream
`f32_untyped_float_constant_operand_test.v` assertion on line 27.

```v
const named = 1.2 + 0.1

@[noinline]
fn narrow() f32 {
	return f32(1.3)
}

fn main() {
	value := narrow()
	println(value == named)
	println(1.2 + 0.1 == value)
	println(value == (1.2 + 0.1))
}
```

## The ARM64 backend compares mutable array parameters by address

**Fixed in https://github.com/vlang/v/pull/34552**

Reference V `7db554fe71` on macOS ARM64 prints `false`, `false`, `false`
with `v -gc none -b arm64 run main.v`. The Clang backend and CFabric print
`true`, `true`, `false`. The two empty arrays and the two arrays containing
`1, 2` compare equal by content. The ARM64 result also fails the upstream
`builtin_arrays/array_equality_test.v` assertion on line 154.

```v
@[noinline]
fn same(mut a []u8, mut b []u8) bool {
	return a == b
}

fn main() {
	mut empty_a := []u8{}
	mut empty_b := []u8{}
	mut data_a := [u8(1), 2]
	mut data_b := [u8(1), 2]
	mut other := [u8(8)]
	println(same(mut empty_a, mut empty_b))
	println(same(mut data_a, mut data_b))
	println(same(mut data_a, mut other))
}
```

## Struct updates in constant initializers

**Fixed in https://github.com/vlang/v/pull/33341**

Current reference V and CFabric accept `const config = Config{...defaults, height: 30}`.
The initializer copies the fields of `defaults`, applies the explicit `height`, and
leaves the base constant available to other initializers.

## A generic mutable parameter can specialize to a scalar

**Fixed in https://github.com/vlang/v/pull/33875**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `updated` for this
program with `v -gc none run main.v`.

```v
fn replace[T](mut value T, next T) {
	value = next
}

fn main() {
	mut value := 'original'
	replace(mut value, 'updated')
	println(value)
}
```

Changing the signature to `fn replace(mut value string, next string)`
causes the checker to reject the mutable parameter. CFabric preserves this
distinction and passes the original storage to generic specializations.

## Interface calls can bypass an implementation's unsafe annotation

**Fixed in https://github.com/vlang/v/pull/33891**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `7` for this program
with `v -gc none run main.v`.

```v
interface Reader {
	read() int
}

struct Device {}

@[unsafe]
fn (d &Device) read() int {
	return 7
}

fn main() {
	device := &Device{}
	value := Reader(device)
	println(value.read())
}
```

Current reference V and CFabric reject `Reader(device)` because
`Reader.read()` has no `@[unsafe]` annotation. Declaring the interface
method `@[unsafe]` allows the conversion and requires an `unsafe` block
at the call. A safe implementation can satisfy either interface declaration.
Converting between interfaces also preserves the method's `@[unsafe]` requirement.
The PR also marks the `free()` methods of `hash.Hash`, `log.Logger`, and
`rand.PRNG` unsafe.

## Generic struct literals check fields after specialization

**Fixed in https://github.com/vlang/v/pull/34061**

Reference V (`4215ed6`) and CFabric reject this program because the
specialized literal omits `Config.name`.

```v
struct Config {
	name string @[required]
}

fn make_default[T]() T {
	return T{}
}

fn main() {
	println(make_default[Config]().name.len)
}
```

Replacing `T{}` with `$zero(T)` applies declared defaults without checking
required fields and prints `0`. The updated `json2` decoder uses this form
to preserve lenient decoding of nested `null` values.

## An option field's address points to the whole option

**Fixed in https://github.com/vlang/v/pull/34180**

Reference V from `ea0ce81ca8` and CFabric accept this program and print `é`.

```v
struct Token {
mut:
	letter ?rune
}

fn set(field &?rune) {
	unsafe { *field = `é` }
}

fn main() {
	mut token := Token{}
	field := &token.letter
	assert *field == none
	set(field)
	if letter := *field {
		println(letter)
	}
}
```

The pointer has type `&?rune` and observes later assignments to the field.
Use `*field` in an option guard. Assignments through the pointer require
`unsafe`. The explicit unwrap in `&token.letter?` yields an `&rune`.
Take the whole-option address before a smartcast narrows the field.
The usual restrictions for map values and movable array storage also apply
to their fields.

Reference V 0.5.3 (`3845720`) accepted the reflected selector
`&token.$(field.name)` in a `$for field in T.fields` loop. It rejected the
named selector in safe code and inferred `?&rune` for it inside `unsafe`.

## Comparison methods can return a value whose type differs from the expression

**Fixed in 13a4b4c7dd**

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this program with
`v -gc none run main.v`.

```v
struct Token { n int }

fn (a Token) == (b Token) int {
	return a.n - b.n
}

fn main() {
	a := Token{n: 2}
	b := Token{n: 5}
	println(typeof(a == b).name)
	println(a == b)
	if a == b { println('selected') }
}
```

It reports the expression as `bool`, prints `-3` for its value, and takes
the true branch. CFabric requires comparison methods to return `bool`.

## Comparing a value with its own reference can lose its address

**Fixed in 3845720**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `false` for both
comparisons in this program with `v -gc none run main.v`.

```v
struct Handle { id int }

fn (a &Handle) == (b &Handle) bool {
	return voidptr(a) == voidptr(b)
}

fn main() {
	handle := Handle{id: 7}
	reference := unsafe { &handle }
	println(handle == reference)
	println(reference == handle)
}
```

The generated C copies the referenced object into a temporary and passes
the temporary's address. CFabric passes the original addresses and prints
`true` for both comparisons.

## Returning a constant map can expose its values to mutation

**Fixed in https://github.com/vlang/v/pull/34532**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `changed` for this
program with `v -gc none run main.v`.

```v
const preset = {'HOME': 'root'}

fn environment() map[string]string {
	return preset
}

fn main() {
	mut values := environment()
	for _, mut value in values {
		value = 'changed'
	}
	println(preset['HOME'])
}
```

The returned map shares its value storage with the constant. CFabric copies
the map into the caller's scope and prints `root`.

## Printing a temporary fixed-array clone can read incorrect values

**Fixed in https://github.com/vlang/v/pull/34533**

With reference V 0.5.3 (`3845720`) on macOS ARM64, this program prints
`[1, 2]` for the first call and incorrect values for the second using
`v -gc none run main.v`.

```v
fn main() {
	fixed := [1, 2]!
	copied := fixed.clone()
	assert copied[0] == 1 && copied[1] == 2
	assert fixed.clone()[0] == 1
	println(copied)
	println(fixed.clone())
}
```

## Embedded interfaces can silently discard a conflicting method

**Fixed in https://github.com/vlang/v/pull/34535**

Reference V 0.5.3 (`3845720`) accepts these declarations on macOS ARM64.

```v
interface IntReader { read() int }
interface TextReader { read() string }

interface Reader {
	IntReader
	TextReader
}
```

A struct whose `read() int` method implements only `IntReader` can be
converted to `Reader`. Passing that `Reader` to a function expecting
`TextReader` fails because its `read` method has the wrong signature.
CFabric reports the conflicting signatures at the embedding declaration.

## Implicit integer overflow checks differ for scalars and arrays

**Fixed in https://github.com/vlang/v/pull/33162**

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this program with
`v -gc none run main.v`. It prints `8` and `2147483648`.

```v
const rounds = [0x80000000]

fn main() {
	println(sizeof(int))
	println(rounds[0])
}
```

Changing the declaration to `const rounds = 0x80000000` and the last
statement to `println(rounds)` produces an overflow diagnostic for the
implicit `int`. The uncast SHA-256 round constants in
`vlib/crypto/sha256/sha256block_generic.v` rely on the array behavior.

## Embedded structs can lose anonymous callback defaults

**Fixed in https://github.com/vlang/v/pull/34536**

Reference V 0.5.3 (`3845720`) emits an empty C initializer for `run` in
this program with `V_C_ERROR_BUG_REPORT_DISABLED=1 v -gc none run main.v`.

```v
struct Inner {
	run fn () int = fn () int { return 7 }
}

struct Outer {
	Inner
}

fn main() {
	value := Outer{}
	println(value.run())
}
```

The generated initializer contains `.run = }`, which Clang rejects.
CFabric prints `7`.

## The reference checker rejects a high-bit `u64` enum value as negative

**Fixed in https://github.com/vlang/v/pull/34537**

Reference V 0.5.3 (`3845720`) on macOS ARM64 rejects this initializer with
`v -gc none run main.v`.

```v
enum Marker as u64 {
	high = u64(1) << 63
}

fn main() {
	assert u64(Marker.high) == u64(1) << 63
}
```

The diagnostic prints the initializer as `-9223372036854775808` and cites
the unsigned range as the reason. CFabric preserves the `u64` value and the
assertion passes.

## Asserting that an optional empty interface is `none` can emit invalid C

**Fixed in https://github.com/vlang/v/pull/34898**

Reference V 0.5.3 (`3845720`) on macOS ARM64 fails to compile this application.

```v
interface Context {}

struct Holder {
	data ?Context
}

fn main() {
	assert Holder{}.data == none
}
```

Run `V_C_ERROR_BUG_REPORT_DISABLED=1 v -cc clang -gc none run main.v`.
Clang reports an assignment from `int` to `string` in the generated C.
Using the same comparison in an `if` statement builds and takes the true
branch. The assertion also builds when the field type is `?int`.
Reference V `0ec6ccb98a` compiles and passes the original assertion with Clang.

## A checkout rename can break imports of its own package

**Verified fixed on reference V `3de7162201`**

With reference V 0.5.3 (`3845720`) on macOS ARM64, a project that imports its
own package can fail to build when the checkout directory is renamed. This
was observed in VTK at `a2e66a9`. The same sources built successfully in a
scratch directory named `vtk`.

A minimal fixture uses three files.

| File | Contents |
| --- | --- |
| `v.mod` | `Module { name: 'probe' base_url: 'lib' }` |
| `lib/answer.v` | `module probe` followed by `pub fn answer() int { return 42 }` |
| `app/main.v` | `module main`, `import probe`, and `fn main() { println(probe.answer()) }` |

Run `v -gc none run app/main.v` from the project directory. A checkout named
`probe` prints `42`. Rename it to `renamed` and the same command reports
`cannot import module "probe" (not found)`. The files and working directory
layout relative to `v.mod` are otherwise identical. CFabric resolves this
self-import using the manifest's `name` and `base_url`.

## Repeated `defer(fn)` registrations are grouped by source site

**Fixed in [vlang/v#35662](https://github.com/vlang/v/pull/35662)** for ARM64 and FastC.

Both now run each block once per registration, in the order documented
in [vlang/v#35062](https://github.com/vlang/v/pull/35062) for the C backend.

With reference V 0.5.3 (`3845720`), multiple function-scope defer sites in
one loop run in reverse source order, once per registration. They do not
interleave in reverse registration order across sites. The blocks see the
values of their bindings at function exit.

```v
fn main() {
	for _ in 0 .. 2 {
		defer(fn) { println('a') }
		defer(fn) { println('b') }
	}
}
```

This prints `b`, `b`, `a`, `a`. CFabric follows the observed order.

## A C compiler error can trigger an outbound bug report

**Fixed in https://github.com/vlang/v/pull/34900**

Reference V 0.5.3 (`3845720`) invoked `v bug-report-send` after a
local C diagnostic while building a VTK C consumer. The connection
failed in the workspace. The driver would send the primary C diagnostic
and toolchain metadata on an ordinary build. Set
`V_C_ERROR_BUG_REPORT_DISABLED=1` for local differential tests that
should keep diagnostics offline.

## The reference ARM64 backend stops on C constants used by VTK

**Fixed in https://github.com/vlang/v/pull/35070**

Reference V 0.5.3 (`3845720`) cannot build VTK's desktop with
`v -b native -gc none -o /tmp/vtk-desktop app/desktop.v` on macOS ARM64.
It reports unresolved C constants including `C.SIGSTOP` in
`os/process_nix.c.v` and `C.BRKINT` in VTK's `lib/platform_nix.c.v`.
The build also emits `build_expr: unsupported expr kind: assoc` diagnostics.

## Native ARM64 C constant probing depends on output mode

**Fixed in [vlang/v#35660](https://github.com/vlang/v/pull/35660)**

The macOS ARM64 backend now probes header constants for standalone objects
as well as executables. This resolves the output mode difference documented
in [vlang/v#35073](https://github.com/vlang/v/pull/35073).

On reference V `3de7162201`, a macOS ARM64 executable can resolve an
additional constant from a C header through the C toolchain. A `.c.v`
file including `<limits.h>` accepts `C.CHAR_BIT` for an executable but
reports an unresolved constant when built as a standalone native object.
The full VTK build on that revision also failed on other third-party C
constants. Only the standalone `C.CHAR_BIT` case was rechecked here.

## The reference ARM64 backend mispasses `f32` to a C variadic call

**Fixed in https://github.com/vlang/v/pull/34709**

On macOS ARM64, reference V 0.5.3 (`3845720`) builds this program with both
`v -b c -gc none` and `v -b native -gc none`.

```v
fn C.printf(&char, ...voidptr) int

fn main() {
    C.printf(c'%s %d %.1f\n', c'V', u8(7), f32(1.5))
}
```

The C backend prints `V 7 1.5`. The native backend prints `V 7 0.0`.
The C variadic ABI requires promoting the `f32` argument to `f64`.

## Implicit `int` literals use a narrower range than `int` storage

**Fixed in https://github.com/vlang/v/pull/33162**

Current reference V `3de7162201` accepts the inferred literal on macOS ARM64.

On macOS ARM64, both reference V 0.5.3 (`3845720`) backends report
`sizeof(int)` as 8 and print `2147483648` for the value in this program.

```v
fn main() {
    println(sizeof(int))
    value := int(2147483648)
    println(value)
}
```

Changing the assignment to `value := 2147483648` produces an overflow
diagnostic for the implicit `int` type on both backends. The reference
checker tests explicitly expect a signed 32-bit limit for implicit literals.

The reference C backend accepts the same magnitude in an inferred array.
`const values = [0x428a2f98, 0xb5c0fbcf]` has type `[]int` and reads back
`3049323471` at index 1. The standalone `const value = 0xb5c0fbcf` reports
an implicit `int` overflow. The SHA-256 round-constant table in
`vlib/crypto/sha256/sha256block_generic.v` relies on the array behavior.

## The reference ARM64 backend uses signed division for a `u64` constant

**Verified fixed on reference V `a0c229603e`**

The native backend now prints `9223372036854775807` and `1` for this example.

On macOS ARM64, reference V 0.5.3 (`3845720`) builds this program with both
`v -b c -gc none` and `v -b native -gc none`.

```v
const maximum = u64(18_446_744_073_709_551_615)

fn main() {
    println(maximum / u64(2))
    println(maximum % u64(2))
}
```

The C backend prints `9223372036854775807` and `1`. The native backend
prints `0` and `18446744073709551615`, consistent with treating the
dividend as signed `-1`. A separate probe that passed the same operands
to a function with two `u64` parameters produced the expected quotient
on both backends.

## `os.args_after` drops repeated cut words and skips `argv[0]`

**Fixed in https://github.com/vlang/v/pull/34683**

With reference V 0.5.3 (`3845720`) on macOS ARM64, build this program with
`v -gc none -o /tmp/v-args-cut main.v` and run
`/tmp/v-args-cut skip cut keep cut tail`.

```v
import os

fn main() {
	println(os.args_after('cut')[1..])
	println(os.args_after(os.args[0])[1..])
	println(os.args_before(os.args[0])[1..])
}
```

The first line prints `['keep', 'tail']`, dropping the second `cut` from the
documented suffix. The next two lines print `[]` and
`['skip', 'cut', 'keep', 'cut', 'tail']`. Cutting at `argv[0]` should put
all extra arguments after the cut and none before it. Both loops in
`vlib/os/args.v` start searching at `argv[1]`. The existing `argv[0]` test in
`vlib/os/os_args_cut_test.v` runs with no extra arguments.

## The builtin string field comment overlooks embedded NUL bytes

**Fixed in https://github.com/vlang/v/pull/34892**

The old comment on `string.len` in `vlib/builtin/string.v` said it always equaled
`strlen(.str)`. Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `3` and
`1` for the program below with `v -gc none run main.v`.

```v
fn C.strlen(&char) uint

fn main() {
	text := [rune(97), rune(0), rune(98)].string()
	println(text.len)
	println(unsafe { C.strlen(&char(text.str)) })
}
```

The V string keeps the NUL at byte 1 and the `b` after it. The length field
counts both bytes while `strlen` stops at the first NUL.

## `strings.find_between_pair_string` loops with an empty opening marker

**Fixed in https://github.com/vlang/v/pull/34221**

On macOS ARM64, a reference V 0.5.3 (`3845720`) executable built with
`v -gc none` failed to return within 1.5 seconds for this input.

```v
import strings

fn main() {
	println(strings.find_between_pair_string('abc', '', '!'))
}
```

The empty opening marker matches a zero-length slice. The match branch
subtracts one from `i` and the loop increment restores that same position.
The closing marker is never checked. A control run with nonempty markers
returned `x[b]y` for `strings.find_between_pair_string('a[x[b]y]z', '[', ']')`.
CFabric with the updated V standard library returns `''` when either marker
is empty and still returns `x[b]y` for the nested pair.

## Casting a local array alias to an array pointer can emit invalid C

**Fixed in https://github.com/vlang/v/pull/34075**

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this cast in the checker.
With `V_C_ERROR_BUG_REPORT_DISABLED=1 v -cc clang -gc none run main.v`, Clang
rejects the generated cast from an array struct value to an array pointer.

```v
type Bytes = []u8

fn main() {
	mut bytes := Bytes([u8(11)])
	reference := unsafe { &[]u8(bytes) }
	println((*reference).len)
}
```

Current reference V and CFabric point both `&[]u8(bytes)` and `&[]u8(&bytes)`
at the live array header. A cast of a temporary array from an `if` or `match`
expression can also return a reference that stays valid in the caller.

## Borrowed strings and owned clones share the same type

**Documented in https://github.com/vlang/v/pull/34917**

Reference V 0.5.3 (`3845720`) on macOS ARM64 compiles this program with
`v -cc clang -gc none`. It aborts when `free()` tries to release the stack
buffer.

```v
fn main() {
	mut buffer := [5]u8{}
	text := unsafe { utf32_to_str_no_malloc(u32(`A`), mut &buffer[0]) }
	unsafe { text.free() }
}
```

The call violates the unsafe ownership contract. The `string` type gives
the checker no distinction between this borrowed result and an owned clone.
Cloning before freeing works. In `strings.Builder.write_string_borrowed`,
the overlapping-buffer branch frees its clone after `write_string` has
copied the bytes. A separate reference V probe confirmed that the builder
retains the text after the clone is freed. CFabric checks its allocation
registry before releasing string storage.

## `array.trim()` can set a negative length in safe code

**Fixed in https://github.com/vlang/v/pull/34074**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `-1` for this program
with `v -cc clang -gc none run main.v`.

```v
fn main() {
	mut bytes := [u8(1), 2]
	bytes.trim(-1)
	println(bytes.len)
}
```

In `vlib/builtin/array.v`, the nonnegative check only guards the shared-buffer
path. The negative argument falls through to the assignment to `a.len`.
Current reference V and CFabric raise a runtime diagnostic before updating the array.

## `tos` is used on builder bytes without a spare terminator slot

**Fixed in https://github.com/vlang/v/pull/34219**

The comment on `tos` in `vlib/builtin/string.v` describes a zero-terminated
input, but the function stores the pointer and explicit length without
checking for a terminator. The `test_builder_append_borrows_own_buffer` case
in `vlib/strings/builder_append_test.v` passes a builder's live buffer to
`tos`, including when the byte count equals the builder's capacity.
CFabric copies that byte range into terminated storage when the source has
no spare byte for the terminator.

## A `filter` callback factory can reference an out-of-scope `it`

**Fixed in https://github.com/vlang/v/pull/34899**

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this call in the
checker. With `V_C_ERROR_BUG_REPORT_DISABLED=1 v -cc clang -gc none run main.v`,
Clang rejects the generated C with `use of undeclared identifier 'it'`.

```v
fn factory(n int) fn (int) bool {
	println(n)
	return fn (value int) bool { return value > 1 }
}

fn main() {
	println([1, 2, 3].filter(factory(it)))
}
```

The C backend evaluates the callback expression before the loop that binds
`it`. Passing `factory(1)` works. CFabric diagnoses the scope error during
frontend lowering.

## `vbytes()` accepts a negative length and produces an invalid header

**Fixed in https://github.com/vlang/v/pull/34682**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `-1` for both
fields with `v -cc clang -gc none run main.v`.

```v
fn main() {
	view := unsafe { voidptr(nil).vbytes(-1) }
	println(view.len)
	println(view.cap)
}
```

The unsafe constructor in `vlib/builtin/array.v` copies the length into
the header without checking that it is nonnegative. CFabric checks it
before constructing the view.

## Enum interpolation can change signedness when the backing type is implicit

**Fixed in https://github.com/vlang/v/pull/34681**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `kind=4294967293`
with `v -cc clang -gc none run main.v`.

```v
enum Kind {
	first
	second
}

fn main() {
	raw := -3
	kind := unsafe { Kind(raw) }
	println('kind=${kind}')
}
```

Changing the declaration to `enum Kind as int` prints `kind=-3`. Giving
`first` the value `-1` also prints `kind=-3` with implicit backing. This
only affects the numeric fallback for values outside the declared members.
CFabric formats the signed `int` backing value consistently with either
spelling.

## `\e` decodes differently in strings and runes

**Documented in https://github.com/vlang/v/pull/34919**

On macOS ARM64, reference V 0.5.3 (`3845720`) preserves the two bytes of
`'\e'` in both the C and native backends. The rune literal decodes to
U+001B. The C backend also decodes `c'\e'` to byte 27.

```v
fn main() {
	text := '\e'
	println(text.len)
	println(text[0])
	println(text[1])
	println(u32(`\e`))
}
```

The output is `2`, `92`, `101`, and `27`. The caret marker in
`vlib/json2/decode.v` uses the ordinary string form. CFabric preserves
those bytes in V strings and emits byte 27 for C string and rune literals.

## Fixed array endpoint methods reference undefined C symbols

**Fixed in https://github.com/vlang/v/pull/34710**

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts the endpoint calls
below. With `v -cc clang -gc none run main.v`, the generated C fails to
link because `__2int__first` and `__2int__last` are undefined.

```v
fn main() {
	values := [7, 9]!
	assert values.first() == 7 && values.last() == 9
}
```

Changing the literal to a dynamic array builds and runs. CFabric reads
both endpoints using the fixed array's element type and length.

## Array predicates evaluate differently across backends

**Fixed in [vlang/v#35661](https://github.com/vlang/v/pull/35661)**

FastC now evaluates the predicate for every element, matching the C and
ARM64 backends. [vlang/v#35063](https://github.com/vlang/v/pull/35063) described the earlier difference.

On V 0.5.3 (`3845720`) on macOS ARM64, the default C backend evaluates
every predicate in `array.any` and `array.all`. The `-b fastc` backend
stops after the first match for `any` and the first rejection for `all`.

```v
fn matches(value int) bool {
	println(value)
	return value == 1
}

fn main() {
	println([1, 9].any(matches(it)))
	println([0, 9].all(matches(it)))
}
```

On `3845720`, the default backend prints `9` in both calls.
Adding `-b fastc` omits both prints. CFabric follows the default backend's
predicate evaluation order.

## The C backend can leave an option field wrapped on the right of `||`

**Verified fixed on reference V `3de7162201`**

Reference V 0.5.3 (`3845720`) accepts this option check. On macOS ARM64,
`v -cc clang -gc none` fails to compile the generated C because it reads
`meter.reading.level` on the option wrapper, which has no `level` member.

```v
struct Gauge {
	level int
}

struct Meter {
	reading ?&Gauge
}

fn main() {
	meter := Meter{}
	assert meter.reading == none || meter.reading.level == 42
}
```

CFabric applies the presence check to the right operand and skips that
operand when the option is absent.

## `time.C.timeval` declares widths that differ from the Darwin C ABI

**Fixed in https://github.com/vlang/v/pull/34901**

V 0.5.3 (`3845720`) declares both fields as `u64` in
`vlib/time/time.c.v`. On macOS ARM64, the C headers define `tv_sec` as
a signed 8-byte integer and `tv_usec` as a signed 4-byte integer.

```v
import time

fn main() {
	stamp := C.timeval{}
	println(typeof(stamp.tv_sec).name)
	println(typeof(stamp.tv_usec).name)
	println(sizeof(stamp.tv_usec))
	assert time.ticks() > 0
}
```

With `v -cc clang -gc none run`, this prints `u64`, `u64`, and `8`.
A C probe using `<sys/time.h>` reports `sizeof(stamp.tv_usec) == 4`.
The generated C can still call `gettimeofday` correctly because it uses
the system's `struct timeval`. CFabric uses the host headers for both the
layout and the integer loads. Reference V `0ec6ccb98a` prints `i64`, `i32`, and `4`
on macOS ARM64.

## Implicit borrowing of a struct constant can return a stack address

**Fixed in https://github.com/vlang/v/pull/35071**

V 0.5.3 (`3845720`) accepts this program with `-cc clang -gc none`:

```v
struct Table {
	values []int
}

const table = Table{values: [3, 5, 7]}

fn borrow(value &Table) &Table {
	return value
}

fn table_ref() &Table {
	return borrow(table)
}

fn main() {
	assert table_ref().values[1] == 5
}
```

In the default C backend, `table_ref` copies the global `table` to an
automatic local named `__ref_arg_0` and returns the address of that copy
through `borrow`. The copy's lifetime ends when `table_ref` returns.
CFabric borrows the constant directly from application storage.

## Implicit borrowing of a local struct can return a stack address

**Fixed in https://github.com/vlang/v/pull/35072**

The implicit reference can also escape from an ordinary local. Replacing
the preceding example's `table_ref` body with
`local := Table{values: [3, 5, 7]}` followed by `return borrow(local)`
produces `return borrow(&local)` in C, where `local` has automatic
storage. CFabric retains a copy for a call that can return the reference.

## Address-taking can discard a local struct's static storage

**Fixed in https://github.com/vlang/v/pull/34711**

V 0.5.3 (`3845720`) with `-cc clang -gc none` allocates a fresh
`Cache` on each call to `count`. The two references differ and the second
call starts the counter over at `1`.

```v
struct Cache {
mut:
	visits int
}

@[unsafe]
fn count() &Cache {
	mut static cache := Cache{visits: 1}
	cache.visits++
	return &cache
}

fn main() {
	unsafe {
		first := count()
		second := count()
		assert voidptr(first) == voidptr(second)
		assert second.visits == 3
	}
}
```

In the generated C, `count` initializes a heap copy with `memdup` on
every call. CFabric emits one instance in static storage and returns its
address.

## `termios.set_state` applies settings to descriptor zero

**Fixed in https://github.com/vlang/v/pull/34684**

On macOS ARM64, V 0.5.3 (`3845720`) implements
`vlib/term/termios/termios_darwin.c.v:set_state(fd, new_state)` by
calling `tcsetattr(0, C.TCSANOW, ...)`. The Linux implementation uses
the same hardcoded descriptor.

```v
import term.termios

fn main() {
	mut original := termios.Termios{}
	assert termios.tcgetattr(0, mut original) == 0
	assert termios.tcsetattr(-1, C.TCSANOW, mut original) == -1
	println(termios.set_state(-1, original))
}
```

In a pseudoterminal, the last call prints `0` even though the supplied
descriptor is invalid. The test reuses the terminal's existing settings.

## Compile-time `is` and `$match` can ignore `.pointee_type`

**Fixed in https://github.com/vlang/v/pull/34922**

On V 0.5.3 (`3845720`) with `-cc clang -gc none`, the type accessor below
prints `true` and the compile-time condition prints `false`.

```v
fn matches[T](value T) bool {
	$if T.pointee_type is int {
		return true
	} $else {
		return false
	}
}

fn main() {
	number := 5
	address := &number
	println(typeof(address).pointee_type == typeof[int]().idx)
	println(matches(address))
}
```

`$match T.pointee_type` also skips the `int` arm for `T = &int`.
CFabric selects the same pointee type in both compile-time constructs.

## A plus flag silently changes hexadecimal interpolation to decimal

**Fixed in https://github.com/vlang/v/pull/34916**

V 0.5.3 (`3845720`) with `-cc clang -gc none` prints `[42]` for
`'[${value:+6x}]'` with `value := 42`. It accepts the format and drops
both the hexadecimal conversion and the width. The interpolation
documentation defines `+` for decimal and floating-point values.
CFabric diagnoses the combination.

## Negative pointer indices depend on how the offset is written

**Fixed in https://github.com/vlang/v/pull/34712**

V 0.5.3 (`3845720`) with `-cc clang -gc none` rejects
`unsafe { ptr[-1] }` as a negative index. Given `ptr := &values[1]`,
`back := -1`, and the same allocation, `unsafe { ptr[back] }` reads
the preceding element. The two forms use the same offset and address.

## A channel send shares nested array storage with the sender

**Documented in https://github.com/vlang/v/pull/35064**

V 0.5.3 (`3845720`) prints `9` with `-cc clang -gc none`, also
with `-autofree`.

```v
struct Batch {
	items []int
}

fn send(data chan []Batch, finished chan bool) {
	mut items := [1, 2]
	data <- [Batch{items: items}]
	items[0] = 9
	finished <- true
}

fn main() {
	data := chan []Batch{cap: 1}
	finished := chan bool{}
	spawn send(data, finished)
	done := <-finished
	batch := <-data
	assert done
	println(batch[0].items[0])
}
```

The second channel orders the mutation before the read. The example
demonstrates shared backing storage without concurrent access to the
same element. CFabric also shares the nested array and prints `9`.

## Vlib's `C.timeval` fields differ from the Darwin C declaration

**Fixed in https://github.com/vlang/v/pull/34901**

V 0.5.3 (`3845720`) declares `tv_sec` and `tv_usec` as `u64` in
`vlib/os/fd.c.v` and `vlib/time/time.c.v`. On macOS ARM64, C static
assertions against `<sys/time.h>` confirm that the fields are a signed
64-bit `long` and a signed 32-bit `int`, respectively. CFabric uses
the native field widths and applies C integer conversion on initialization.

## Mutable iteration over a slice can write to an immutable array

**Fixed in https://github.com/vlang/v/pull/34220**

V 0.5.3 (`3845720`) prints `23` in this program. Changing the loop's
source to `values` gives the error that the array is immutable.

```v
fn main() {
	values := [1, 2]
	for mut item in values[1..] {
		item = 23
	}
	println(values[1])
}
```

Current reference V and CFabric reject this loop because the slice borrows
immutable elements. Slicing a fixed array view again copies its elements, and
the copied scalar elements can be changed by a `for mut` loop. CFabric also
allows a loop over a slice of struct references to modify the pointed-to
struct or rebind its local loop variable.

## Integer interpolation ignores precision without a conversion specifier

**Documented in https://github.com/vlang/v/pull/35065**

V 0.5.3 (`3845720`) formats the integer `5` as `05` with
`${value:02.0}` and as `5` with `${value:.3}`. The same precision
with an explicit decimal conversion, as in `${value:.3d}`, is rejected.
`vlib/time/format.v` uses the implicit form for week numbers. CFabric
accepts it and preserves the width and padding behavior.

## Flag enum reflection changes the comparison for bit 31

**Fixed in https://github.com/vlang/v/pull/34895**

V 0.5.3 (`3845720`) with Clang on macOS ARM64 prints `2147483648`
twice and then `false`. CFabric prints the same numbers and `true`.

```v
@[flag]
enum Mode {
	low = 0
	high = 31
}

fn main() {
	$for member in Mode.values {
		if member.name == 'high' {
			println(u64(u32(member.value)))
			println(u64(u32(Mode.high)))
			println(member.value == Mode.high)
		}
	}
}
```

In the generated C comparison, V casts the reflected value to signed
`int` and emits the other operand as the positive literal `2147483648`.
CFabric compares both values in the enum's unsigned representation.

## Result propagation into an option-returning test loses the error message

**Fixed in https://github.com/vlang/v/pull/34924**

Reference V 0.5.3 (`54228a4`) on macOS ARM64 accepts this file as
`propagation_test.v` and reports `failed propagation with error: none`
with `v -gc none propagation_test.v`.

```v
fn fail() !int {
	return error('result sentinel')
}

fn test_propagation() ? {
	value := fail()!
	assert value == 42
}
```

Changing the test's return marker to `!` reports
`failed propagation with error: result sentinel`. Omitting the return
marker reports `V panic: result sentinel`. The option-returning test
accepts the Result propagation but discards its diagnostic.

## Array stringification can hide element boundaries

**Documented in https://github.com/vlang/v/pull/35066**

Reference V 0.5.3 (`54228a4`) on macOS ARM64 prints lengths `1` and `2`,
then renders both arrays as `['a', 'b']` and prints `true`.

```v
fn main() {
	one := ["a', 'b"]
	two := ['a', 'b']
	println(one.len)
	println(two.len)
	println(one.str())
	println(two.str())
	println(one.str() == two.str())
}
```

The renderer wraps each string in single quotes and leaves quotes in the
element verbatim. CFabric matches that display format.

## Optional dynamic array initialization puts array fields on the option wrapper

**Fixed in https://github.com/vlang/v/pull/34686**

Reference V 0.5.3 (`54228a4`) on macOS ARM64 accepts this source but fails
to compile the generated C with `v -gc none -cc clang run main.v`.

```v
fn main() {
	values := ?[]int{len: 1}
	println(values)
}
```

The generated C applies `.len = 1` to `__v_option_Array`, which has no
`len` field. CFabric initializes the array before wrapping it and prints
`Option([0])`.

## A multiline dump call breaks an assertion comparison

**Fixed in https://github.com/vlang/v/pull/34685**

Reference V 0.5.3 (`54228a4`) rejects the comparison with
`expression evaluated but not used` in this program.

```v
fn main() {
	assert dump(
		3
	) == 3
}
```

Putting the `dump` call on one line or replacing it with an ordinary
function returning its argument lets V compile the assertion. CFabric
accepts the multiline form, prints the dumped value, and evaluates the
comparison.

## Imports of same-named sibling modules can resolve to the same module

**Fixed in https://github.com/vlang/v/pull/34923**

Reference V 0.5.3 (`54228a4` and `70be23c`) on macOS ARM64 prints `11` twice
with `v -gc none -cc clang run main.v` in the project below. CFabric prints
`11` and `21`.

The root `v.mod` contains `Module { name: 'probe' }`. Its `main.v` contains

```v
import west
import east

fn main() {
	println(west.tag())
	println(east.tag())
}
```

In `west/west.v` use the following source. Use the same source with
`module east` in `east/east.v`.

```v
module west

import leaf

pub fn tag() int {
	return leaf.tag()
}
```

In `west/leaf/leaf.v` define `module leaf` with
`pub fn tag() int { return 11 }`. In `east/leaf/leaf.v` use the same
declaration with `21`. The two imports refer to different directories,
but V binds both calls to the western copy.

## Printing an option containing a nil struct reference crashes

**Fixed in https://github.com/vlang/v/pull/34714**

Reference V 0.5.3 (`54228a4` and `70be23c`) on macOS ARM64 prints `true`
and then faults with signal 11 when run with
`v -gc none -cc clang run main.v`.

```v
struct Item {
	id int
}

fn main() {
	ptr := unsafe { &Item(nil) }
	value := ?&Item(ptr)
	println(value != none)
	println(value)
}
```

The option contains a value, but its payload is a nil reference. CFabric
checks the reference before reading any fields and prints `Option(&nil)`.

## `typeof` loses the result type of a fixed array's `sorted()`

**Fixed in https://github.com/vlang/v/pull/34713**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints
`[]int` followed by `unknown` with `v -gc none -cc clang run main.v`.

```v
fn main() {
	values := [3, 1, 2]!
	ordered := values.sorted()
	println(typeof(ordered).name)
	println(typeof(values.sorted()).name)
}
```

Both expressions refer to a dynamic array of integers. CFabric reports
`[]int` for both operands without running the sort inside `typeof`.

## `sort_with_compare` skips type checking for inline callbacks

**Fixed in https://github.com/vlang/v/pull/34716**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 accepts and
runs this program with `v -gc none -cc clang run main.v`.

```v
fn main() {
	mut values := [3, 1]
	values.sort_with_compare(fn (_ &string, _ &string) int {
		println('string comparator called')
		return -1
	})
}
```

The callback runs with addresses of integer elements despite its declared
`&string` parameters. Moving the same callback to a named function makes
V reject the parameter types. This also explains why the upstream
`builtin_arrays/array_sort_with_compare_sanitize_test.v` accepts its inline
string comparator for an empty integer array. CFabric checks the element
type in both callback forms.

## Assigning a field through a missing outer map key discards the update

**Fixed in [vlang/v#34920](https://github.com/vlang/v/pull/34920)**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints `0`
then `1` with `v -gc none -cc clang run main.v`.

```v
struct Counter {
mut:
	count int
}

fn main() {
	mut counters := map[string]map[string]Counter{}
	counters['group']['item'].count = 21
	println(counters.len)
	counters['group']['item'] = Counter{count: 21}
	println(counters.len)
}
```

V and CFabric now insert the missing outer key on the field assignment
and print `1` twice. Reading a missing key leaves the map unchanged.
See `nested_map_shared_lookup_test.v` and `examples/v/mutable_maps_test.v`.

## Initializing a fixed array alias emits a struct field designator

**Fixed in https://github.com/vlang/v/pull/34687**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 emits C that
Clang rejects with `v -gc none -cc clang run main.v`.

```v
type Values = [2]int

fn main() {
	values := Values{init: 3}
	println(values[0])
}
```

The generated C applies the `init` field designator to an array. The
explicit conversion `Values([2]int{init: 3})` prints `3` in reference V.
CFabric prints `3` for both forms.

## A plus sign changes binary interpolation to decimal

**Fixed in https://github.com/vlang/v/pull/34896**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints
`101010`, `42`, and `42` with `v -gc none -cc clang run main.v`.

```v
fn main() {
	value := 42
	println('${value:b}')
	println('${value:+b}')
	println('${value:+010b}')
}
```

The sign flag changes the base and discards the requested padding.
CFabric accepts binary padding and diagnoses the explicit plus flag.

## Incrementing a common sum-type field emits an invalid C assignment

**Fixed in https://github.com/vlang/v/pull/34715**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 accepts
this source, then Clang rejects the generated C with
`v -gc none -cc clang run main.v`.

```v
struct Alpha {
mut:
	count int
}

struct Beta {
mut:
	count int
}

type Countable = Alpha | Beta

fn main() {
	mut entry := Countable(Beta{count: 1})
	entry.count++
	println(entry.count)
}
```

The generated C applies postfix increment to a conditional expression
whose result cannot be assigned. Replacing the increment with
`entry.count += 1` prints `2` in reference V. CFabric selects the
active field's address and prints `2` with either form.

## A global array constructor emits an undeclared index variable

**Fixed in https://github.com/vlang/v/pull/34717**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 accepts
this source, then Clang rejects the generated C with
`v -nocache -gc none -cc clang run main.v`.

```v
@[has_globals]
module main

__global values = []int{len: 2, init: index + 10}

fn main() {
	assert values == [10, 11]
}
```

The generated initialization loop declares `index` and uses the
undeclared name `v_index` to compute each element. The same constructor
works as a local declaration inside `main`. CFabric binds `index` to
the loop counter in both locations, and the assertion passes.

## Fixed-array match cases are evaluated past the first match

**Fixed in https://github.com/vlang/v/pull/34897**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints
`1234` with `v -nocache -gc none -cc clang run main.v`.

```v
@[has_globals]
module main

__global trace int

fn stamp(tag int, value int) [2]int {
	trace = trace * 10 + tag
	return [value, 0]!
}

fn main() {
	result := match stamp(1, 2) {
		stamp(2, 1), stamp(3, 2), stamp(4, 3) { true }
		else { false }
	}
	assert result
	println(trace)
}
```

The generated C evaluates all three case expressions into temporaries
before comparing them to the subject. Changing `stamp` to return a dynamic
array or an integer makes reference V stop after the second case and
print `123`. CFabric prints `123` for all three types.

## Fixed floating-point arrays compare signed zero by representation

**Fixed in [vlang/v#34718](https://github.com/vlang/v/pull/34718)**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints
`true`, `true`, and `false` with `v -nocache -gc none -cc clang run main.v`.

```v
fn main() {
	positive := f64(0)
	negative := -positive
	println(positive == negative)
	println([positive] == [negative])
	println([positive]! == [negative]!)
}
```

Both V backends and CFabric now compare fixed floating-point arrays
element by element and print `true` three times. Signed zeros compare
equal. NaNs compare unequal even when their bits match.

## Mutable iteration over a map reference copies option values

**Documented in https://github.com/vlang/v/pull/35067**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints
`Option(41)` and `Option(43)` with `v -nocache -gc none -cc clang run main.v`.

```v
fn main() {
	mut data := {'key': ?int(41)}
	mut reference := &data
	for _, mut value in reference {
		value = ?int(42)
	}
	println(data['key'])
	for _, mut value in data {
		value = ?int(43)
	}
	println(data['key'])
}
```

In the first loop, assigning to the mutable iteration variable updates a
local copy of the option. The second loop updates the map entry. CFabric
follows this distinction for compatibility.

## Casting a returned map reference can leave it on the stack

**Fixed in https://github.com/vlang/v/pull/34925**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 segfaults
with `v -nocache -gc none -cc clang run main.v`.

```v
type TableRef = &map[string]int

fn make() TableRef {
	mut table := map[string]int{'first': 3}
	return TableRef(&table)
}

fn main() {
	ref := make()
	(*ref)['first'] += 2
	println(unsafe { ref['first'] })
}
```

The generated C returns the address of the local map header. The function
frame is gone when the caller tries to update the map. With
`return &table`, reference V copies the header to heap storage and the
program prints `5`. CFabric retains the map for both return forms.

## A fixed-array initializer inside sizeof runs at runtime

**Fixed in https://github.com/vlang/v/pull/34894**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints
`4` and `1` with `v -nocache -gc none -cc clang run main.v`.

```v
@[has_globals]
module main

__global calls int

fn next_value() u16 {
	calls++
	return 7
}

fn main() {
	size := sizeof([2]u16{init: next_value()})
	println(int(size))
	println(calls)
}
```

Reference V warns about an unused `init` label. The generated C emits
the call after computing the array size. CFabric inspects the operand
type and prints `4` and `0`.

## Flag enum all evaluates its argument twice

**Fixed in https://github.com/vlang/v/pull/34688**

Reference V 0.5.3 (`54228a4` and `d630812`) on macOS ARM64 prints
`true` and `2` with `v -nocache -gc none -cc clang run main.v`.

```v
@[flag]
enum Access {
	read
	write
}

struct Counter {
mut:
	calls int
}

fn (mut c Counter) next() Access {
	c.calls++
	return Access.read
}

fn main() {
	mut c := Counter{}
	println(Access.read.all(c.next()))
	println(c.calls)
}
```

The generated C emits the argument in both the bitwise intersection
and the equality check. CFabric uses the same evaluated value in both
places and prints `true` and `1`.

## The ARM64 backend converts a nonzero integer to false

**Fixed in https://github.com/vlang/v/pull/34689**

Reference V `7db554fe71` on macOS ARM64 prints `false` and `0` with
`v -gc none -b arm64 run main.v`. The C backend with Clang and CFabric
print `true` and `1`. An unsafe cast to `bool` maps every nonzero
integer to `true`.

```v
@[noinline]
fn as_bool(n int) bool {
	return unsafe { bool(n) }
}

fn main() {
	positive := as_bool(10)
	println(positive == true)
	println(int(positive))
}
```

The upstream `vlib/v/tests/bool_cast_int_test.v` also fails in the
ARM64 backend at the assertion `v10 == true`.

## The ARM64 backend misreads an element of a returned fixed array

**Fixed in https://github.com/vlang/v/pull/34690**

Reference V `7db554fe71` on macOS ARM64 prints an incorrect, varying
integer on the first line and `40` on the second with
`v -gc none -b arm64 run main.v`. The C backend with Clang and CFabric
print `40` on both lines.

```v
@[noinline]
fn make(count int) [2]int {
	return [count, count + 1]!
}

fn main() {
	println(make(40)[0])
	values := make(40)
	println(values[0])
}
```

In the upstream `vlib/v/tests/builtin_arrays/fixed_array_conditional_copy_test.v`,
the ARM64 backend also fails on the assertion that indexes the result of
`conditional_army(&army, .town, 1)` directly.

## Reversing an unsigned loop comparison bypasses its overflow guard

**Fixed in https://github.com/vlang/v/pull/34893**

Reference V `7db554fe71` on macOS ARM64 prints `254`, `255`, and `0`
with both `v -gc none -cc clang run main.v` and
`v -gc none -b arm64 run main.v`. Writing the equivalent condition
`i <= upper` makes both backends stop after `255`. CFabric stops after
`255` with either spelling.

```v
fn main() {
	upper := u8(255)
	mut count := 0
	for i := u8(254); upper >= i; i++ {
		println(i)
		count++
		if count == 3 {
			break
		}
	}
}
```

The explicit break limits the output if the counter wraps.

## The ARM64 backend overflows its stack on a recursive interface field

**Fixed in https://github.com/vlang/v/pull/34914**

Reference V `0ec6ccb98a` on macOS ARM64 fails during compilation with
`v -gc none -b arm64 run main.v`. The compiler reports a stack overflow
and exits with status 139. Its stack trace repeatedly enters
`ssa__Builder__register_checker_interface`, `ssa__Builder__ssa_type_from_checker_type`
and `ssa__Builder__register_checker_interface_inner`.

```v
interface Link {
	next ?&Link
}

struct Node implements Link {
	next ?&Link
}

fn main() {
	node := Link(Node{})
	println(node.next == none)
}
```

Both `v -gc none -cc clang run main.v` and CFabric print `true`. The
optional reference is empty, so this program never follows a link.

## The ARM64 backend prints a spurious number for a successful void option

**Fixed in https://github.com/vlang/v/pull/34915**

Reference V `0ec6ccb98a` on macOS ARM64 prints `Option(4294967297)` with
`v -gc none -b arm64 run main.v`. Both `v -gc none -cc clang run main.v`
and CFabric print `Option(0)`.

```v
fn success() ? {}

fn main() {
	println(success())
}
```

An explicit bare `return` gives the same discrepancy. Returning `none`
instead prints `Option(none)` on both V backends.
