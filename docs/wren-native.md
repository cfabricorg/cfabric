# Native Wren (`--lang=wren-native`)

CFabric now has three Wren profiles:

| Profile | Selection | Semantics | Output |
| :--- | :--- | :--- | :--- |
| **MicroWren** | `.wren` / `--lang=wren` | Static closed-world subset, value-semantics structs | Native, JIT and scalar Verilog/HLS |
| **Hosted Wren** | `--lang=wrenvm` | Complete Wren on the pinned upstream VM | Direct host run (semantic oracle/fallback) |
| **Native Wren** | `--lang=wren-native` | Closed-world dynamic Wren slice with boxed values and heap objects | Native direct JIT, `-o` executable, `-c` object |

The native profile is the native-code tier for real Wren semantics: numbers
are doubles, instances have reference identity, `toString` is honoured by
`System.print`, and dispatch is dynamic across class values. It lowers to C99
that is compiled through CFabric's ordinary C pipeline, so it works with the
direct JIT, hosted executable and native object output. It does not invent a
second backend.

```sh
make
./cfabric --lang=wren-native script.wren
./cfabric --lang=wren-native -o script script.wren
```

`--verilog`, `--wasm`, `--jvm` and other non-native output modes are rejected:
the static/HLS profile is MicroWren. The native profile targets hosted native
runs, native objects and supported hosted executable targets.

## Accepted slice

```wren
class Counter {
  construct new(start) {
    _n = start
  }
  add(x) {
    _n = _n + x
  }
  value { _n }
  toString { "counter" }
}

var c = Counter.new(1)
c.add(2)
var d = c
d.add(10)
System.print(c.value)   // 13: shared reference semantics
System.print(d)         // counter (uses toString)
System.print(7 / 2)     // 3.5: all numbers are doubles
```

Supported:

- Classes, scalar instance fields, constructors, getters (expression- or
  statement-bodied), instance/static methods, overloading by arity, `this`,
  private `_field` access. Bare lowercase getters, methods and setters resolve
  through the implicit receiver, matching upstream Wren. Classes may also be
  declared inside blocks, methods and closures as locally scoped class
  bindings; nested classes keep their own instance/static fields, `this`,
  implicit-receiver scope, and method loop diagnostics.
- Single inheritance (`class Sub is Base`): subclass fields are laid out after
  inherited fields, instance method/getter lookup walks the parent chain, while
  static methods and constructors are not inherited. `super(...)`,
  `super.method(...)`, `super.getter`, and bare `super` are supported
  (bare `super` in a static method evaluates to the class value).
- Property setters (`name=(value) { ... }`); `obj.name = value` dispatches the
  setter and evaluates to the setter's return value.
- Operator methods for `+ - * / % < <= > >= == !=` and prefix `-`/`!`, with a
  numeric fast path first and object operator dispatch for non-primitives.
- Single-line expression-bodied methods (`f(x) { expr }`) return `expr`, as in
  Wren; multiline method and getter bodies use explicit `return`. Getters with
  multiple statements are also supported. `var x` without an initializer
  defaults to `null`, and a leading shebang line is ignored.
- First-class class values in variables (`var cls = Counter`,
  `cls.new(...)`); constructor/static/instance dispatch is resolved at runtime.
- Module-level `var` variables in top-level code, plus runtime module slots for
  classes and imports. Top-level `return` (with an optional value) ends module
  initialization early, matching upstream Wren. Non-lowercase module variables
  (including classes and imported names) are also visible directly inside
  methods; lowercase bare names inside methods resolve as implicit
  getters/methods on `this`, matching upstream Wren. Lowercase module variables
  referenced before their declaration (including their own initializer) are
  rejected with Wren's forward-reference diagnostic; class declarations assign
  their module slot when the statement executes, so reading a class before its
  definition observes `null` and class names can be reassigned.
- Compile-time module loading and runtime module semantics: `import "./path"`
  or a bare module name resolved beside the importer, optionally followed by
  `for Name [as Alias], ...`. Imports inside blocks/methods create scoped local
  bindings while still loading the module lazily once. Module bodies are
  embedded in one native program but keep top-level statement order and execute
  lazily on first import. Each
  module initializes once (re-entry during a cycle is skipped), and an import
  statement copies the source module's current variable/class value into a
  distinct importer slot; later assignments in either module do not mutate the
  other. Class definitions also validate the runtime superclass slot, so a
  cyclic import that observes `null` where a superclass should be fails with
  hosted Wren's "cannot inherit from a non-class object" runtime error. Cyclic
  imports, repeated imports, aliases, imported inheritance and duplicate /
  missing names behave like hosted Wren, and duplicate internal names are
  isolated by unique class, method, closure and local IDs.
- Optional built-in module `random`: `import "random" for Random` provides the
  hosted Wren `Random` API (`new()`, seeded `new(number)`, sequence-seeded
  `new(Sequence)`, `seed_`, `float`, `int`, `sample`, `shuffle`), backed by the
  same WELL512a PRNG and libc `srand`/`rand` seeding paths as upstream. The
  module source comes from the vendored Wren optional module and its foreign
  primitives lower to native runtime helpers.
- Optional built-in module `meta`: `import "meta" for Meta` provides upstream
  `Meta.eval(source)`, `Meta.compile(source)`, `Meta.compileExpression(source)`
  and `Meta.getModuleVariables(module)`. Runtime-compiled source is compiled by
  an embedded Wren lexer/parser/checker, then lowered into a compact stack
  bytecode program (`RBcProto`: constants, variable/field/property/index ops,
  calls, closures, environment scopes, loops, classes and returns) executed by
  a rooted bytecode interpreter over the same `WrnVal`/`WrnObj` heap, class
  tables, method dispatch, inline caches, collections, fibers and GC roots as
  compiled code; the old tree-walk AST execution path has been removed. It covers
  the native slice: expressions and statements, locals/module variables,
  closures/upvalues, control flow, lists/maps/ranges, operators, subscripts,
  classes with fields/static fields/inheritance/`super`, constructors and
  overloaded methods. `Meta.compile` returns a normal callable `Fn` closure
  (`.call()`, arity, printing and passing into compiled or runtime code all
  work); `Meta.compileExpression` returns an expression closure. Source
  compiles in the caller module's context, so module variables/classes are
  read and assigned directly, top-level `var`/`class` declarations add
  persistent module slots visible to later evaluations and
  `getModuleVariables`, and dynamic classes can inherit compiled or dynamically
  created classes. Compile diagnostics use the hosted `[module line N] Error
  at ...` form when `printErrors` is enabled; `Meta.compile*` returns `null`
  on failure while `Meta.eval` aborts with `Could not compile source code.`;
  wrong argument types and unknown modules abort through `Fiber.abort` with
  upstream messages. `getModuleVariables` returns the upstream core variable
  names followed by the module's variables/classes/imports in compile order
  plus runtime-added names.
- `if`/`else`, `while`, inclusive `for (i in a..b)`, exclusive
  `for (i in a...b)`, `break`, `continue`, `return`. `for` also accepts custom
  iterables implementing `iterate(_)`/`iteratorValue(_)`. Conditions follow
  Wren truthiness: only `false` and `null` are falsey.
- Arithmetic (`+ - * / %`), comparisons (`== != < <= > >=`), logical
  `! && ||`, ternary `?:`, unary `-`, string concatenation with `+`. Logical
  operators, `!`, `?:`, `if` and `while` follow Wren truthiness (only
  `false`/`null` are falsey) and `&&`/`||` evaluate to their operands.
- Booleans, `null`, strings, doubles; `System.print` / `System.write`.
  String literals support multiline text, `"""raw"""` strings, `\xHH`,
  `\uHHHH`/`\UHHHHHHHH` Unicode escapes, and embedded NUL/raw bytes with
  explicit lengths.
- Custom `toString` getters used by printing objects and string interpolation;
  a static `toString` is used when printing a class value.
- Wren validation limits: 16 method/subscript parameters, 64-character method,
  variable and class names (reported on every offending declaration), 255
  fields per class including inherited fields (`Class 'X' may not have more
  than 255 fields, including inherited ones.` at class definition), 65,536
  unique constants per function, 8 interpolation nesting levels, and Wren's
  `Too much code to jump over.` jump-distance diagnostic for oversized
  `if`/`while`/`for` bodies; duplicate/static constructor diagnostics,
  semicolon rejection, and operator `is(_)` dispatch.
- Class and method attributes: `#!name`, `#!name = literal`,
  `#!group(key = literal, ...)` and compile-only `#name` directives, exposed
  through `Class.attributes.self` and `Class.attributes.methods` with Wren's
  grouped-map, duplicate-key list, and method-signature semantics.
- String interpolation `%(expr)` in native mode, lowered to concatenation with
  dynamic `toString` dispatch; nested interpolation, nested parentheses, quoted
  expressions, comments and `\%` escapes are supported.
- GC-managed lists and maps: literals `[...]` / `{key: value}`, indexing and
  indexed assignment (`xs[i]`, `m[k] = v`), `for (x in list)` iteration,
  `List.add(_)` / `count`, and `Map.containsKey(_)` / `count`. Map keys support
  numbers, strings, booleans, `null` and identity; map order is insertion order.
- Fibers: `Fiber.new {|arg| ... }` (zero or one parameter), `Fiber.yield(value)`
  / `Fiber.yield()`, `Fiber.current`, `Fiber.suspend()`, `fiber.call(...)`,
  `fiber.try(...)`, `fiber.transfer(...)`, `fiber.transferError(_)`,
  `fiber.isDone`, `fiber.error`, and `instance of Fiber` printing. Yielded,
  transferred, resumed and completion values follow hosted Wren, including
  direct/indirect re-entry errors, aborted/finished fiber checks, root-fiber
  restrictions, transfer chains that stop cleanly when an uncalled fiber
  completes, and `try` catching errors returned through a nested call or
  transfer chain while intermediate fibers are marked aborted. `Fiber.abort`
  accepts arbitrary error values (`null` does not abort); uncaught errors keep
  Wren's `[error object]` representation. `Fiber.yield` from the root fiber and
  `Fiber.suspend` stop the program cleanly (exit 0), matching upstream.
- Closures and upvalues: `Fn.new {|params| ... }` creates a closure; `f.call(...)`
  invokes it (up to 16 arguments, matching Wren's `Fn.call` arities) and
  `f.arity` reports its parameter count. Method calls accept a trailing block
  argument (`obj.m(a) {|x| ... }` or `obj.m {|x| ... }`), which is passed as the
  final argument. Captured locals are shared by reference (including mutable
  counters and loop variables, which get a fresh binding per iteration), and
  closures inside methods capture the receiver so `this`, fields and bare
  method calls continue to work. Closures print and stringify as `<fn>`, and
  `Fn.new(existingFn)` returns the existing closure.
- Collection methods and lazy sequences: `Sequence` `all`, `any`, `contains`,
  `count`/`count(_)`, `each`, `isEmpty`, `map`, `where`, `take`, `skip`,
  `reduce` (seeded and unseeded), `join`, `toList`, and manual
  `iterate`/`iteratorValue`; lazy `MapSequence`, `WhereSequence`,
  `TakeSequence` and `SkipSequence` values (including `is` checks); `List`
  `addAll`, `insert`, `removeAt`, `remove`, `indexOf`, `swap`, `clear`, `sort`,
  `toString`, `+` and `*`; `Map` `keys`, `values`, `remove`, `clear` and
  `MapEntry` iteration; `MapKeySequence`/`MapValueSequence`.
- `String` as a UTF-8 `Sequence` and string API: byte-offset `str[i]`
  indexing (-negative indexes count from the end) returns the decoded code-point
  string or a raw one-byte string for an invalid/continuation byte, and
  `str[range]` slices with inclusive/exclusive, negative, ascending/descending
  and empty range semantics matching upstream Wren. `count` counts code points,
  iteration yields code-point strings, and `bytes` / `codePoints` return lazy
  `StringByteSequence` / `StringCodePointSequence` values (indexable, countable,
  iterable and usable with every `Sequence` method). Methods: `contains(_)`,
  `startsWith(_)`, `endsWith(_)`, `indexOf(_)`, `indexOf(_,_)`, `split(_)`,
  `replace(_,_)`, `trim()`, `trim(_)`, `trimStart()`, `trimStart(_)`,
  `trimEnd()`, `trimEnd(_)`, `*(count)`, `+(other)`, `toString`;
  static `String.fromCodePoint(_)` and `String.fromByte(_)`.
- `List` range slicing `xs[from..to]` / `xs[from...to]` returns a new list with
  the shared Wren range normalization (negative bounds, inclusive/exclusive
  ends, descending steps, empty ranges and matching bounds diagnostics), plus
  negative-index access/assignment and `insert`/`removeAt`/`swap`. Static
  `List.new()`, `List.filled(_,_)` and `Map.new()` constructors are available.
- Static fields `__name`: per-class lexical storage, initialized to `null`,
  shared across all instances and static/instance methods of that class, and
  captured naturally by closures created inside the class. A subclass method
  using the same name gets its own class-scoped field; inherited methods keep
  accessing the defining class's field.
- Fiber errors and unwinding: runtime failures and `Fiber.abort(error)` raise
  a value through `Fiber.try`/`transferError`/caller chains; uncaught errors
  print the supplied string (or `[error object]` for non-string values) with
  the originating source line and exit 70.
- First-class ranges `a..b` / `a...b` backed by GC-managed `Range` values:
  `from`, `to`, `min`, `max`, `isInclusive`, `contains(_)`, `count`,
  `toString`/interpolation, value equality/hash for map keys, ascending or
  descending `for` iteration, and fractional endpoints. `Range` participates in
  `is` as a `Sequence` and `Object`.
- Numeric bitwise/shift operators `&`, `|`, `^`, `<<`, `>>`, `~` with Wren's
  32-bit unsigned semantics and shift-count masking, plus user operator-method
  dispatch for non-number receivers.
- Subscript methods `[index] { ... }` and `[index] = (value) { ... }`
  (including multiple indices, static and inherited subscript methods).
  Indexed access and assignment on user instances dispatch through those
  methods; assignment expressions evaluate to the setter's return value.
  Built-in `List`/`Map` indexing keeps its fast path.
- Type tests `value is Type` over built-in classes (`Object`, `Class`,
  `Sequence`, `Num`, `String`, `Bool`, `Null`, `List`, `Map`, `Range`, `Fn`,
  `Fiber`, `System`), user classes and inheritance chains. The right operand is
  evaluated as a class value and a non-class right operand is a runtime error.
  Built-in class names are usable as first-class class values (`var c = Num`).
- Primitive built-ins dispatched at runtime: number getters `abs`, `floor`,
  `ceil`, `round`, `truncate`, `sign`, `isInteger`, `isInfinity`, `isNan` and
  `toString`; `toString` on booleans and `null`; the complete core `String` API
  and `List`/`Map` constructors listed above.
- Assignment and compound assignment (`+= -= *= /= %=`) are accepted as
  convenience extensions. Native parsing follows upstream Wren's newline
  grammar: statements and class methods are newline-terminated, expression
  blocks are single-line or newline-delimited, and line breaks are accepted
  after operators, assignment `=`, commas, opening delimiters, `?`/`:`, and
  before `.`/closing delimiters where Wren allows them. Conditional `?:`
  then-branches and map literal keys follow upstream precedence, and local
  slots are validated against Wren's 255-local active limit while disjoint
  block scopes may reuse slots. Fields inside a `foreign class` are rejected
  with Wren-compatible diagnostics.

Explicitly outside this slice:

- Runtime loading/import of modules not known at compile time and
  user-defined foreign classes/methods. The built-in `random` and `meta`
  modules are the supported optional modules; arbitrary `foreign` declarations
  are rejected by name resolution. The `Fn` class is supported through
  `Fn.new` closure creation and closure values/calls; it is not otherwise a
  first-class class object.
- Underscore-prefixed member access (for example upstream's internal
  `String.byteCount_`/`String.byteAt_` primitives) remains reserved by the
  native slice: `_` names are treated as class-private fields/methods.
- Full mid-frame deoptimization of arbitrary optimized boxed code. Numeric
  fast methods fall back to their compact bytecode prototypes, but other
  compiled code is not relocated/resumed mid-frame; incompatible runtime
  values raise Wren-style runtime diagnostics with a source line stack frame
  and exit code 70.
- Verilog/HLS generation. Use MicroWren for synthesizable programs.

## Runtime, GC and dispatch

The generated program pairs a Wren-specific translation unit with the shared
CORE groups its program needs (GC always, plus fiber, ordered-map, UTF-8/string
and inline-cache units as selected by the generated feature flags, and the
`CF_RT_GROUP_WREN` aux sequence-helper unit):

- `WrnVal` is an 8-byte IEEE-754 NaN-boxed `uint64_t`: numbers are raw double
  bits, `null`/`false`/`true` use quiet-NaN singletons, GC heap objects store
  their pointer under `WRN_TAG_PTR` (reading exact kind from the 16-byte
  `CfGcHeader`), and `WrnClass *` sets bit 0. Values pass in one 64-bit register
  and collections/fields store one word per entry.
- Wren objects (`WrnStr`, `WrnObj`, `WrnList`, `WrnMap`, `WrnClosure` and
  `WrnCell`) are allocated from CFabric's shared tracing **GC core**
  (`CF_RT_GROUP_GC`, `cfrt_gc_*`). The core owns the internal object headers,
  allocation lists, precise non-moving mark-and-sweep pass, thresholds, GC-stress
  mode, and 16-byte size-class free lists for blocks up to 512 bytes. The hot
  allocation path is inline: the generated runtime embeds the shared
  `gc_core.h` layout (`src/ir/gc_core_header.inc`) and calls
  `cf_gc_alloc_fast`, which pops a free-list block or mallocs a rounded slot
  directly; only a due collection crosses into the CORE unit via
  `cfrt_gc_collect`.
- Wren supplies only language hooks: `wrn_gc_trace` marks object fields, list
  items, map keys/values, closure receivers/upvalue cells and cell values;
  `wrn_gc_cleanup` frees each object's side arrays; and `wrn_gc_scan_roots` marks
  module globals and shadow-root slots. The GC core calls `cfrt_gc_mark` back
  into those hooks and compacts mark/sweep/free-list state in one place for all
  languages. There are no finalizers or generational barriers yet.
- Fibers are GC-managed `WrnFiber` objects and use the shared CFabric fiber
  CORE runtime (`CF_RT_GROUP_FIBER`, `cfrt_fiber_*`): creation owns a stack and
  context, symmetric `cfrt_fiber_switch` switches between called/transferred
  fibers and the root/main context, and cleanup releases the stack/context.
  Each fiber carries its own dynamic shadow-root stack, source line, error
  value, caller link and transfer/start values; switching saves/restores the
  active root stack and line and marks the current fiber as a GC root. All
  suspended fibers stay traceable through the fiber registry, and residues are
  scanned both while active and while suspended. Error propagation walks the
  Wren caller chain until a `try` fiber catches the value, abandoning the
  errored stacks without unwinding through C frames. Native host arm64/x64
  switching uses a compact register/stack stub with pre-seeded stacks; other
  targets retain the ucontext/setjmp fallback. The runtime wrapper keeps the
  current fiber as a GC-marked pointer, switches root stacks and line state
  inline, and gives `Fiber.call`/`Fn.call` fast call-site paths in the shared
  dispatch helper.
- Methods and closures whose bodies are proven not to allocate or call code
  (for example field getters/setters and simple literal getters) omit the
  shadow-root prologue/epilogue entirely; bodies that can trigger GC keep the
  conservative root base and per-local/temp root pushes. Roots are module
  globals, a compiler-managed shadow root stack registered
  with the GC core as a root-scan callback, and every
  method's object `self`, parameters, locals and expression temporaries that
  can actually hold a GC-managed value. Numeric/boolean temporaries are not
  rooted. Generated frames initialize all root slots to `null`, root the
  relevant slots for the whole call, and pop back to their saved base at every
  return. Locals are kept live conservatively until the frame returns; liveness
  narrowing is a later optimization. Up to 65,536 root slots are available.
- `CF_WREN_NATIVE_GC_STRESS=1` enables the core's collect-before-every-allocation
  mode. The differential suite runs under this mode, including allocation-heavy
  loops with nested getters, closures and string concatenation.
- The native profile enables the C frontend's reachability-based function
  pruning (`CLI_GC_FUNCTIONS`) before optimization/code generation. Unused
  generated runtime helpers are discarded instead of being lowered and
  optimized, cutting a minimal program's netlist from ~64k nodes to ~24k nodes
  and its generated JIT compile from ~29ms to ~8ms on the development host.
  The code generator also records which optional CORE groups the program needs
  (`WRN_CORE_FIBER/MAP/STR/IC`): for `System.print(0)` the JIT prepares only
  the GC group (1280 B instead of the 7556 B all-group runtime) while fiber,
  map, string/UTF-8 and inline-cache units are linked only when reachable;
  meta/VM programs conservatively select every group.
- The generated runtime also tracks narrower feature groups
  (`WRN_FEAT_LIST/PRINTALL/SAME/NUM_OPS/RANGE/ENTRY/CLOSURE`) and scans the
  emitted numeric-deopt bytecode prototypes to emit exact per-program opcode,
  binary-operator and unary-operator bitmasks (`WRN_BC_OP_MASK`,
  `WRN_BC_ROP_MASK`, `WRN_BC_UOP_MASK`). Disabled dispatch cases and the
  builtin method/GC/fiber/sequence helpers they alone kept reachable are
  omitted before the C frontend. Generic operator and iteration fallback also
  resolves methods directly instead of through the inline-cache CORE, and
  `wrn_is_builtin_class` uses a class flag rather than a pointer chain. A
  numeric fast `fib` program now compiles the GC+IC CORE unit (1636 B) with no
  map/string/list helpers, shrinking its generated netlist from ~65k nodes to
  ~29k nodes and its measured JIT compile from ~20ms to ~6–10ms on the
  development host while preserving forced-deopt semantics.
- Large generated programs stay within the C frontend's per-unit netlist node
  limit: literal getters share deduplicated constant functions, very large
  method tables are initialized from compact scalar metadata at startup, the
  symbol-name table is packed into one string blob parsed at startup,
  expression root temporaries are recycled across statements and branches of a
  function, side-effect-free literal expression statements are omitted, large
  modules are split into sequential init functions, and very large global sets
  (`>1024` globals) use one contiguous root-scanned global array with numeric
  initializer runs collapsed into a loop over a compact constant table. The C
  preprocessor buffer-growth path preserves already-emitted static-slice text
  when switching to heap mode so multi-megabyte generated units do not lose
  their prefix.
- The native C runtime's boxed operator helpers are small static functions
  rather than branching macros, avoiding per-expression temporary-local growth
  in very large functions while preserving numeric fast paths. Hot dispatch
  and value paths are inlined: shadow-root push/pop and field/range-index
  validation, `Fiber.call`/`Fiber.yield` and `Fiber.call` call-site lookup,
  list `iterate`/`iteratorValue` fast paths used by generated `for-in` loops
  and `Sequence` combinators, and fast acceptance of common value-type map
  keys. GC-stress collection remains a full trace/sweep before allocations, so
  the two upstream allocation-pathology tests still intentionally hit the
  5-second stress timeout rather than weakening collection coverage.
- `WrnObj` has a class pointer, field count and inline `WrnVal` field storage.
- Module imports are resolved at compile time through the shared host path
  helpers in `src/frontend/module_path.c` (relative to the importer path, with
  `.wren` appended when absent), and all modules are merged into one
  closed-world translation unit. Each module gets its own C init function and
  one-byte runtime state; an emitted `import` statement runs the target init
  once (skipping modules already initializing in a cycle) and then copies each
  imported source slot into the importer's module slot. There is no host file
  loader at runtime, and module top-level statements execute in source order
  as in upstream Wren.
- Captured locals are stored in GC-managed `WrnCell` heap cells from their
  declaration; normal locals remain stack `WrnVal` slots. A `WrnClosure` stores
  the generated function pointer, arity, captured enclosing receiver (`self`),
  and an array of upvalue cell pointers. Nested closures propagate cells through
  their parent closure's upvalue table, and `wrn_call_fn` roots the closure
  value for the duration of a call. GC traces closure receivers and cell values
  and frees closure upvalue arrays on sweep.
- `WrnList` and `WrnMap` are GC-managed objects. `WrnMap` holds a handle to the
  shared `CF_RT_GROUP_MAP` ordered-map CORE (`cfrt_omap_*`), which owns the
  insertion-ordered key/value storage, cached key hashes and open-addressed
  hash index; Wren supplies hash/equality callbacks over `WrnVal` cells and GC
  traces entries through the shared iteration accessors. Number keys compare
  and hash by raw double bits to match upstream Wren's map behavior.
- String length/count, hashing, search, slicing, trimming and UTF-8
  code-point conversion call the shared `CF_RT_GROUP_STR` UTF-8/string CORE
  (`cfrt_utf8_count`, `cfrt_utf8_decode_len`, `cfrt_utf8_decode`,
  `cfrt_utf8_encode_len`, `cfrt_utf8_encode`, `cfrt_utf8_cp_to_byte`,
  `cfrt_str_hash`, `cfrt_str_find`, `cfrt_str_contains`), while strings remain
  GC-managed `WrnStr` objects. Strings cache their FNV-1a hash lazily on first
  map/hash-table use, so repeated string-keyed map lookups do not rehash the
  bytes. New substrings/replacements initialize the hash cache to zero.
- String literals are interned into a per-program constant pool initialized
  before top-level code, rooted for the program lifetime, and reused at every
  evaluation instead of allocating on each loop iteration.
- `WrnClass` has a name, field count and a table of `WrnMethod` descriptors.
- Every compiled method has the uniform signature
  `WrnVal fn(WrnVal self, int argc, WrnVal *argv)`. Constructors allocate a
  fresh object, initialize it, and return it. Static/getter methods use the same
  ABI (`self` is the class value for static calls).
- Receiver and argument expressions are evaluated left-to-right into rooted
  function temporaries before dispatch, matching Wren's side-effect order and
  keeping intermediate values visible to the collector.
- Method symbols are interned by name and arity (`m:add/1`), with getters using
  distinct symbols (`g:value`). Lookup checks static/constructor entries for
  class receivers and instance entries for object receivers.
- Each dynamic call site owns a `WrnIC` slot (a two-way `CfRtICEntry` from the
  shared `CF_RT_GROUP_IC` inline-cache CORE) in a static pool. Cache hits
  compare the embedded `(key1, key2)` fields inline through the shared
  `cf_rt_ic_lookup` header helper and jump through the cached method pointer;
  misses call `cfrt_ic_get`, which calls the generated resolver once and
  updates the entry. A class change at the same site updates the cache. Up to
  4096 call sites are accepted. Calls whose target is statically known (bare
  self methods/getters and calls on class literals) are emitted as direct C
  calls. Dynamic operator methods use a separate direct-mapped cache of the
  same entries keyed by receiver class, symbol and tag so repeated `a + b`
  dispatch avoids walking the class/method tables.
- Static methods whose bodies are provably numeric under the assumption that
  every parameter is a `Num` get an additional unboxed C implementation
  (`double`/`int` locals and direct calls between specialized methods). The
  normal boxed method wrapper guards on the argument tags and calls the
  unboxed body when the guard passes; otherwise it executes the generic boxed
  body unchanged. This is a guarded fast path, not a semantic assumption: a
  call such as `id("text")` takes the generic path and still returns `"text"`.
  Top-level numeric range loops get the same guarded treatment: referenced
  module variables are copied into unboxed locals only after an inline
  `WRV_NUM` tag guard, the loop body runs in doubles without boxed temporaries,
  and results are written back to the boxed globals after the loop. If any
  guard fails (for example a module variable currently holds a string), the
  generic boxed loop runs instead, so observable semantics are unchanged.
  Descending and exclusive ranges use the same normalized step direction in
  both specialized and boxed paths.
- The generated runtime pre-scans the AST and emits feature flags before the
  runtime helpers. Optional fragments for fibers, `String` split/replace/trim
  helpers, sequence operations and collection mutation helpers are wrapped in
  preprocessor guards so CFabric does not parse/compile them for programs that
  do not use them; the optional CORE groups are selected per program. The
  optional `random` module similarly gates its WELL512a seed/advance helpers
  behind
  `WRN_FEAT_RANDOM`. Frequent dynamic built-in operations (`Fn.call`,
  `Fiber.call`, `List.add`/`count`, `Map` `count`/`containsKey`,
  `String.count`/`toString`) are handled directly in the call-site helper before
  the general built-in dispatch table. A missing user-defined `==`/`!=` method
  falls back to Wren identity equality.
- Wren value/method/GC-hook helpers are emitted alongside the program, while the
  heap/collector, fibers, ordered maps, UTF-8/string helpers, inline-cache
  entries and aux sequence-helper unit live in shared CFabric CORE capability
  groups (`CF_RT_GROUP_GC`, `CF_RT_GROUP_FIBER`, `CF_RT_GROUP_MAP`,
  `CF_RT_GROUP_STR`, `CF_RT_GROUP_IC`, `CF_RT_GROUP_WREN`). The aux unit moves
  loop-heavy, non-inlined sequence helpers out of the generated program to keep
  large units under the IR node limit; the two sides cross the boundary through
  a table of NaN-boxed `uint64_t` values (`WrnAuxHooks`, bound once at startup
  via `cfrt_wren_bind`). The table declaration is guarded by
  `WRN_AUX_HOOKS_DEFINED` so the x86-64 fused translation unit does not see the
  typedef twice. The JIT compiles and binds the combined core unit before the
  program. On supported hosted executable targets (macOS arm64/x64 and Linux
  arm64/x64), `-o`/`--exe` links the program and CORE unit in-process using the
  internal self-contained writers: arm64 captures and merges in-memory
  Mach-O/ELF objects, while x64 links image snapshots (or fuses the generated
  Wren C with its CORE C unit) and writes the executable directly. No external
  `cc`/`ld`/assembler is spawned on that path. `--linker=system` forces the old
  external toolchain path, and cases such as shared output, package
  libraries/custom link flags, parallel runtimes or unsupported targets keep the
  external fallback. A `-c` object refers to those shared core symbols and
  therefore needs the core unit linked alongside it (use the JIT or `-o` for a
  directly runnable binary). On Linux the runtime's `trunc`/`floor`/`ceil`/trig
  and `pow` imports are satisfied by the `libm.so.6` `DT_NEEDED` that the
  self-contained ELF writers add when a math symbol is imported. The CORE
  units are native-only, like the Wren native profile itself.

When a program imports `meta`, the generator also defines `WRN_FEAT_VM` and
embeds the runtime source compiler and shared bytecode interpreter. That tier emits
module metadata (canonical module names, source-order module variable names and
slots), a runtime symbol registry seeded from the compile-time method symbols,
dynamic module variable/class slots, GC-traced closure environments/cells and a
caller-module stack around compiled methods so `Meta.compile*` resolves names
in the module of the calling Wren code. Runtime-created classes are ordinary
`WrnClass` objects with dynamically owned method tables; runtime closures are
ordinary `WrnClosure` objects with a `WrnProto` payload; calls, operators,
collections, `toString`, `is`, fibers and errors reuse the same runtime helpers
and exit-70 diagnostics. Programs that do not import `meta` omit the runtime
compiler/interpreter entirely.

- **Mid-frame and compact bytecode deopt tier**: numeric fast static/instance
  methods, numeric getters and eligible numeric closures are also lowered at
  compile time to a stack bytecode prototype (`WRN_FEAT_DEOPT`,
  `WrnBcProto`/`WrnBcInsn`). C wrappers guard argument tags and receiver class
  ancestry; instance field reads and captured upvalue-cell reads check the tag
  at the access point, and on a miss snapshot the current bytecode locals and
  operand stack (including `for` range/iterator temporaries) to resume the
  bytecode prototype at the exact expression/PC without replaying earlier side
  effects. Captured cells are shared heap objects whose writes apply in place;
  closure resume prototypes use dedicated upvalue load/store opcodes and the
  wrapper passes the live `WrnClosure` into the resumed frame. Boxed resume
  results propagate back through the wrapper via a pending-result slot. The
  bytecode frame roots its locals and operand stack through the shadow-root
  stack, binds parameters dynamically, supports fields, upvalues, statements,
  loops (`for` range iteration, `while`, `break`/`continue`),
  bitwise/unary/logical/ternary expressions, compound assignments and direct
  static calls, and keeps exact runtime-error diagnostics.
  `CF_WREN_NATIVE_FORCE_DEOPT=1` forces optimized wrappers through the bytecode
  path for differential and GC-stress testing; programs with no numeric fast
  methods omit the deopt runtime entirely.
- **Shared bytecode runtime**: the dynamic `meta` prototype compiler and the
  numeric deopt compiler emit one `WrnBcInsn` instruction model with one shared
  opcode set (`WRN_OP_*`) and one interpreter dispatch loop in the same runtime
  source, sharing stack/root lifecycle, binary/unary operator helpers, jumps,
  range/iteration ops and runtime helpers. Dynamic `meta` programs keep their
  numeric fast methods/deopt tier, with the shared root push/pop helpers emitted
  out of line to stay inside the C frontend netlist node budget.
- **Numeric instance methods and fields**: static methods, instance methods,
  getters, setters, field-only constructors and eligible closures specialize
  when their parameters/fields/captured cells are numeric. Instance wrappers
  guard receiver class ancestry; fast functions take `WrnObj *`/unboxed doubles
  and read/write field `.num` slots and upvalue cell values (constructors stamp
  `WRV_NUM` tags on newly initialized fields), while guard misses deopt to the
  bytecode prototype. Direct numeric field getters additionally take an inline
  fast-cache path (`WrnMethod.fast_slot`) that returns the tagged field after
  receiver ancestry and field-tag checks without an indirect call; forced-deopt
  runs bypass it. Subclasses, non-numeric fields, mixed constructor arguments
  and polymorphic values fall back without changing semantics.
- **Megamorphic dispatch**: call-site and operator inline caches keep their
  two-way monomorphic hit path, and misses consult a 4-way direct-mapped
  polymorphic cache keyed by `(class, symbol/tag)` before invoking the shared
  IC resolver. Repeated polymorphic/megamorphic sites avoid thrashing the
  per-site two-way entry while still resolving new classes correctly. The
  monomorphic cache check is inlined into call/operator dispatch, and
  map/list-index fast paths bypass the general subscript helper. Generated
  runtime helpers marked `static inline` now carry an inlining hint through the
  C frontend, letting hot call/closure/fiber/index helpers inline into their
  callers (including `Fiber.call`/`Fiber.yield` root-switch paths). Numeric fast
  bodies elide field-tag guards after a numeric write or a previously guarded
  read on all paths, and omit pending-box checks when no mid-frame guard exists.
- **Narrower root liveness and native fiber switching**: expression-tree
  analysis marks statically primitive numeric/boolean/null temporaries and
  non-captured locals as non-GC so their shadow-root slots are not pushed;
  deopt bytecode frames root their full local/operand slot arrays. Arm64/x86-64 fibers use a compact native
  register/stack context-switch stub with pre-seeded stack frames and
  preallocated root-slot arrays; other targets retain the ucontext/setjmp
  fallback.

Runtime helpers implement checked arithmetic, equality, string concatenation,
field access, GC-aware allocation, dispatch, printing and runtime errors.
Numeric operations have inline fast-path macros that test the operand tags and
emit direct double arithmetic, falling back to checked slow helpers only for
strings or type errors. Combined with direct calls and reference-only temporary
rooting this keeps boxed values visible to GC without paying helper-call and
root-push cost on every numeric operation.

## Verification

```sh
make test-wren-native
python3 tests/frontends/wren/test_wren_native.py
python3 tests/linker/test_hosted_internal.py
python3 tests/frontends/wren/run_upstream_suite.py --wren-repo /tmp/wren-src --profile wren-native --suite language
python3 tests/frontends/wren/run_upstream_suite.py --wren-repo /tmp/wren-src --profile wren-native --suite core
python3 tests/frontends/wren/run_upstream_suite.py --wren-repo /tmp/wren-src --profile wren-native --suite limit
python3 tests/frontends/wren/run_upstream_suite.py --wren-repo /tmp/wren-src --profile wren-native --suite meta
python3 tests/frontends/wren/run_upstream_suite.py --wren-repo /tmp/wren-src --profile wren-native --suite random
python3 tests/frontends/wren/run_upstream_suite.py --wren-repo /tmp/wren-src --profile wren-native --suite regression
```

The upstream harness supports `--profile wren-native` (and `--gc-stress`) for
triaging conformance. The pinned upstream `language` (365), `core` (418),
`limit` (17), `meta` (6), `random` (19) and `regression` (21) suites pass
through the native profile. Native compile errors use Wren's `[file line N]
Error` format and exit code 65; runtime errors use Wren's exact `... does not
implement '...'` / inheritance messages with `[file line N] in (script)`
stack frames and exit code 70, including deferred module load/compile failures
and fiber unwind errors. Lexer invalid-byte diagnostics are emitted as ASCII
escaped byte values (valid UTF-8 output), and deferred/capped so fuzzer
regression fixtures report the same error-line sets as upstream. Under
`--gc-stress`, `core` (after rooting list concatenation/repetition operands),
`limit`, `meta` and `random` pass; `language` passes except for its two
allocation-pathology tests that hit upstream's 5-second stress timeout.

The test runs each differential program through both `--lang=wrenvm` (hosted
upstream VM) and `--lang=wren-native` and requires identical stdout. Coverage
includes:

- reference semantics and `toString`,
- static recursion, overloaded arity and getters,
- changing class values and a polymorphic call site that updates an inline
  cache,
- chained constructor/method/getter calls and field updates,
- control flow, strings, `null`, booleans, ternary and output helpers,
- left-to-right side effects in a method call's arguments,
- list concatenation/repetition under GC stress and side-effect-free large
  constant/global layouts,
- primitive number/string/boolean built-ins, string interpolation and `is`
  type tests across built-ins, user classes and inheritance,
- list/map literals, indexing/assignment, list and range iteration, map
  rehashing and mixed number/string/bool/null keys,
- first-class ranges: properties, contains/count, descending and fractional
  iteration, interpolation, value equality and map keys,
- custom subscript methods, multi-index access, assignment return values,
  static and inherited subscript dispatch,
- bitwise/shift/unary-not numeric semantics, operator precedence, shift-count
  masking and custom bitwise operator methods,
- static fields with per-class lexical scope, null initialization, shared
  instance/static access and closure capture; `Fiber.abort` error propagation
  and null behavior,
- collection methods, lazy map/where/take/skip sequences, `Map` keys/values and
  `MapEntry` iteration, `List` mutation/search/sort/concatenation, custom
  `toString` in `join`, and manual `iterate`/`iteratorValue`,
- String byte-indexed access/slicing, Unicode code points/continuation bytes,
  `bytes`/`codePoints` sequences, iteration, `indexOf`/`split`/`replace`/
  `trim*`/`*`/`+`, `String.fromCodePoint`/`fromByte`, and `List` range
  slicing, negative indices and `List`/`Map` constructors,
- closures and upvalues: mutable counters, nested capture chains, recursion,
  loop-variable fresh bindings, receiver/field capture, method block arguments,
  closure identity/arity/printing and interpolation inside closure bodies,
- a closure/cell allocation and retention loop under GC stress,
- fiber semantics: yield/resume arguments, completion, nested fibers, fibers
  stored in lists, `try` catching runtime errors, aborts carrying arbitrary
  values, `error`/`isDone`, cross-fiber `transfer` and `transferError`,
  finished/aborted/re-entry runtime errors, clean root-fiber yield, and fibers
  repeated under GC stress,
- optional `random` module determinism, ranges, sequence seeding, sampling,
  shuffling, identity equality and standalone `-o` execution,
- module imports and runtime semantics (relative/bare paths, aliases, imported
  classes, inheritance across modules, imported variable copies, statement
  order, repeated imports, cyclic modules with `null` snapshots, side-effect-once
  initialization, standalone `-o`), plus missing module/name, duplicate and
  nested import diagnostics,
- optional `meta` module: `Meta.eval`/`compile`/`compileExpression` values and
  statements, control flow, closures/upvalues, lists/maps/ranges/operators,
  classes/inheritance/static fields/super/subscripts, caller module variable
  read/write and persistent runtime declarations, imported-module context,
  `Meta.getModuleVariables` ordering and runtime-added names, compile-error and
  wrong-type/missing-module error paths, runtime closure interop with compiled
  code, numeric fast-path guard hit/miss and forced-deopt runs, GC stress and a
  standalone `-o` executable compiled/run without host tooling,
- inheritance/super constructors and methods, setters, and binary/prefix
  operator methods,
- numeric-specialization guard fallback (`id(7)`, `id("text")`, numeric/string
  `add` through the same method), including the compact bytecode deopt path and
  forced-deopt runs (`CF_WREN_NATIVE_FORCE_DEOPT=1`),
- numeric instance methods/getters over fields, subclass receiver support and
  non-numeric field fallback; numeric closure fast paths with captured cells,
  mid-frame field/upvalue guard deopt from nested expressions, call arguments,
  ternaries, `while` and `for` loops with earlier side effects,
  local/operand-stack snapshots, fibers and GC stress;
  megamorphic dispatch across many classes; bytecode deopt of loops
  (`for`/`while`/`break`/`continue`), compound field/local assignments,
  ternaries, static calls and recursion,
- guarded top-level numeric loops (ascending/descending, inclusive/exclusive,
  fractional bounds, nesting, `while`/`break`/`continue`, numeric static calls,
  and a non-numeric initial module variable forcing the boxed fallback),
- every differential case repeated under collect-on-every-allocation GC stress,
- an allocation loop with nested getters, field replacement and string
  concatenation under GC stress,
- standalone `-o` executable generation without external tools on `PATH`
  (including optional `random` and module programs), plus host/cross-target
  arm64/x64 Mach-O/ELF internal-link coverage, C CORE/TypeScript CORE linking,
  ad-hoc signature/dyld checks and `--linker=system` fallback checks (internal
  Mach-O executables also handle data sections larger than one page); native
  x64 executables exercise nested/stored fiber switching, GC stress and
  forced-deopt runs via Rosetta where available, and the large `meta`
  differential remains within the C frontend netlist node limit,
- runtime errors returning exit code 70, including `Random` invalid seeds and
  empty samples,
- compile diagnostics for unsupported constructs, duplicate signatures and
  Wren frontend limits (long names on every declaration, interpolation nesting,
  255 fields, oversized jump bodies and function constant limits), plus runtime
  inherited-field validation and compact large constant/global layouts,
- rejection of non-native output modes.

Debugging: `CF_WREN_NATIVE_DUMP_C=1 ./cfabric --lang=wren-native file.wren`
prints the generated C to stderr before compilation.

## Benchmarks

`bench/benchmark_wren.py` measures the native slice beside original `wren_cli`
and the hosted `wrenvm` profile using shared workloads under `bench/wren/`:

```sh
python3 bench/benchmark_wren.py --check        # verify outputs only
python3 bench/benchmark_wren.py --runs 7       # Markdown timing matrix
python3 bench/benchmark_wren.py --runs 7 --json bench/wren/results.json
```

It reports whole-process medians for source-run engines and separates native
AOT compile time from prebuilt-binary run time. The native-slice rows include
dedicated workloads for the widened features: `interp`, `lists`, `maps`,
`inherit`, `builtins`, `closures` and `fibers`. Internal hosted linking removed
the fixed ~50–60 ms external `cc`/`ld` spawn from AOT compilation. See
`bench/wren/README.md`.

Sample 7-run median matrix (`cfabric d0e8529d` vs `/opt/homebrew/bin/wren_cli`
`wren 0.4.0`, `macOS-27.2.1-arm64`):

| Workload | Wren CLI | wrenvm | Native JIT | AOT compile | AOT run | AOT total | Run × | AOT total × |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `noop` | 7.83 | 7.03 | 12.35 | 14.09 | 4.39 | 18.48 | 1.78× | 0.42× |
| `fib` | 156.93 | 152.17 | 29.74 | 20.85 | 16.21 | 37.06 | 9.68× | 4.23× |
| `loops` | 266.50 | 265.70 | 85.06 | 16.93 | 75.30 | 92.23 | 3.54× | 2.89× |
| `dispatch` | 275.42 | 213.58 | 63.44 | 27.27 | 45.64 | 72.92 | 6.03× | 3.78× |
| `alloc` | 86.18 | 81.18 | 54.93 | 29.11 | 32.74 | 61.85 | 2.63× | 1.39× |
| `interp` | 366.67 | 326.00 | 92.62 | 37.38 | 65.38 | 102.76 | 5.61× | 3.57× |
| `lists` | 354.40 | 350.05 | 159.67 | 32.00 | 148.16 | 180.16 | 2.39× | 1.97× |
| `maps` | 214.07 | 193.40 | 175.05 | 36.16 | 149.30 | 185.46 | 1.43× | 1.15× |
| `inherit` | 226.59 | 213.82 | 138.56 | 34.50 | 117.74 | 152.24 | 1.92× | 1.49× |
| `builtins` | 418.04 | 380.89 | 47.46 | 36.00 | 20.90 | 56.90 | 20.00× | 7.35× |
| `closures` | 259.47 | 277.95 | 126.26 | 28.81 | 107.04 | 135.85 | 2.42× | 1.91× |
| `collections` | 312.37 | 309.16 | 176.20 | 42.42 | 142.63 | 185.05 | 2.19× | 1.69× |
| `fibers` | 277.08 | 274.91 | 240.57 | 31.12 | 225.40 | 256.52 | 1.23× | 1.08× |

All 13 workloads are faster than `wren_cli` on `AOT run` (1.23×–20.00×), and
all 12 non-`noop` workloads are faster on both `Native JIT` and `AOT total`
(1.08×–7.35×). Fiber switching uses a direct ARM64 executable fast-switch stub
(`cfrt_fiber_switch_fn`) plus `wrn_call_0_ic()` to bypass `wrn_call_ic()`'s
general frame for zero-argument `m:call/0` fiber calls.

## Next steps

1. Measure guard/snapshot overhead and the closure fast tier in the benchmark
   matrix, and consider outlining colder deopt snapshot blocks if code size or
   compile time becomes a constraint.
2. Further performance work: reuse deopt bytecode for complex constructor/setter
   control flow, and keep the AOT link path and generated-runtime fragments lean
   without changing observable Wren semantics.
