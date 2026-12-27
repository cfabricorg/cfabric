# Native V frontend

CFabric compiles V directly to its netlist. The shared optimizer and backends
produce JIT code, object files, executables and WebAssembly modules. The
Linux RISC-V writers can link ordinary V programs without a system linker.

## Run a program or test

Build CFabric with `make` or select the standalone frontend with
`make FRONTENDS=v`. Run these commands from the repository root.

```sh
./cfabric examples/v/hello.v
./cfabric --target=wasm --wasm-names -o /tmp/hello.wasm examples/v/hello.v
./cfabric --target=rv64-linux --exe -o /tmp/hello.rv64 examples/v/hello.v
./cfabric --target=rv32-linux --exe -o /tmp/hello.rv32 examples/v/hello.v
./cfabric -c -o /tmp/cfabric-v-hello.o examples/v/hello.v
./cfabric -o /tmp/cfabric-v-hello examples/v/hello.v
/tmp/cfabric-v-hello
./cfabric examples/v/control_flow.v
./cfabric examples/v/control_flow_test.v
./cfabric examples/v/fixed_arrays_test.v
./cfabric examples/v/interpolation_test.v
./cfabric examples/v/options_test.v
./cfabric examples/v/record_pointers_test.v
./cfabric examples/v/generics_test.v
./cfabric examples/v/results_test.v
./cfabric examples/v/sum_types_test.v
./cfabric examples/v/unions_test.v
./cfabric examples/v/compile_time.v
./cfabric -D trace examples/v/compile_time.v
make test-v
```

Use `--lang=v` for inline source or for a file with another extension.
A single V file or inline program can use a parameterless `fn main()` or
put statements after its imports and declarations. In the latter case,
CFabric runs those statements as an implicit `main`.

For a `_test.v` file, CFabric generates an entry point that calls the
parameterless `test_*` functions in source order. It runs `testsuite_begin`
and `testsuite_end` when present.
Tests with an explicit module declaration also compile the ordinary sources
in that module in the same directory. The harness selects test functions
and hooks from the requested test file.
In `main` and void test functions and hooks, a failed `?` or `!` panics.
Assertions stop a failing run with exit status 1. An optional string
message expression runs only when the assertion fails.

## Supported control flow

- `if`, `else if`, `else`, short-circuit `&&` and `||`, and `match`
  with scalar subjects, multiple patterns, inclusive integer ranges, and
  boolean or enum exhaustiveness. Branches can produce values or exit early.
  Integer patterns compare at their original width, so a rune outside the
  byte range cannot match a string byte by truncation. Integer aliases
  accept literal and range patterns. A leading untyped integer arm can
  take its type from a later `i32` or `i64` arm.
- Bare, condition, and C-style `for` loops, including parallel assignment
  in an initializer or post clause. `for … in` supports half-open integer
  ranges, read-only arrays, and string bytes. Array and string loops
  can bind the index and value. `break` and `continue` can name an outer loop.
  An immutable `int` counter in a constant range converts to a smaller
  integer type when every iteration fits. For example, `0 .. 256` fits
  `u8`. Expressions such as `i + 1` still require an explicit cast.
- A nonempty integer range whose only work is adding or subtracting an
  unchanged integer can do one update. For example, `total += row[key]`
  can search the map once and multiply by the range length. Empty ranges
  skip the lookup. Floating-point updates, changing keys and calls with
  side effects keep the loop.
- `return`, lexical `defer`, function-scope `defer(fn)`, and function-local
  `goto` inside `unsafe`. Ordinary deferred blocks run on structured exits
  from their scope. The compiler evaluates return expressions before cleanup.
  `exit` and `panic` terminate execution, with panic recovery still pending.
  Direct calls to functions marked `@[noreturn]` terminate their branch.
  A V function with that attribute cannot return or fall through.
- Compile-time `$if` and `$else` in declarations, statements, and value
  expressions. Conditions can use platform and architecture flags, the
  `test` flag, and boolean operators. A custom `name ?` query and source
  variants such as `_d_name.v` use the shared `-D name` option.
- Fallible functions return `!T` or `!`. Calls can use `or` fallbacks or
  `!` propagation. Comparing a result with `== none` tests for failure and
  `!= none` tests for success. Scalar and scalar-only struct payloads use caller-owned
  storage, and `error(message)` supplies the message exposed by `err.msg()`.
  In a function returning `!IError`, returning a stored error value succeeds.
  Returning `error(message)` directly, rethrowing the fallback's `err`, or
  propagating a failure with `!` takes the error path.
- Option types `?T` can be used in fields and function signatures, including
  optional `IError` values. If a generic argument is already an option,
  `?T` keeps that single option layer. Tagged errors retain the concrete
  struct, integer alias or enum type for `msg()` and `code()` dispatch.
  Stateless errors and literal message errors use static storage.
  Options support `none`, `or` fallbacks,
  comparisons with `none`, and `?` propagation to an option-returning function.
  An empty `?T{}` yields `none`. A populated struct or array initializer wraps
  the initialized value in the option. An optional string retains its byte
  length across embedded NULs. A cast such as `row.text as string` reads
  the optional field or returns the empty string for `none`. An explicit
  `?bool(n)` wraps the result of comparing the integer `n` with zero.
  Forwarding an option or result converts the successful payload to the
  destination type and preserves `none` or the original error. A sum with
  an explicit option variant stores that option intact.
  Pointers to options, such as `&?rune`, can read or update the option in
  place. Writes through the pointer require `unsafe`.
- An `if value := call()` guard binds an option or result payload in the
  successful branch. A direct `else` can access the error from a result.
  With a mutable option argument, `if mut value := arg` binds the caller's
  payload. When the caller passes a plain value to a `mut arg ?T`
  parameter, the temporary option borrows that value. Changes through
  the guard reach the caller. Assigning `none` or a replacement to `arg`
  changes only the temporary. When the caller passes an option variable,
  it also sees the replacement.
  With `-Downership`, a guard that reads an optional array field of a
  global struct gets an independent copy.
- An array or string index can use an `or` fallback or an `if` guard to
  handle an out-of-range index.
- Runtime map literals evaluate key and value expressions in order. Later
  entries whose keys evaluate to the same value replace earlier entries.
  A literal starting with `...base` clones the map before applying updates.
  Replacing a key preserves its position in the insertion order.
- Option checks against `none` expose the payload to member access, local
  bindings, interpolation and typed arguments in guarded branches and short-circuit
  expressions. Guarded mutable arrays accept appends and indexed writes,
  and guarded maps accept key assignments.
- A trailing `or` block on a `match` supplies the fallback for its option
  or result subject. The arms can still use the expected enum type for
  shorthand values.
- A standalone call can handle an option or result with an `or` block that
  performs side effects or is empty.
- `if`, `match`, and `or` branches can yield multiple values for unpacking
  into locals or returning as a tuple.

The frontend supports functions with `int`, `u8`, `bool`, `f32`, `f64`, and
`string` values, plus read-only arrays. Strings use a C-compatible
representation. Indexing reads an array element or a string byte and checks
its bounds. String `println` calls libc's `puts` through the C ABI.
V functions accept `&string` references and can read their `.str` and
`.len` members or dereference them. Taking a local string's address moves
its pointer cell into application-owned storage. The existing bytes stay in
place, and later assignments to the binding remain visible through the reference.
Strings can interpolate values with `${expression}`.
Fixed and dynamic arrays, maps, options, tuples, sum types, and recursive
structs share formatting across `print`, `println`, interpolation, and
`.str()`. Structs can supply a custom `str() string` method. Formatting
preserves typed nil struct references and supports nested values and aliases.
Floating-point elements use the default interpolation precision, and string
elements follow C string handling.
`dump(expr)` evaluates the expression once, writes its source location, text,
and formatted value to standard error, and returns the original value.
String interpolation accepts minimum widths such as `${name:10s}` and
`${name:-10}`. With vlib, width uses `utf8_str_visible_length` to count
display cells for combining marks and joined emoji. Standalone builds
without vlib count UTF-8 runes.
Numeric interpolation accepts sign and padding flags such as `${hour:+03}`.
Widths and precisions can be expressions, as in `${value:(width).(places)f}`.
With vlib, default float interpolation uses the builtin `str()` methods.
Fixed precision such as `${value:.3f}` rounds the shortest decimal digits
and preserves trailing zeros. Omitting the type letter trims trailing zeros
and uses exponent notation for very small and large magnitudes. Integers support `:b` and
`:x` for binary and hexadecimal and `:c` for a UTF-8 character.
`:p` formats a reference as an address. Function values display their
signature in print, interpolation, `dump`, and `.str()`.
Interpolated enums use their member names or a custom `str()` method.
Flag enums list the set members. An ordinary enum value without a declared
member is formatted as a decimal integer.
`Enum.from(value)` checks integer values and member names, returning a result.
`Enum.from_string(name)` returns an option.
Interpolated `IError` values use their message and append a positive error code.
`+` and `+=` concatenate strings into one allocation and preserve embedded
NUL bytes when the operand lengths are tracked.
`bytestr()` copies byte arrays into string storage. The application or test
owns these runtime strings until its entry point returns, so ordinary
functions can return them without a garbage collector.

Pass an application directory to compile its V files together. Passing
`main.v` with an explicit `module main` also loads ordinary files from the
same module in that directory. The usual target, define and test file
filters apply. Other non-test file inputs remain standalone. The nearest
`v.mod` defines the root for local imports. An empty `v.mod` marks that root
without declaring a package. Qualified calls and selective imports respect
module visibility. `alias.v` can redirect
an import through `@VMODROOT`, including for nested modules.
`@VMOD_FILE` embeds the contents of the nearest `v.mod` for its source file.
`@VMODROOT` in strings and native build directives uses the declaring
module's nearest manifest, including in dependencies with their own `v.mod`.
`@BACKEND` is `'native'`, including in `$if` equality and inequality checks.
`@VEXEROOT` expands to the discovered V installation root. Constant string
expressions can concatenate it with a relative path.
Before a program or test entry point, CFabric starts each module after its
dependencies, including dependencies imported as `_`. Within each module,
globals receive their default values before runtime constants are evaluated.
Explicit global initializers and `init()` run afterward.
The package named in `v.mod` can keep its own sources in `base_url`, as
VTK does with `lib/`. Package-qualified submodules resolve from the checkout root.
CFabric checks the project root and the importing file's directory before
searching the installed V standard library. If those lookups fail, it
searches the importing directory's ancestors for modules, including sibling
checkouts above the nearest `v.mod`. A `.v.mod.stop` marker prevents searching
above its directory.
It uses `VLIBROOT` if set, then `VROOT/vlib` if `VROOT` is set. By default
it looks beside the first `v` on PATH, following symlinks. It runs `v env VROOT`
for launch scripts and installations without a neighboring `vlib/builtin/builtin.v`.
Imported function declarations are registered up front. Function bodies are
lowered when reached through a call or function value, or required for module
initialization, C exports, or `@[markused]`.
Run `cfabric --help-v` for V frontend options.

Use `-O0` for faster development builds. This skips optional IR passes for V
inputs, including V inputs to `--link`. Generated programs can be larger and
slower. The default pipeline still runs without `-O0` or when a later
optimization flag such as `-O2` overrides it.

Use `-Dname=value` to override a scalar `$d('name', default)` value.
Hosted module loading accepts `.c.v` sources and selects platform-specific
files before falling back to the corresponding `_default` sources.
Architecture suffixes such as `.arm64.v`, `.amd64.v`, `.rv32.v`, `.rv64.v`
and `.wasm32.v` select sources for the target. Compile-time branches accept
`$if wasm32`, `$if rv32` and `$if rv64`. Both RISC-V targets also accept
the longer names `riscv32` and `riscv64`. Wasm modules import host functions
such as `env.puts` and `env.printf` for console output.
A matching declaration in the same file family can override a
portable function. When both an architecture-specific implementation and a
`.c.v` implementation are available, the C implementation takes precedence.
On the host target, active `#include`, `#insert`, and `#define` directives
provide C bindings. A target prefix such as `#include linux <sys/timerfd.h>`
selects the header for the named target. `#insert` copies the contents of a quoted C source or
header into the bridge. Fixed-signature C declarations following a directive in the same
file can call header functions and macros through compiled C wrappers. The V
functions still emit native code directly. Declarations marked `@[c_extern]`
and variadic declarations call separately linked C symbols.

`cbridge_headers.inc` lists standard headers and the names each supplies.
The same table drives the C preamble and declaration lookup. Add a name to
its declaring header so modules that omit that header can still emit a
prototype from V. Project include paths take precedence over table entries.
The bridge indexes macros and declarations once per module, following nested
includes and deduplicating files by canonical path. Explicit system headers
can supply additional platform declarations when the table leaves names
unresolved. Each wrapper then uses one expected O(1) hash lookup. Building
the index still takes time proportional to the input it reads.

Missing C function declarations can resolve from the installed
`vlib/builtin/cfns.c.v`. The lookup selects compile-time branches for the
target. An explicit declaration takes precedence.
`@[noalloc]` and `@[nosuspend]` on C declarations are accepted as metadata.
V functions with suspension contracts still require call graph checks.
A direct C call can pass a local C struct's address to a parameter of the
matching pointer type.
Unsafe code can take the address of a runtime-initialized struct constant
that contains no borrowed arrays.
`import math` resolves through the project's modules and the installed vlib.
When neither provides `math`, the frontend falls back to native definitions
of `sqrtf`, `sqrt`, `abs`, `min`, `max`, and `is_finite`.
Structs support scalar fields, nested structs stored by value, and read-only
array fields, including nested arrays
such as `[][]string` and arrays of structs such as v3d's `[]Keyframe`. Array
elements that are structs use their native layout and can be indexed, sliced,
and iterated over. Struct update literals can copy a base with `...base`
and override named fields. A struct-valued field can use a typed struct literal
as its default. The literal is evaluated in the declaring module whenever
construction omits the field. Struct literals enforce `@[required]` fields,
including those in implicitly constructed nested structs. JSON field
annotations can appear without affecting native layout.
Fixed array assignments copy the elements into the destination, including
when the source is a field of a loop variable. Array slices
borrow the original elements. Local array literals
use the creating frame for storage. A returned flat dynamic array or slice
keeps its backing storage when the caller already owns it, including inside
a returned struct. Callee-owned data is copied into the caller's scope. The caller
releases that storage at function exit after its defers. This also applies
to options, results, and calls through V function values. Mutable arrays
support indexed writes. A `mut` array parameter or slice borrows the caller's
elements, so writes are visible to the caller. Returning recursively nested
array types still needs support.
`for mut` can iterate over the writable array returned by `filter`.
`copy(mut destination, source)` supports overlapping fixed and dynamic array
slices. A string can supply bytes for a `[]u8` destination.
Indexed `insert`, `delete`, and `delete_many` preserve order and leave
existing slices on their original backing storage.
Replacing a struct or option that contains arrays copies its active arrays
into the current function's storage for local targets, or into application
storage when the target is retained or borrowed from another function.
The internal `array` type used by `os.write_file_array` borrows the
backing data of a dynamic array and exposes its length, capacity, and
native element size.
Fixed arrays support `[value, ...]!` literals
and `[N]T` types in fields and parameters. Array literals also accept elements
on separate lines without commas. Fixed array lengths can use
compile-time integer expressions and are part of the type.
The array type table grows on demand as code introduces new element types
and fixed lengths.
Constant fixed arrays support `[N]T{}` and `[N]T{init: value}` when `value`
is a compile-time constant. A string literal's `.bytes()` can initialize a
constant byte array. Interpolated strings and slices of named values can
initialize runtime constants.
Runtime array constructors evaluate `init` once for each element. The `index`
binding is the zero-based position in the array being initialized.
Fixed and dynamic array aliases support brace constructors and preserve
their alias type. Array equality accepts an alias and its underlying type.
Fixed and dynamic float arrays compare elements numerically. Signed zeros
compare equal and NaNs compare unequal. Map keys retain bitwise equality.
References made with array constructors retain their storage until
application exit.
Zero-initialized fixed global arrays provide stable storage for word-sized
values. Their element addresses can be passed through the C ABI.
Dynamic global arrays can start empty and accept appends with `<<` in
applications and tests. The array storage and any collections in the
appended elements live until application exit.
With `<<`, a mutable dynamic array can append one element or every element
of a dynamic array of the same element type, including itself. Appended
dynamic arrays keep independent headers and share the original elements when
their storage lives at least as long as the destination. Fixed array elements
are copied. Explicit `.clone()` calls keep their copies independent. Mutable locals
use the current function's scope. Borrowed mutable parameters and receivers
use the caller's scope for appends and whole dynamic array replacement.
`prepend` inserts one element or a matching dynamic array before the existing
elements. It uses the destination's allocation owner and detaches storage
when shifting would overwrite a slice or an overlapping input.
`filter` returns a dynamic array of the matching elements in their original
order. It accepts a Boolean expression with scoped `it` or a function that
takes one element and returns `bool`. Nested arrays in the result transfer
to the result's allocation owner. The `map`, `filter`, `count`, `any`, and
`all` methods also accept a single named parameter, as in
`values.map(|x| x + offset)`. Nested lambdas can reuse a parameter name
without changing the enclosing binding.
Dereferencing an array reference with `*` yields the array value, including
the underlying array of a named alias such as `strings.Builder`.
Array `.data` exposes the backing pointer. Unsafe code can offset a byte
pointer with `+`, `-`, `+=`, `-=`, `++`, or `--` and call `vmemmove`,
`vmemcpy`, `vmemset`, or `vmemcmp` through the native C ABI.
Arithmetic on typed scalar pointers scales the offset by the pointee size.
Mutable dynamic array headers support bitwise flag updates such as
`values.flags |= .noslices`.
Unsafe `vbytes(len)` wraps a `voidptr` or `&u8` in a byte array without
copying. The caller manages the backing memory. Returning the view or
storing it in a struct preserves the backing pointer. `clone()` copies its
elements into owned storage. A mutable loop can iterate directly over a
cloned or returned array or map. References in those collections still point
to the original records.
Array `.offset` reports the byte distance from the backing buffer's start.
Nested slices accumulate the offset, and a copy into fresh storage resets it.
`clear()` keeps the capacity of an unshared array. It detaches a slice or
an array with existing slices, leaving their backing live in its owning scope.
`trim(n)` preserves capacity for an unshared array and copies the retained
prefix when slices exist. Negative lengths raise a runtime diagnostic.
`first()` and `last()` read the endpoint element with its array element type.
Both panic on an empty array. `typeof` infers the element type of `first()`,
`last()`, `pop()` and `pop_left()` without evaluating the call.
`pop()` returns the last element and shortens a mutable dynamic array.
Existing slices retain their contents when the array detaches. Popping
an empty array raises a runtime diagnostic.
`delete_last()` removes the last element and clears its former slot when
the storage is unique. It preserves any existing slices and rejects an empty
array.
`ensure_cap(n)` reserves at least `n` elements and `grow_cap(n)` reserves at
least the current capacity plus `n`. Both preserve the array length, update
the live header through typed array references, and retain the old
backing for existing views until the allocation owner exits.
`drop(n)` and `pop_left()` advance the data pointer and byte offset while
reducing length and capacity. Unsafe `grow_len(n)` reserves space for the
new length before updating it.
Unsafe code can assign a mutable dynamic array's `.len` within `0..cap`
after initializing any newly visible elements through its backing pointer.
Unsafe `push_many` appends numeric or boolean elements from a pointer.
It handles overlapping storage and grows through the array's allocation owner.
Mutable dynamic array fields in native V structs support `<<` and replacement.
Each field keeps its own header and allocation owner, so growth through a
mutable receiver survives the call and earlier views keep their lengths.
Dynamic array flags support `has`, `set`, and `clear`, including on aliases
such as `strings.Builder`. Growth respects `.nogrow` and slices report
`.is_slice`. Backing storage follows the owning scope even when an array
sets `.noslices`.
Mutable arrays support stable in-place `sort()` and `sort_with_compare()`.
`sorted()` and `sorted_with_compare()` return sorted copies and turn fixed
arrays into dynamic arrays. `sort()` and `sorted()` accept a comparison
expression such as `a.score > b.score` or a boolean comparator lambda.
The `_with_compare` variants accept a function or lambda that takes references
to two elements and returns an integer ordering.
Scalar globals have writable storage. Taking the address of a numeric or
boolean global yields a typed pointer that observes subsequent writes.
Global names are visible across modules. A constant declared in the
referencing module takes precedence over a global from another module.
Global initializers can call generic functions, chain methods and take
addresses of other globals, their fields and fixed array elements.
Globals with option types can start at `none`, including a typed initializer
such as `?&Driver(none)`. A result global such as `__global count !int`
starts at `none` and stores either a successful value or an error.
Global maps can use a typed constructor such as `map[string]Handler{}`.
Reference constants can start at `&Driver(unsafe { nil })`.
Scalar-only structs support value returns into caller-owned storage.
Named unions support scalar, pointer, non-borrowing struct, and inline fixed-array
fields that share storage.
Union literals start with zeroed storage and can initialize one named
field. A union can declare one default field for empty construction.
Passing and returning unions preserves their stored bits.
Packed structs use the declared alignment cap. Fixed array fields with scalar
or struct elements store their elements inline. Arrays use native element
sizes instead of reserving a full word for every scalar.

Use `@[size: N]` on a struct for an exact byte size and `@[offset: N]` on
a field for its byte position. Either can appear alone. Explicit layouts
require a non-empty, non-generic V struct with primitive fields. Offsets
must preserve field order, avoid overlap and respect field alignment
unless the struct is packed. The size must include all fields and be a
multiple of the struct alignment, including any `@[aligned: N]` increase.
Padding changes array stride without adding fields to literals or reflection.
Use fixed-width types for portable layouts. In an explicit layout, `int`
uses 64-bit storage on both supported targets, while `i32` uses four bytes.

`i128` and `u128` occupy 16 bytes with 16-byte alignment. The frontend
supports integer and float casts, addition, subtraction, multiplication, division,
remainder, shifts, bitwise operations, comparisons and map keys.
String conversion and interpolation preserve both words, including
when formatting map keys and values.
Explicit literals of a struct marked `@[noinit]` are allowed in its defining module.
Scalar field defaults can reference typed `C` constants defined in a header.
Construction reads the constant through the same bridge as a direct `C` reference.
Struct pointer types work in globals, function signatures, and struct fields,
including pointers to the containing type. Pointer field defaults can use
`unsafe { nil }`. A bare `nil` default is accepted for `voidptr` and for
pointer fields in `.c.v` files.
Mutable parameters and receivers borrow structs from callers. They can update
individual fields while preserving borrowed array storage.
Mutable map parameters can update values through `for key, mut value in map`
and replace the whole map. Replacement data belongs to the destination's
function scope. Returning a map makes a copy in the caller's scope.
Anonymous embedded structs promote their fields. Explicit promoted fields
override only their part of an embedded default, including nested defaults.
A read-only call can take an embedded struct by value or by reference.
The argument can be the enclosing value or a pointer to it. The compiler
follows nested fields and accounts for earlier fields in the layout.
A sum field can use a concrete variant literal as its default. Field defaults
can also call a static method on an imported type.
The built-in empty `Error`
struct can be embedded and provides default `msg()` and `code()` methods.
Fields declared in a `mut` section can be updated through those borrows.
Named scalar, array, and struct types support explicit conversions and methods.
Dynamic arrays and maps also support methods declared in the module that
defines their element or value type.
Numeric alias casts can initialize compile-time constants.
References to V structs support field reads and read-only method calls.
Explicit reference literals such as `&Item{value: 1}` allocate
application-owned storage. Nested arrays transfer to the same owner so
references returned from a function keep their contents.
Local `@[heap]` structs use application-owned storage and can coerce to a
matching reference while keeping the original receiver.
Type-qualified static methods such as `Time.new(t)` take no receiver
argument. Calls can use the declaring module qualifier or a selective type
import. Generic static methods accept explicit type arguments.
A record alias can call the original static method or use it as a callback.
The alias's own method takes precedence. A bound record type parameter
can call a static method through `T.method(...)`.

Parameters and arguments on separate lines can omit commas. The lexer
distinguishes a function named `match()` from a match expression with a
parenthesized subject. Callback aliases can return a payloadless option.
A single spread can supply both fixed and variadic parameters. For
`f(head int, rest ...int)`, `f(...xs)` takes the first element as `head`
and passes the remaining slice as `rest`. For `f(head []int, rest ...int)`
and a spread of `[][]int`, the first two rows supply `head` and `rest`.
Functions, methods, and callbacks support up to 127 native argument slots,
including receiver and implicit return storage when present.
Comparison methods can define `==` and `<` with two values or two struct
references of the same type. The frontend derives `!=`, `>`, `<=`, and
`>=` from those methods.
Pointers to the same V struct type compare pointee values after checking
for equal addresses and nil. An explicit address of a variable or a
parameter declared as `&T` requests pointer identity. A custom `==`
method takes precedence. Cast both operands to `voidptr` to compare
addresses directly.
Named arrays can be borrowed method receivers. Array references such as
`&[]u8` share the existing buffer. Indexed reads check for nil and enforce
array bounds without requiring an `unsafe` block.
Taking the address of an already borrowed array uses its existing header
for reference comparisons.
An element of an array parameter can be borrowed with `&values[index]`.
The reference follows the lifetime of the caller's backing storage.
An element of a local fixed array can be borrowed as a pointer argument,
including through an explicit pointer cast. The backing stays in the frame.
Taking the address of a scalar local in a hosted application moves its cell
to application-owned storage on first use, so a returned reference remains
valid until the application exits.
Structs with a `next() ?T` method can drive `for` loops. The loop advances a
private copy of the value until `next()` returns `none`.
Struct aliases reuse the original layout and can call methods on the original
type. The frontend accepts `vtk.Cell` as an alias of `render.Cell`.
Arithmetic expressions and compound assignments look up overloaded
`+`, `-`, `*`, `**`, `/`, and `%` methods before converting aliases to their
underlying types. This includes aliases of scalars and arrays. A literal
on the left can use the numeric alias on the right for operator lookup.
Exponentiation associates to the right and binds more tightly than unary
minus. Integer powers use repeated squaring, including in constants.
`typeof` uses the numeric operator's return type. A struct
alias can override an operator inherited from the original struct.
Empty interfaces store a concrete type tag and an inline scalar or pointer.
They work in parameter, return, and option types, and support `is`, `!is`,
and checked `as` expressions. Interfaces with methods accept structs and
enums with matching signatures and dispatch through native function pointers.
Mutable enum methods update the boxed value in its declared backing type.
An interface that requires `str() string` can use V's generated formatting
for structs and scalars. Custom `str` methods take precedence.
Generic interfaces specialize method signatures using their type arguments.
Implementations can use aliases in method parameters and results, including
callbacks returned by a method. When a method returns its own interface in
an option or tuple, the payload layout uses the complete interface size.
An explicit `implements` list on a struct or union checks its fields and
methods against each named interface, including generic specializations.
Converting a generic struct to an interface also specializes methods whose
type parameters are supplied by the receiver.
Converting a struct value to an interface normally copies it into
application-owned storage. Nested managed arrays use the same owner.
An explicit conversion of a mutable local to an interface with mutable
fields keeps those fields connected to the local. Converting a struct
pointer keeps the original receiver and its lifetime.
Interfaces can embed other interfaces and convert to interfaces whose
methods they provide. Converted values keep the concrete receiver.
For `is`, `!is`, `match` and `as` against another interface, the concrete
value determines whether the target's methods and fields are available.
This also works for user-defined errors. A cast such as `item as &HasText`
retains the converted interface header across a function return.
Concrete type tests recognize aliases, including arrays of aliases, while
`type_name()` and method dispatch use the original boxed type.
Mutable methods require a mutable interface receiver. Interface type tests
narrow the checked value in guarded branches and short-circuit expressions.
Methods defined directly on an interface can call through its method table.
Interface fields refer to the corresponding storage in the concrete receiver.
Mutable fields require a mutable implementation field of the same type.
Projecting to an embedded interface preserves these references. Reads through
a typed nil pointer return the field type's default value.
Interface equality compares concrete type tags first, then compares values
of the same type. This also applies to array equality and searches.
Sum types store a tag and the active variant inline. A variant converts to
its sum type at a typed parameter, field, or return, or through an explicit
conversion such as `SeparatorOptions(',')`. An explicit `&Tree(Leaf{42})`
keeps the tagged value alive after the constructing function returns.
A `match` on a local sum value
narrows that local in single-variant arms. Construction and matching require
variant types that the frontend can distinguish, such as `string | Separator`.
`is` and `!is` narrow a checked sum value in guarded branches. If a sum
lists both a type and its alias, `is` and `match` distinguish the two tags.
A checked `as` cast can read the payload through either name.
For a reference to a sum containing an inline struct, `ref is &Item`
can select the inline `Item`. If the sum declares an explicit `&Item`
variant, the test selects that tag instead.
Fields with the same name and type in every variant can be read through the
sum, including through nested sums and promoted struct fields. A mutable
sum can update a common field when every variant uses the same storage
layout for that field.
Generic structs and sum types acquire a layout when used with concrete type
arguments, such as `Pair[string, int]`. A generic sum can contain a type
parameter directly or a variant such as `Some[T]`. Generic aliases such as
`type Transform[T] = fn (T) T` resolve their target with the type arguments
of each specialization. Generic functions accept explicit
type arguments. Inference can use a literal, typed variable, field, array
element, or nested generic call. It can infer element types from dynamic
and fixed array literals and key and value types from map literals.
It also matches a specialized argument against a parameter such as
`Pair[B, A]`, binding the type parameters in their declared positions.
An expected optional result type can determine the type of an untyped
numeric argument when no typed argument fixes the parameter.
Inference also checks parenthesized, arithmetic, comparison, and string
concatenation arguments.
Methods can use the concrete receiver's type arguments and declare
additional ones, as shown in `examples/v/generics_test.v`.
Sum-type constraints such as `[T Number]` limit specialization to the
variants of the named sum, including variants of nested sums. Interface
constraints check the required fields and methods of the concrete type.
Generic `$if` branches can compare bound types and local types with `is`
and `!is`, check type groups such as `$array_dynamic`, and match a
method interface. The `.unaliased_typ` property unwraps aliases while
preserving enum types. The `.pointee_type` property removes one pointer
level in compile-time type tests and matches.
Type-based `$match` accepts a generic type, a variable's type, or a reflected
field type. It compiles the first matching arm and can yield a value.
Value-based `$match` and `$if` can select branches using immutable scalar
literals, reflected names and compile-time strings such as `@MOD`, `@OS`
and `@FN`. A file-scope `$match` registers only the chosen declarations.
Compile-time loops over `T.methods` expose names, attributes, locations,
return types and parameters. `$for param in method.params` visits explicit
parameters in declaration order. The receiver is excluded.
A loop can select methods by name or return type with `$if` and invoke
the current method with `value.$method()`. Generic calls can infer their
argument type from a reflected call. A trailing `...args` can supply
fixed parameters, including numeric parameters parsed from strings.
A runtime `if` arm containing a single reflected call or append can omit
an incompatible specialization when the argument count differs.
Closures can capture method and field bindings. Both `value.$(method)`
and `value.$(method.name)` produce a bound method value.
Compile-time loops over generic or concrete struct fields expose field
names, types, attributes, and embedding. A nested loop can iterate over
`field.typ.variants`. Field, method and enum bindings can be read as
`FieldData`, `FunctionData` and `EnumData` records.
Inside `$for attr in field.attributes`, `$if attr is Schema` selects
a declared `@[attribute]` schema. The selected branch can read its
fields for a marker or single positional argument. Copying `attr`
preserves the original `VAttribute` metadata.
`value.$(field.name)` reads the corresponding member. A mutable receiver
can initialize a reflected field even if the field is normally immutable.
This exception requires the same field declaration as the loop.
`&value.$(field.name)` takes the member's address. A local record with an
addressed field can use application storage so that a returned reference
remains valid. References to fields of borrowed records follow the
referenced record's lifetime.
For a generic numeric type, `T{3}` converts the initializer to `T`.
When `T` resolves to an array, `T{3, 5}` initializes two elements of the
specialized element type. A fixed array requires exactly its declared length.
When `T` resolves to a struct, `T{}` and `?T{}` check required and reference
fields just like concrete literals. A valid `?T{}` yields `none`.
`$zero(T)` applies field defaults without those checks. Returning it as
`?T` wraps the default value in a present option.
`static` locals in unsafe code support scalar constants and nil typed
references. Each generic specialization keeps its own storage.
Static structs with scalar fields and constant defaults also use persistent
storage. Taking their address preserves the same storage across calls.
Options structs use `@[params]` and can receive named fields or defaults.
Calls can omit trailing option arguments, including those before named
`@[params]` fields. Each omitted argument receives a typed `none`.
Named fields can also initialize a parameter of type `?Box` or `?&Box`.
Scalar field defaults can refer to compile-time constants, including
backtick rune literals that fit the field's integer type.
Built-in integer limits such as `max_i64` work in both compile-time and
runtime expressions.
Scalar, array, and struct-valued field defaults can call a function, and
struct-valued defaults can refer to a named constant.
Native struct fields can use keywords as names in declarations, selectors,
initializers, and named arguments.
Array fields can use literals whose elements take the declared field's
element type.
Dynamic array constructors accept `len` and `cap`, including in field
defaults. Returned arrays retain their capacity in caller-owned storage.
Arrays and maps can be cloned into the current function's scope.
Indexed assignment on mutable map bindings inserts missing keys and replaces
existing values. Numeric updates start from the element's default when the
key is absent, and nested collections stored as values use the map's owner.
Assignment, updates, and array appends can traverse map keys, array indices,
and struct fields in one path. A nested field update inserts missing map
entries along the path. Reading an absent key leaves the map unchanged.
Mutable maps support `delete(key)` and `clear()`. Deleting a missing key
leaves the map intact, and deleting an entry preserves the order of the rest.
Local mutable arrays can be reassigned to another array of the same type.
The `compile_time.v` example combines named options, a `$if` branch,
and a conditional trace function.
A `comptime fn` returning `type` can supply an alias target, field
type, parameter type, or return type through `$comptime(function(args))`.
The shorthand `$function(args)` and the older `@[comptime]` spelling
are also accepted. Scalar compile-time functions can compute constants
and enum members using arithmetic, conditionals, local variables,
recursive calls and indexed array arguments. `$comptime(expr)` evaluates
an expression, and `$comptime { ... }` supports local bindings followed by
a final expression. Evaluation shares a step budget across nested calls.
Arguments must be compile-time values. Type functions can select named or
generic types using conditions and calls to other type functions. Return
`struct { ... }` for a fixed layout, or populate a `$struct()` builder with
`add_field(name, type)` while iterating over a compile-time array or integer
range. See `examples/v/comptime_types_test.v`.
Platform conditions and C directives recognize the OS names used by module
file selection, including `dragonfly`, `termux`, and `solaris`. Each
condition evaluates against the compilation target.
Function values can reference named functions, function literals, and
methods. A method value such as `gauge.read` captures the receiver once.
Mapping a method selector such as `numbers.map(it.hex)` produces one
callable per element. Bound string methods retain the receiver length,
including bytes after an embedded NUL.
Value receivers keep a copy. Reference and mutable receivers use the
original storage. Interface method values keep the concrete receiver
and its method, including the offset of an embedded receiver.
An unbound method such as `Gauge.read` or `string.trim_space` takes the
receiver as its first argument. A typed callback reference can retain the
current function value after reassignment. A `voidptr` comparison against
`&callback` uses the address of the variable.
A capturing literal snapshots its variables into application-owned storage.
A `mut` capture can change its private value across calls. Native callback
signatures preserve `mut` parameters and require matching `mut` arguments
at the call site. C callbacks use noncapturing functions. Function-valued
fields can default to noncapturing literals and can be called directly on
the struct. When a function argument or struct field supplies the callback
signature, noncapturing shorthand lambdas such as `|x, y| x + y` and
`|| 42` infer their parameter types and can omit unused trailing parameters.
Variadic V functions and methods receive their final `...T` parameter as an
array. Calls can supply individual elements or forward an array with
`...values`.
Functions can return tuples, including tuple payloads in options and results.
Assignments can unpack those tuples into multiple variables.
Channels support typed handles, `chan T{cap: n}`, blocking sends and receives,
buffered FIFO delivery, and handoffs between threads on unbuffered channels.
Channel members include `cap`, `len`, `closed`, `str()` and `close()`. Receives drain
buffered values after close and can use `or` when no value remains. Local
dynamic arrays sent directly or inside a composite literal can share their
elements with the receiver. CFabric retains the backing in application
storage and copies the header. Synchronize writes with the receiver.
Reclaiming that storage after the receiver is done with it remains open.
A `select` statement handles send and receive arms and polls open channels
when it has an `else` arm. Duration arms use a monotonic clock. A single
blocking receive can wait on an unbuffered channel with or without a
timeout. Blocking sends and multi-channel waits require buffered channels.
`try_push` and `try_pop` report the operation's
`ChanState`. A successful `try_pop` assigns the received value, including
queued values from a closed channel.
On macOS and Linux, a standalone `spawn fn_name(args)` detaches the worker.
Workers can call generic functions, anonymous functions, local callbacks
and callbacks selected from arrays or maps. Each worker receives its own
copy of the callable, including its closure context pointer.
Shared locals, struct fields and parameters use application-owned storage and pthread
read/write locks. Explicit `lock` and `rlock` blocks and expressions acquire
multiple locks in address order and release them on control-flow exits.
Assignments to a shared local also acquire a write lock outside those blocks.
Use explicit locks for reads, method calls and multi-statement updates.
Struct copies preserve shared field identity. Locks accept field selectors.
Arrays of shared values and shared interface conversions are still incomplete.

In expressions, `spawn` produces a typed thread handle. A handle's `.wait()`
returns the worker's value. Waiting on an array of handles joins every
worker in order and collects the values. Optional workers propagate
`none`, and result workers propagate the first error in array order.
Worker stacks default to 8 MiB. Arguments can include channels, strings,
arrays, options, scalars and structs. Returned data is retained in
application storage. Reclaiming it sooner remains open.
`@[no_profile]` excludes functions from profile instrumentation, and
`@[no_trace]` is accepted on functions.
Conditional function attributes such as `@[if debug ?]` omit disabled
direct calls and their argument evaluation while preserving type checks.
The `arguments()` builtin borrows the hosted process argument vector. Slices
such as `arguments()[1..]` keep that backing and allocate no heap storage.
Hosted applications and tests can register `at_exit(fn ())` callbacks.
Callbacks run in reverse registration order before application storage is
released on return from the entry point, or before `exit` exits the process.
Byte methods classify letters, digits, and whitespace independently of the
host locale. The frontend compiles these predicates from the installed
vlib when available and uses its native definitions as a fallback.
A `rune` coerces to `u8` by retaining its low eight bits. Both `rune` and
`u32` use 32-bit storage. Default interpolation prints a Unicode character
for a rune and decimal digits for a `u32`.
Taking `&text[start..]` returns a reference to a string slice with stable
storage. A suffix reuses the terminated bytes. A bounded slice copies
when it needs its own terminator.
When a call has no native implementation, the frontend looks for the
requested function or method in the installed `vlib/builtin` sources selected
for the target. It loads builtin structs, enums, methods, and compile-time
constants as needed. Private declarations are available to builtin code.
Builtin code can call into vlib modules already loaded by the program.
A runtime struct constant can be passed directly to a read-only reference
parameter. The reference uses the application's constant storage, including
the backing of any collection fields.
Constant arrays support element addresses for scalars and structs with
statically initialized fields, including fixed-size arrays. Those elements
use one static allocation per constant, and `.len` reads the recorded length
without building an array. Dynamic array constants with `len` and `init` use
the runtime initializer.
Struct values also coerce to read-only reference parameters. A direct call
can borrow the existing storage for field reads or checked forwarding,
including an explicit `&value` argument.
Calls that might retain the reference use application-owned storage.
Source-backed string methods such as `repeat` and
`to_lower_ascii` receive the receiver's byte length and return a byte length
with string results, including results with embedded NULs.
`ascii_str` and `repeat` preserve raw byte values and their
length, including NUL. `str`, `str_escaped`, `hex`, and `hex_full`
produce the corresponding text representations.
String search returns byte offsets with `index` and `last_index` and also
supports `contains`, `starts_with`, and `ends_with`. `index_after` and
`index_after_` search from a supplied byte offset and return an option
or `-1` for no match, respectively. `contains_u8`, `index_u8`, and
`last_index_u8` search the bytes within the string length, including
embedded NUL bytes. `replace` processes non-overlapping matches and
allocates a single result buffer. `replace_once` replaces the first match
and inserts at the beginning for an empty needle.
String expressions with embedded NUL escapes preserve their length for
local operations, including search and comparison. Carrying these lengths
through ordinary function calls and aggregate storage remains open.
`trim`, `trim_left`, and `trim_right`
use byte matching for ASCII cutsets and rune matching for Unicode cutsets.
The `trim_space` variants strip ASCII whitespace. String suffix slices
reuse the source's terminator. Bounded slices that need a new terminator
copy into application-owned storage.
Clamped array and string slices use `#[start..end]`. Negative bounds count
from the end, and reversed ranges produce an empty slice.
Array equality compares the lengths and elements, including string values
and nested arrays.
`string.split` preserves empty fields and splits into UTF-8 runes when the
delimiter is empty. The parts share a single backing buffer when copying
is needed. `[]string.join` allocates a single result buffer and reuses the
original string for a one-element array.
`string.runes()` decodes Unicode code points and yields U+FFFD for each
malformed byte, using the same UTF-8 validation as `split('')`.
String literals accept `\uHHHH` and `\UHHHHHHHH` for Unicode scalar values.
Rune literals accept single-digit octal escapes such as `\0` and three-digit
byte escapes such as `\000`. A single byte escape gives its unsigned value,
so `\377` and `\xff` both represent rune 255. Multiple byte escapes in a
rune literal must encode one UTF-8 code point. Rune literals retain their
rune type in local variables and match arms. Bytes can be compared with
runes and tested for membership in rune arrays.
`[]rune.string()` encodes to one application-owned UTF-8 buffer and replaces
invalid scalar values with U+FFFD.
`utf32_decode_to_buffer` encodes into a caller-provided byte buffer.
`utf32_to_str_no_malloc` adds a NUL terminator and returns a borrowed string
with its byte count tracked within the current function.
`string.clone()` copies the bytes into application-owned storage and adds a
terminator. The copy can outlive a borrowed source buffer.
The `@[markused]` constant attribute preserves argument initialization even
when the constant is unused.
Structs, type declarations, and functions also accept `@[markused]`. Normal
compilation lays out all concrete types and emits all concrete functions,
including unused ones.
Scalar and array literal constants and integer constant expressions can be
referenced locally or through imports, including from other constants.
Floating-point constant expressions support arithmetic, including reciprocals
of integer shifts such as the constants in `vlib/rand/rand.v`.
Constant maps accept integer and string keys, including entries without commas.
They support indexing, lookup fallback with `or`, `if value := map[key]`
guards, `in`, `!in`, and `.len`.
The current representation uses read-only key and value arrays with linear lookup.
Constant arrays can contain struct literals with compile-time field values.
Arrays of enums can use shorthand members after the first typed element.
Assignments can use shorthand members such as `state = .running` when the
destination's enum type is known.
A constant array can use an explicit type on its first element and infer
that type for the remaining numeric literals.
Integer constant expressions preserve explicit widths and unsigned arithmetic.
Runtime `u32` arithmetic keeps the low 32 bits and uses unsigned division
and right shifts.
They can refer to other compile-time constants, including forward references
and constants imported from another module.
`sizeof(T)` returns a `u32` byte count for native scalars, pointers, and
fixed arrays of those types. On RV32 and i386 DOS, V `int` is 32 bits and
the string descriptor is 12 bytes. RV64 and Wasm use 64-bit integer values
and 24-byte descriptors. Explicit `i32` and C `int` remain 32 bits.
Explicit numeric casts convert `true` to 1 and `false` to 0.
Explicit floating-point to integer casts truncate toward zero. At compile
time, CFabric diagnoses values that exceed the destination integer range.
A constant can be qualified with its own module name. A local or global
variable shadows the module name. When a constant has the same name as
its module, `module.member` selects a module constant before a struct field.
In applications and tests, constant initializers can call V and C functions,
propagate options and results, use an `or` fallback, construct structs and
read their fields. Array and map literals can mix static values with calls,
callbacks and interface casts. Runtime constants initialize once before
their module's `init()`. Collections and structs
containing collections are copied into application-owned storage. Reading
such a constant produces an owned copy in the current function scope.

## C ABI and lifetimes

`fn C.name(...)` declares a C function. Call it as
`C.name(...)` and pass C objects, archives, or shared libraries to the
normal native linker. The accepted C ABI types include `int` or `i32`,
`bool`, `u8`, `u32`, `f32`, `f64`, `uint` (also `usize`), `C.ptrdiff_t`, and pointers
such as `&char`, `&u16`, `&C.dirent`, and `voidptr`. A `voidptr` value
can be assigned or passed to a typed pointer.
Variadic C calls apply the default C argument promotions.
Declarations such as `type C.time_t = i64` supply the scalar representation
of a C typedef. That representation is used in native signatures and casts.
CFabric accepts `@[trusted]` on C declarations, which can be called outside
`unsafe` blocks. `@[ignore_overflow]` uses the native wrapping arithmetic
already provided for integer operations.
Named and inline function types can cross the C interface when their
parameters and results use ABI-compatible scalars, `voidptr`, or `&char`.
Header wrappers preserve those callback signatures with C function pointer
types. Callbacks involving V records, arrays, or strings use the private V
calling convention.
Foreign `struct C.Name` and `@[typedef]` declarations can be used through
opaque pointers. Typed declarations such as `pub const C.memory_order_relaxed i32`
read C macro or enum values through the host bridge when used in V expressions.
`C.errno` can be read and assigned through the host thread's errno location.
On the host target, pthread synchronization types and `C.atomic_uintptr_t`
can also be embedded as opaque storage inside V structs. Their size and
alignment come from the host C headers, and their addresses can be passed
to C.
The host headers also supply the layout and field offsets for
`C.pollfd`, `C.timespec`, `C.timeval`, `C.tm`, `C.winsize`, and `C.stat`.
V can initialize them, store them in arrays, and read fields written by C.
Darwin builds also use the host layout for `C.mach_timebase_info_data_t`.
On macOS and glibc, `&C.termios(value)` can borrow a V struct inside
`unsafe` after checking its field offsets, widths, and alignment against
the host's terminal record.
`@[cinit]` can declare foreign global storage initialized by a C macro,
such as `PTHREAD_MUTEX_INITIALIZER`. V accesses this storage through a
pointer. The host C compiler supplies its layout and initializer.
`#flag` can select C compiler options, library search paths, linker options,
and C or Objective-C source, object, archive, or shared library inputs for a hosted link.
A missing `.o` can use its neighboring `.c` source. `#pkgconfig` uses the
shared CFabric package resolver to supply C and linker flags. It accepts
`--cflags`, `--libs`, and `--static`, and `$pkgconfig('name')` tests package
availability. When running a V app directly, CFabric links and runs a
temporary native executable if the source declares a linker input.

On Apple Silicon, CFabric can write standalone V executables directly when
all referenced imports come from libSystem. Debug builds, C wrappers and
additional native libraries still use the host linker. Use
`--linker=system` to request it explicitly. Executable links can take C
wrappers directly. Object output still combines the V code and its wrappers
into one relocatable object.

Use `--v-cc=cfabric` on arm64 or x64 to compile header wrappers, layout
probes and C source inputs with CFabric's own frontend. Each helper runs
in a separate compiler process so it cannot overwrite the active V IR.
Object builds with wrappers use `ld -r` to combine the objects. The default
`--v-cc=cc` retains host compiler support for platform headers and flags.

With the host driver, CFabric caches compiled C helpers, generated header wrappers and C layout probes
in a private per-user directory under `TMPDIR` (default `/tmp`). Set
`CF_V_CACHE` to an absolute, private
directory to choose a different location or to `0` to disable reuse.
`CF_LINK_TRACE=1` reports cache hits and misses. Entries depend on the input,
target, compiler, flags, working directory and compiler-reported headers,
including SDK headers. CFabric checks file identities, sizes and timestamps
and replaces entries atomically. Use a fresh cache or disable it for builds
that depend on external state invisible to compiler dependency files.

`c'...'` gives a pointer to a static NUL-terminated literal. Opaque native
handles can be paired with their release functions using `defer`.

Use `@[export: 'symbol']` on a V function to publish a C-callable symbol.
The function signature uses the same fixed C ABI types as imports. A
library source can omit `main`. Compile it to an object for a static
archive, or ask CFabric to link it as a shared library.

```v
@[export: 'v_add']
fn add(a int, b int) int {
    return a + b
}
```

```sh
./cfabric -c -o api.o api.v
ar rcs libvapi.a api.o
./cfabric -shared -o libvapi.dylib api.v
```

In C, declare the symbol as `int v_add(int a, int b);` and link against
either library. Use a `.so` suffix for a shared library on Linux.

When compiling V source with `-shared` and no `main`, the native loader runs
module initialization on load. On unload, it runs `at_exit` callbacks and
releases runtime strings and other application-owned storage. Long-lived
libraries can use `unsafe { text.free() }` to release a temporary string
after its last use. Standalone `-c` objects lack these loader hooks.

The [VTK smoke program](../../../examples/v/vtk_smoke.v) uses that path to
render a headless frame. On macOS, point `sdk` at a VTK build directory
containing `libvtk.dylib`.

```sh
./cfabric -o /tmp/vtk-smoke examples/v/vtk_smoke.v "$sdk/libvtk.dylib" "-Wl,-rpath,$sdk"
/tmp/vtk-smoke
```

### Ownership and cleanup

CFabric V uses scoped cleanup for arrays and maps without a garbage collector.
Mutable array bindings keep a stable header. Appends and whole-array
replacement through a mutable parameter use the caller's allocation scope.
Replacing an array copies nested collections before updating the binding.
Earlier slices keep their headers and can still use the old backing storage
until its owner exits, including when `.noslices` is set.

A mutable array operation that needs to grow or replace storage requires an
allocation owner. Appending to a nested array by index or through a mutable
iteration variable uses the enclosing collection's owner and replaces the
element descriptor. Earlier reads keep their original length. Passing such an
array element through a `mut` call still needs an owning mutable header.
Unsafe writes to an option through a reference keep its nested collections in
application storage, since the current pointer ABI carries no allocation
owner for an empty option.

An `array{}` literal provides a zero-initialized untyped header.
`sizeof` measures the native array descriptor. `vmemcpy` and `vmemmove`
recognize pointers to complete array descriptors, as in `strings.Builder.swap`.
Within one allocation scope, the swap exchanges backing pointers. Across
scopes, CFabric copies the backing into the destination's scope so it survives
cleanup of the source. Code that needs to preserve pointer identity across
scopes still needs a native ownership move. Keep descriptor pointers typed
through the copy so CFabric can apply these rules. An untyped scratch header
borrows its backing and is valid only while that backing is live.

Unsafe `string.free()` releases registered string buffers and empties the
receiver's binding when it has storage. Literal and borrowed buffers remain
with their original owners. Aliases of a released string must no longer be
used.

Unsafe `free()` accepts dynamic arrays, including read-only bindings and
typed references. Mutable headers are emptied. Read-only bindings, slices,
external views, and arrays marked `.nofree` keep their headers. The
allocation owner reclaims owned backing storage when its scope exits.
Immediate array reclamation needs a way to prove that no live aliases remain.
Ownership moves and general autofree also remain open.

### Standard-library overrides

A proposed sparse overlay in `src/frontend/v/vlib` would replace individual
files by their vlib-relative paths and load the remaining files from the
installed V library. Apply replacements before platform and architecture
selection. Resolve shipped overrides independently of the caller's working
directory.

Use the overlay for verified library changes that need CFabric's allocation
model. Keep each replacement's upstream revision and license alongside the
reason for the change. Language and C ABI compatibility belong in the
frontend. For example, reference V accepts pointer equality with integer
zero, so `Builder.free` can retain its original null check.

Unsafe `malloc_noscan` calls return raw, caller-owned buffers through the C
allocator. `memdup` and `memdup_noscan` copy bytes into a buffer with the same ownership
rules. Tracking survives conversion between `voidptr` and `&u8`, so a string
can adopt the exact allocation. V's unsafe `free` releases caller-owned
buffers and checks adoption where the allocation is tracked. C clients can
release unadopted buffers with `free`. Indexing an
`&u8` for reads or writes requires `unsafe` and uses raw pointer offsets.
Allocation failures reported by installed builtin code use CFabric's native
panic path and format their diagnostic without allocating a V string.
`vstring` scans for the first NUL and respects the allocation size when it
is known. Both `vstring` and `vstring_with_len` can adopt a known `malloc_noscan` buffer within the
allocating function. It reuses that buffer when the requested length ends at
its terminator. For borrowed pointers and chained `.clone()` calls it copies
the requested bytes into application-owned storage. The caller retains the
original allocation in those cases.
`tos(ptr, len)` reuses a known NUL-terminated buffer. It adopts a tracked
`malloc_noscan` buffer or borrows a known byte-array buffer. When it cannot
verify the terminator within the buffer, it copies the supplied byte range
and adds a terminator. Keep borrowed input live and terminated during use.

## v3d integration

The Vec3 probe compiles the original `lib/v3d/vector.v` and resolves the
repository's `v3d/alias.v` through the local module loader. It exercises
vector arithmetic, dot and cross products, length, and normalization.

```sh
python3 tests/frontends/v/test_v.py --v3d ~/prg/v3d
```

The complete renderer also needs standard-library imports, writable
fields and arrays, reference receivers, option and result values, and
generic presenter functions.

## VTK desktop integration

From the VTK checkout, `cfabric app/clock.v` builds and runs the Clock app
with the installed V standard library on macOS ARM64. Its
`cfabric app/clock.v --app-info` output matches reference V. A terminal
smoke test renders the clock face and date and exits on Ctrl-Q.

On the same host, `cfabric app/manpages.v` builds and runs with the installed
standard library. A terminal test indexes a manual page from a temporary
`MANPATH`, renders the catalog entry received from a worker, and exits
on Ctrl-C. `cfabric app/word.v` builds and renders the Untitled document.
`cfabric app/irc.v` links against the installed mbedTLS and renders the IRC
window in a terminal smoke test.

From the VTK checkout, `cfabric app/desktop.v` builds and runs on macOS ARM64
with `v` on PATH. CFabric discovers the standard library and resolves C
headers and libraries from the source directives. The terminal smoke test
renders the desktop bar, opens Start, and exits through Quit.
`cfabric app/desktop.v --app-info` matches reference V.
On macOS ARM64, compilation accepts the poll helper header in `vlib/os/fd.c.v`
and the unsigned 16-bit `C.mkfifo` parameter in `vlib/os/fifo_nix.c.v`.
`FileBufferMode` resolves its C enum values through the host's standard headers,
`os.args` accepts its `@[markused]` attribute, and `C.sysconf` accepts its
`i64` return type. The frontend accepts `@[noinit]` on `os.Pipe`, the
eleven-argument `@[c_extern]` binding for `v_os_posix_spawn`, and the
instrumentation and conditional function attributes on the process and race
helpers. Compilation accepts the signal macro and callback in
`vlib/os/signal.c.v`, the `-lpthread` linker flag, and the scalar global
initializer in `vlib/os/signal_darwin.c.v`. It accepts the
`project_manifest` declaration in VTK's `lib/app_info.v`. A fixture covers
its call-and-fallback form. Compilation also accepts the unsigned shift in
`duration_parse_limit` in `vlib/time/duration_parse.v` and the generic
`ConcurrentShard[K, V]` declaration in `vlib/sync/concurrent_map.v`.
Compilation accepts `#insert`, `C.ptrdiff_t` bindings, and typed C constant
declarations in `vlib/sync/stdatomic/1.declarations.c.v` and the
`union DataConversion` declaration in `vlib/sync/tls.v`. It also accepts
the `u32(4294967295)` initializer in `vlib/sync/channels.c.v` and the
`@[noreturn]` declarations in `vlib/sync/sync.c.v`. CFabric also accepts
`@[trusted]` on the Darwin pthread binding and `@[ignore_overflow]` in
`vlib/sync/waitgroup.c.v`. It accepts the fixed-array constants `long_days`
and `month_days` and resolves the dependencies among the integer constants
in `vlib/time/time.v`, and accepts `@[markused]` on the `Time` struct.
It evaluates `sizeof(int)` in the `int_size` initializer in
`vlib/strconv/atoi.v` and accepts the sum-type declarations in
`vlib/strconv/format_thousands.v`. It also accepts floating-point literal
casts to `u64` in `vlib/strconv/tables.v` and infers `u8` for the elements
of the constant tables in `vlib/math/bits/bits.v`. The lexer scans multiline
interpolation in `vlib/time/parse.c.v`, and the frontend accepts the C type
alias `type C.time_t = i64` in `vlib/time/time.c.v` and the C call
`C.mach_absolute_time()` in a constant initializer in
`vlib/time/time_darwin.c.v`. It accepts the `&ZoneinfoLoaderNode` global
pointer type in `vlib/time/zoneinfo.c.v` and folds the `zoneinfo_vroot_zip`
initializer and the `@[cinit]` mutex declaration in
`vlib/time/zoneinfo_files_nix.c.v`. It parses the comma-free constant table in
`vlib/encoding/utf8/utf8_tables.v` and VTK's `ControlContext` interface.
It accepts the `@[markused]` function in `vlib/json2/attr_utils.v` and
the interfaces with methods in `vlib/json2/custom.v`. The record registry grows
in blocks and holds the types required by `vlib/json2/decode.v`. Record field
storage grows as needed, including for VTK's `Ctl` declaration. It parses
the `unicode_transform_escapes` constant map in `vlib/json2/scanner.v` and
the constant arrays of `RuneRange` in VTK's `lib/emoji_data.v`. The terminal
setup strings in `lib/presenter.v` use two-digit `\xHH` byte escapes.
That file's `active_driver` uses a global optional pointer.
It accepts the `u16`-backed enum in `vlib/encoding/csv` and resolves the
socket types and address families in `vlib/net/aasocket.c.v` from the host
headers. It accepts the fixed-array initializers in `vlib/net/address.c.v` and
the packed structures and union used by the Darwin socket address declarations.
It also parses the socket-option enum tables in `vlib/net/socket_options.c.v`.
It accepts the mbedTLS `$d` defaults and VTK's `title_prefix` initializer,
which concatenates a field from an app metadata constant with a suffix.
The SHA-256 constant table in `vlib/crypto/sha256/sha256block_generic.v`
uses the default 64-bit `int` on hosted targets.
The zoneinfo loader callback can return `![]u8`. In v3d, `examples/cube/main.v`
passes the `cube_faces()` array return declaration and the tuple return types
in `vlib/strings/cut.v`. It reaches the mutable string builder.
The frontend accepts the `chan Time` and `chan bool` fields in `time.Ticker`.
The host layout accepts `sync.Mutex` and the atomic fields in `sync.Channel`.
It also accepts `sync.Channel.close_err` with an `IError` default of `none`.
The fixed byte arrays in the Base64 datablock unions share storage with the
corresponding integer fields.
VTK's terminal backend uses C types and constants from system headers.

## Compiling Vinix

CFabric compiles the [Vinix](https://github.com/vinixorg/vinix) kernel
(x86-64) to a relocatable object. This section is the working handoff
for that effort: exact commands, verified state, caveats, and the
remaining steps toward a bootable image.

### Setup

- CFabric worktree: branch `vinix-build` in
  `/root/git/cfabric-vinix-build` (the `/root/git/cfabric` checkout is
  `main`; keep the two in sync by rebasing `vinix-build` onto
  `origin/main` and pushing `vinix-build:main`).
- Vinix checkout: `/root/git/vinix`, kept pristine — do not modify
  Vinix sources; fixes belong in CFabric. (Only untracked
  `build-tools/` bootstrap artifacts are expected.)
- Pinned native V 0.5.2 lives at
  `/root/git/vinix/build-tools/v-kernel/v` (baseline compiler and
  `VROOT` for vlib).
- Rebuild CFabric in the worktree with `make -j32 cfabric`. Note:
  shell commands without an explicit workdir run in
  `/root/git/cfabric`, not the `vinix-build` worktree — always pass
  the workdir or absolute paths.

### Native baseline (for comparison)

- `make -C kernel obj/blob.c.o` with the pinned V transpiles the
  kernel to a ~14 MiB `blob.c`; the exact kernel clang flags compile
  it to a ~30 MiB object.
- Use the Makefile-filtered tree `kernel/obj/vsrc` as the CFabric
  entry point, not `kernel/` directly: the unfiltered tree pulls in
  files the native build excludes for x86-64 (e.g.
  `syscall/common.v`, which then duplicates definitions).
- The pristine native full build currently fails at link time with
  undefined `dev__serial__panic_out` (upstream bug in
  `kernel/lib/stack_diagnostics_amd64.v`; the real symbol is
  `serial__panic_out`). Reported, not patched — Vinix stays pristine.

### CFabric compile command

```sh
VROOT=/path/to/vinix/build-tools/v-kernel ./cfabric --lang=v -c -o vinix.o \
    -I vinix/kernel/c -I vinix/kernel/c/lwip/include \
    -I vinix/kernel/freestnd-c-hdrs -I vinix/kernel \
    vinix/kernel/obj/vsrc
```

Verified result: exit 0, a ~13 MiB x86-64 relocatable object with
~9,800 symbols, vs the native object's 194 undefined symbols
(CFabric: 205; the extras are mostly ordinary C symbols supplied by
Vinix C objects at link time). This exercises x86-64
`asm volatile amd64 { … }` blocks (register, memory and flags
operands, `rip`-relative operands, numeric and named labels),
freestanding C header bridges, and by-value C struct arguments and
exports (eightbyte expansion).

### Caveats and known gaps

- **Not bootable yet.** Scope so far is the kernel object only. A
  bootable image still needs: linking the CFabric object with the
  Vinix C objects under the kernel linker script, packaging the
  Limine ISO, and a QEMU boot test comparing serial output with the
  native build.
- **V-mangled aliases missing.** Vinix C code references a few V
  functions directly by their V-mangled names; CFabric emits cores
  under generated names, so these are undefined in the object:
  `event__trigger`, `krandom__fill`, `time__monotonic_ns`. Emit
  mangled-name aliases for pub functions (or at least for these) so
  the final link can resolve them. Three `.Lcf_v_*` local labels
  also leak as undefined; check whether they are genuinely
  unreferenced at link time.
- **Layout probe noise.** Probing `struct ip4_addr_p` fails
  (incomplete type in the probe TU) and falls back to an opaque
  record; harmless but noisy in logs.
- **Remaining language gaps** (from per-module sweeps): by-value
  foreign *results* (struct returns), `u128` foreign parameters,
  and remaining asm instruction coverage. `LINUXKPI=1` fixtures and
  non-x86-64 targets are out of scope for this effort.
- **No KVM on the dev host.** Privileged instructions (`mov cr0`,
  `invept`, VMX) fault in ring 3 — verify those by object
  disassembly, not execution.
- **Never use `-o /dev/null`** for CFabric sweeps: output staging
  under `/dev` (small tmpfs) spuriously fails compiles.

### Regression testing

- `tests/frontends/v/test_v.py` stops at the first failure, and
  several tests fail on this host at the parent commit too
  (`test_examples`, `test_modules`,
  `test_global_array_storage`, `test_constant_initialization`, plus
  a batch of comptime/upstream-runner cases). Always baseline
  against the parent commit (e.g. a separate worktree at the
  pre-change commit) before treating a failure as a regression.
- Run individual test functions by importing the module and calling
  them directly; the C-bridge set that must stay green includes
  `test_c_headers`, `test_c_callbacks`, `test_c_exports`,
  `test_c_imports`, `test_c_record_storage`,
  `test_c_global_initializers`, `test_scalar_global_storage`,
  `test_c_extern_globals_and_renames`, and `test_mutable_maps`.
- Re-run the Vinix compile command above after any V-frontend
  change; it is the fastest whole-program regression check.

### Relevant code

- `src/frontend/v/v.c` — parsing, coercion, assignments, address
  paths, asm statements, foreign ABI.
- `src/frontend/v/declarations.inc`, `constants.inc`,
  `module.c` — declaration registration, constant folding, module
  loading and limits.
- `src/frontend/v/cbridge.c` — layout/integer probes, textual
  header-scan fallback, bridge TU generation (freestanding-safe
  preamble, extern declarations for V-only `fn C.` functions).
- `src/frontend/assembly.c` — x86-64 asm encoder
  (`cf_x64_asm_encode`), shared with C inline asm.

## Upstream tests

Large V programs lower completed functions in batches so they can exceed
the 16-bit IR node limit across the program. Individual functions and
builds that request whole-program function collection still use the
existing IR limit. Standalone ARM64 and x86-64 object emission grows its code
buffer to fit larger applications such as VTK Desktop.

Run the upstream language tests from a V source checkout.

```sh
make test-v-upstream VROOT=/path/to/v
```

The runner discovers test files under `vlib/v/tests` and runs each eligible
file through CFabric using that checkout's vlib. It reports tests for other
platforms, unsupported suffixes, and unsupported `// vtest` directives as skips.
The summary gives the percentage of files that passed among executed files
and among all discovered files. Timeouts count as executed. Skips count
only in the second percentage.
It checks host and tool conditions, translates `-d` defines to `-D`, and
disables the C object cache for `-nocache`. Tests requesting globals or
`-gc none` use the native defaults. Tests marked for retry run once.
The runner sets `CF_V_WARNINGS=error` for `-W` and `CF_V_WARNINGS=off`
for `-w`. These settings affect warnings emitted by CFabric's V frontend.
Set `V_TEST_JOBS` to run multiple files concurrently. The default is one
because some upstream tests share temporary paths.
The target finishes the suite and exits with
an error if any file fails or times out. Set `V_TEST_TIMEOUT` to change the
15-second per-file timeout or `V_TEST_REPORT` to change the report path
(`build/v-upstream.jsonl` by default).

`make test-v` runs the CFabric regression suite. The optional curated
checks compare stdout for individual upstream files. V combined some of
these files before adding the anonymous return and explicit layout tests.
Repeat `--vroot` to search for each test source in order. The first matching
file must pass. A missing file, compilation failure or output mismatch
fails the run. Set `VROOT` and `VLIBROOT` separately to choose the library.

For example, use the original fixtures from V `3845720b31` and the newer
fixtures and library from V `0ec6ccb98a`.

```sh
VROOT=/path/to/new VLIBROOT=/path/to/new/vlib \
    python3 tests/frontends/v/test_v.py --vroot /path/to/old --vroot /path/to/new
```

The full `test-v-upstream` target always uses a single checkout for both
the suite and the library. Upstream's broader suite also covers vlib,
compiler diagnostics, and tooling.
[V test suite guide](https://github.com/vlang/v/blob/master/TESTS.md)

## Next milestones

1. **Control flow and concurrency.** Extend mutable option handling and
   smart casts in nested matches. Support unbuffered handoffs across
   multiple select arms and preserve the original lock when converting
   shared structs to shared interfaces. Cover each change with upstream
   tests.
2. **C interoperability.** By-value structs already expand across the
   C ABI for foreign parameters and exports; extend that to results
   and richer callback signatures, and emit V-mangled aliases for
   functions that C code references directly (see "Compiling Vinix").
3. **V strings and data.** Improve slice aliasing and array ownership
   across calls. Extend constant initializers and interpolation formats.
   Keep conversions to C strings and pointers explicit.
4. **Library code.** Grow the supported standard-library surface as the
   requisite language features land.
