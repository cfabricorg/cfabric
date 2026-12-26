# Native TypeScript examples

From the repository root, build with `make` and run each `.ts` file directly.

```sh
./cfabric examples/ts/hello.ts  # prints Hello, world!
./cfabric examples/ts/arithmetic.ts
echo $?  # 42
./cfabric examples/ts/sum.ts
echo $?  # 55
./cfabric examples/ts/factorial.ts
echo $?  # 120
./cfabric examples/ts/strings.ts  # typed strings, grouping, and Unicode
./cfabric examples/ts/dynamic.ts  # numeric + and string + through any
./cfabric examples/ts/numbers.ts  # JavaScript number-to-string conversion
./cfabric examples/ts/bigint.ts  # pack two 64-bit halves and square the result
```

The frontend compiles an experimental subset directly to CFabric's netlist and
the ARM64 and x86-64 native backends. Use `--lang=ts` to select it explicitly,
including for inline source. Use `--lang=microjs` for the legacy translator.
The default build includes the C frontend used to compile the runtime.

For [32-bit MS-DOS](../../docs/dos32-target.md#typescript-and-console-output),
run `./cfabric --target=i386-dos -o hello.exe examples/ts/hello.ts`.
The greeting uses 7 real-mode instructions in a 62-byte MZ image padded to 512 bytes.
For a 28-byte DOS or CP/M `.COM` use `--arch=8086` or `--arch=z80` with
`-o hello.com`. These two targets support constant output and exit.
IA-32 also supports typed control flow with up to 192 bytes of buffered
output in protected mode.

## Building a command

Use `./cfabric path/to/main.ts --help` to run a command directly. Build a
standalone executable with `./cfabric --exe -o mytool path/to/main.ts`.
Neither mode needs Node. Both put the program name at indices 0 and 1 of
`process.argv`, so `process.argv.slice(2)` contains the program arguments.
Pass compiler options before the entry path. The native process object
also provides `cwd()`, `platform`, an environment snapshot, `exitCode`
and synchronous exit listeners.

For Deno-style commands, `Deno.args` contains just the script arguments.
`Deno.readTextFile(path)` and `node:fs/promises` `readFile(path, "utf8")`
return text via settled promises. Omitting the encoding on Node's
`readFile` returns a Buffer. Reads block and use the native process's
filesystem permissions. CFabric does not implement Deno's permission model.

## Checking syntax

Use `--parse-only` to check one or more TypeScript files independently, or
combine it with `--lang=ts -e` to check inline source.

```sh
./cfabric --parse-only examples/ts/*.ts examples/ts/native/*.ts
./cfabric --parse-only --lang=ts -e 'import fs from "node:fs"; const read = path => fs.readFileSync(path);'
```

This mode parses initializers and function bodies without resolving imports,
checking types, generating code or running the program. It stops at the first
syntax error with a source location. Pass every file you want checked.
A minimal `make FRONTENDS=ts` build supports this mode.

The parser accepts a wider subset than native compilation, including classes,
arrow functions, async functions and generators, `await`, destructuring, spread,
regular expression literals, `for await...of` and `try` statements. It does not implement the
entire TypeScript grammar. Use `--emit-only` to check the native compilation
path, which still requires supported operations and resolvable imports.

## Regular expressions

The compiler specializes `.test()` for ASCII regex literals and constant
`RegExp("pattern", "flags")` calls with no flags or just `i`. Plain searches
use string operations. Patterns such as `/^(ab|cd)+\d+$/i` use the shared
regexp compiler to build a finite-state machine at compile time. A direct
`/pattern/.test(s)` can skip allocating a RegExp object. A stored RegExp
keeps its own properties and reuses the compiled pattern across tests.

Dynamic patterns, other flags, unsupported syntax and operations needing
captures or offsets use the system ICU library. A compiled machine also
falls back to ICU if it encounters non-ASCII input. Offsets count UTF-16
code units. On macOS this uses libicucore. Linux targets need libicui18n.
The supported flags are `gimsuy`. ICU syntax and Unicode behavior can differ
from ECMAScript, especially for character classes and non-Unicode matches
of surrogate pairs.

Use `exec`, `test`, `match`, `search`, `split`, `replace` and `replaceAll`.
Replacements can use capture references or a callback. Strings also support
`substring`, `substr`, `lastIndexOf`, `charAt`, `charCodeAt`, `startsWith`,
`endsWith` and `concat`.

## File URLs

`node:url` and `url` provide POSIX `pathToFileURL(path)` and
`fileURLToPath(url)`. Relative paths resolve at run time. The returned file
URL exposes `href`, `pathname`, `protocol` and the other string components.
Its string conversion returns `href`. The reverse conversion accepts this
object or a local file URL string. This subset excludes the general `URL`
constructor, mutable URL accessors and Windows paths.

## Child processes

Import `execSync`, `spawnSync` or `spawn` from `node:child_process` or
`child_process` on POSIX. Only `execSync` passes the command to a shell.
The spawn functions take a program name and an optional string argument
array. Supported options are `cwd` and `encoding` (`utf8`, `utf-8` or the
default `buffer`). `execSync` returns stdout. A failed command raises a
catchable error with `status`, `stdout`, `stderr` and `message`.
`spawnSync` returns an object with `pid`, `stdout`, `stderr`, `status` and,
for a launch failure, `error`.

The supported `spawn` pattern is **blocking**. The child receives EOF on
stdin and finishes before the call returns. Registering a listener delivers
the buffered `stdout` or `stderr` data as one chunk, a launch `error`, or
the `close` status. Listeners can be inline arrows capturing locals or
declared functions. Interactive input, live streaming and event-loop
scheduling are unsupported.

## Collections and iteration

Native `Map` and `Set` preserve insertion order and support `size`, `has`,
`delete`, `clear`, `keys`, `values`, `entries` and `forEach`. Use `get` and
`set` on maps and `add` on sets. Constructors accept iterables such as arrays
and other collections. Spread, `Array.from`, iterator `next()` and `for...of`
work with these collections. Loops can bind a single variable or unpack an
entry, as in `for (const [key, value] of Object.entries(obj))`. The frontend
also supports `Object.fromEntries`, `Object.keys`, `Object.values` and `Array.isArray`.

Synchronous generators run on demand. Calling a generator creates an
iterator. Each `next()` resumes the body up to its next yield or return.

```ts
function* counts(n: number): Generator<number> {
    for (let i = 0; i < n; i++) yield i;
    yield* [n, n + 1];
}
const it = counts(2);
console.log(it.next().value); // 0
console.log([...it].join(",")); // 1,2,3
```

Native code supports generator declarations, function expressions and named
methods. A `Symbol.iterator` property can hold a generator function. Use
`yield` and `yield*` as statements, local initializers or return values.
`const answer = yield question;` receives the argument to the next `next()`.
Async generators, arbitrary nested yield expressions, suspension through
`finally`, and the iterator methods `throw()` and `return()` are unsupported.

`WeakMap` and `WeakSet` accept object keys and expose no enumeration or
size. The runtime drops an entry when its key's last strong reference goes
away. Reference counting cannot collect cycles such as a weak map value
indirectly referencing its own key.

## Events and callbacks

`node:events` and `events` export `EventEmitter` as both a default and a
named class. String events dispatch synchronously in registration order.
Use `on`, `addListener`, `once`, `prependListener`, `prependOnceListener`,
`off`, `removeListener`, `removeAllListeners`, `emit`, `listeners`,
`listenerCount` and `eventNames`. A dispatch snapshots its listeners.
An unhandled `error` event throws. Meta-events and listener limits are
unsupported.

Arrays support `flat`, `includes`, `map`, `flatMap`, `filter`, `some`, `every`, `forEach`,
`find`, `findIndex`, `findLast`, `findLastIndex`, `reduce`, `reduceRight`,
`sort` and `toSorted`. Sorting is stable, uses UTF-16 string order by default
and accepts numeric comparators. Synchronous callbacks can be named functions,
function expressions or arrows. Captured mutable locals use shared storage.
Use `call` or `apply` to pass an explicit receiver. The callback methods
on `Array.prototype` are also available as function values. For example,
`Array.prototype.find.call(list, predicate)` accepts a dense array-like
object and passes the original list as the third callback argument.
`Object.prototype.hasOwnProperty.call` tests own properties and `for...in`
enumerates keys from a snapshot. `toUpperCase` and `toLowerCase` currently
convert ASCII letters only.

Reference cycles need explicit cleanup, for example by removing a listener
that captures its own emitter.

## Command-line utilities

`node:util` (or `util`) provides strict `parseArgs({args, options, allowPositionals})`
with an explicit array of strings. Boolean and string options can have
`short`, `multiple` and `default` fields. Short groups, attached values,
`--long=value` and `--` are supported. Invalid arguments end the program
with a diagnostic. Token output and negative options are unsupported.

`styleText(color, text)` handles the eight basic foreground colors. Output
depends on the terminal and the `FORCE_COLOR`, `NO_COLOR` and
`NODE_DISABLE_COLORS` environment variables.

## UUIDs and fingerprints

`node:crypto` (or `crypto`) provides `randomUUID()` using the host's
`getentropy` and one-shot SHA-1 fingerprints for compatibility with existing
certificate identifiers. Use `createHash("sha1").update(data).digest("hex")`
on a UTF-8 string or Buffer. An immediate `.toUpperCase()` formats the hex
in uppercase. Without an encoding, `.digest()` returns a 20-byte Buffer.
Storing a Hash object and streaming multiple updates are unsupported.

## POSIX paths

`node:os` (or `os`) provides `tmpdir()` and `homedir()`. These read the
running process's environment, with fallbacks to `/tmp` and the user database.

Import `node:path` (or `path`) as a default, namespace or named import.
The same POSIX operations are available on `path.posix`, through the named
`posix` export and from `node:path/posix` or `path/posix`.
`join` and `resolve` take any number of string arguments. The one-argument
operations are `normalize`, `basename`, `dirname`, `extname`, `isAbsolute` and
`parse`. Use `relative(from, to)` for a path between two locations and
`sep` or `delimiter` for the POSIX separators. Resolution uses the working
directory of the running executable.

## Files and buffers

The built-in `node:fs` module (also `fs`) accepts default, namespace and named
imports. Build a small executable with `./cfabric --gc-functions --exe -o copy copy.ts`.
The host linker drops unreferenced helpers. No Node installation is needed.

```ts
import fs, { readFileSync as read } from "node:fs";

function main(): void {
    if (fs.existsSync("input.dat")) {
        const bytes: Buffer = read("input.dat");
        console.log(bytes.length);
        fs.writeFileSync("output.dat", bytes);
    }
}
```

`readdirSync` lists UTF-8 filenames in sorted order. Pass
`{withFileTypes: true}` for `Dirent` objects with `name`, `parentPath` and
file type predicates such as `isDirectory()`. `statSync` follows symlinks
and `lstatSync` inspects the link. Both expose the same type predicates and
numeric `size`, `mode`, `uid`, `gid`, `dev`, `ino` and `nlink` fields.
`{throwIfNoEntry: false}` returns `undefined` for missing files.

Use the global `Buffer` or import `{Buffer}` from `node:buffer`. Construct
buffers with `Buffer.alloc(size, numericFill?)`, `Buffer.from(source)` (UTF-8
string, numeric array or buffer), or `Buffer.concat(list)`. Test values with
`Buffer.isBuffer(value)`. Buffers support `compare(other)`, `slice(start, end)`
and `subarray(start, end)`. The current read-only implementation copies slices.

`readFileSync(path)` returns a byte buffer with read-only indexing, `length`
and `toString()`. To read text directly use `readFileSync(path, "utf8")`.
`writeFileSync(path, data)` accepts strings and buffers. Text encodings are
limited to the literal names `"utf8"` and `"utf-8"`. Paths are strings.
The filesystem adapter includes directory operations, file descriptors,
copies and simple blocking read/write streams with `pipe()`. The
`node:fs/promises` module and `fs.promises` provide `stat`, `lstat`,
`readdir`, `mkdir`, `rename`, `rm`, `rmdir` and `unlink`. Some runtime
errors still terminate execution directly.

## Native execution

Use the built-in `console.log("text");` at the top level or inside a function.
It separates arguments with spaces and adds a newline. Use `console.error` for standard error. Use `+` to concatenate strings
with strings, numbers, BigInts, or booleans. A numeric sum on the right can be grouped
as in `console.log("Result = " + (a + b));`. Untagged template literals
support interpolation, nesting, and multiline text. They use the same
UTF-16 conversion and concatenation as `+`.

Functions accept up to sixteen parameters. A final rest parameter such as
`...items: string[]` occupies one parameter slot and collects all remaining
arguments into a new array, including an empty array when none remain.
Unannotated parameters and results
use the boxed `any` representation. The native `main` entry needs an explicit
result type.
Trailing parameters may be optional (`name?: string`) or have a literal default
(`delimiter = ","`). Object and array defaults can use earlier parameters
and are constructed afresh for each missing value.
A default supplies the parameter type when omitted, and
applies when the argument is missing or evaluates to `undefined`. Other
unannotated parameters use `any`. Native module spec signatures remain required.
`number` uses binary64 floating point, `boolean` uses `true` and `false`, and
`string` stores immutable UTF-16 text. Functions can return `void`. Calls can
refer to later functions or recurse.
For `any` values, `+` checks the runtime types and selects concatenation or
numeric addition. Dynamic values can hold numbers, BigInts, booleans, strings, `null`,
or `undefined`. Assignment from `any` to an explicitly typed value checks the
runtime type before using the native typed representation.
String concatenation folds constants at compile time. Runtime chains with a
known string result use a single allocation when materialized. When such a chain
goes straight to `console.log`, the runtime writes its parts directly.
Inside functions, use initialized `let` and `const` locals with optional type
annotations, assignment, blocks, `if`/`else`, `while`, classic `for` loops,
`switch`, `break`, `continue` and `return`. Cases use strict equality and
fall through unless control leaves the case. Wrap case-local declarations
in braces. Local updates include `+=`, `-=`, `i++` and
`i--` as statements or loop increments. Expressions
support `+`, `-`, `*`, `/`, `%`, `**`, bitwise operators, shifts, numeric comparisons, `===`, `!==`, `typeof`, `!`,
`&&`, `||`, `??`, and `condition ? yes : no`. Conditions use value truthiness.
Optional property and index access (`obj?.field`, `arr?.[i]`) skip the rest of
the chain on null or undefined. Type assertions (`as`) and postfix non-null
assertions are erased. Local names must be distinct
from active locals and functions. End declarations, assignments, call
statements, and returns with semicolons.

The CLI runs top-level call statements in source order, then calls
`main()` if defined. Give `main()` a `number` return type with a small whole-number
result to set the process exit status, or `void` for status zero. Embedded callers
can use `cf_compile_ts()` and `cf_get_fn()` to access functions through the native
ABI. Use `double` for `number`, C `bool` for `boolean`, and `int` for the
generated `main` entry point.

Use `./cfabric -c -o arithmetic.o examples/ts/arithmetic.ts` to emit a native
object for a unit that uses no TypeScript runtime helpers. Primitive aliases
and unions of literals of the same primitive type keep the scalar ABI.
`Number.isInteger` and `Number.isSafeInteger` on a typed number use native
floating-point instructions. For code that needs a runtime helper, `-c`
names the dependency and `--exe` compiles and links the runtime from the catalog.

Strings and arrays support `indexOf(value, fromIndex?)`. String positions count
UTF-16 code units. Negative array offsets count from the end.

Strings support UTF-16 indexing, `.length`, `.includes(text)`, `.slice(start, end)`
with optional numeric bounds, and `.trim()`. Arrays support indexing, `.length`,
single-item `.push(item)` returning the new length, `.filter(Boolean)` and
`.join(separator)` on flat arrays with an optional string separator.
Arrays also support `.slice(start, end)` and spread in literals such as
`[first, ...rest]`. Plain objects support shallow spread and `Object.assign`.
Local declarations can destructure flat object properties and rename them,
as in `const {values, positionals: files} = result;`.
Use `Math.min(a, b)` and `Math.max(a, b)` with two numbers.

Assignment expressions including arithmetic, bitwise and shift assignments
return the assigned value. Postfix `++` and `--` return the previous numeric
value. Targets may be variables, named
properties or computed keys on plain objects and dense arrays. An array
write can replace an item or append at `array.length`. Sparse writes are
unsupported. Comma expressions evaluate left to right and return the final
value. `void expr` evaluates its operand and returns `undefined`.

Classes support instance fields with optional literal initializers, constructors,
`new`, and synchronous or async instance methods. The receiver occupies one of the
sixteen argument slots. Method selection uses the class known at compile time,
including `this`, `new C()` and locals initialized from an instance. Fields
use ordinary object properties. Direct property assignments and updates
such as `this.pos++` are supported. Getter and setter bodies are compiled
as methods and invoked for direct property reads and updates.
Use `extends` with a previously declared or imported base class. A derived
constructor must call `super(...)` once before using `this` or executing
statements other than local declarations. An omitted constructor forwards
arguments to its base. Inherited methods dispatch calls on `this` to overrides
on the known receiver. Use `super.method(...)` to call the base implementation.
For repeated ordinary method definitions in JavaScript files, the final
definition determines the signature and body. TypeScript files reject
duplicates, and each class can have only one constructor.
The frontend recognizes constructor functions with static module-level
`C.prototype.method = function (...) { ... };` assignments. Use
`util.inherits(Child, Parent)` at module level and `Parent.call(this, ...)`
inside the child constructor. In JavaScript files, omitted untyped arguments
receive `undefined`. Class values expose a prototype for dynamic calls
such as `instance[method](arg)`. Static member support is limited.

Async functions, arrows and instance methods return settled promises.
Use `await` at module scope or in an async body. Invoke an async `main`
explicitly. The runtime supports `Promise.resolve`, `Promise.reject`,
`Promise.all`, `.then()`, `.catch()` and `.finally()`. Calls and reactions
run sequentially with blocking I/O. A `new Promise` executor must settle
immediately or through a queued microtask. There is no general event loop,
concurrent scheduling or unhandled rejection tracking.

Use `try { ... } catch (e) { ... }` or `catch { ... }` for explicit throws,
BigInt conversion and operator errors, and failed `execSync` commands.
Errors propagate through synchronous TypeScript
calls. `throw new Error(message)` and `throw Error(message)` expose `name` and
`message` to the handler. An uncaught error reports its message on stderr and
exits with status 1. A `finally` block runs on normal completion, return,
loop exits and exceptions.

## Shared libraries

Build a single TypeScript entry module and its imports with
`./cfabric -shared -o plugin.so plugin.ts` or `-dynamiclib` on macOS.
Load the library and call `void cf_ts_init(void)` before calling its exported
functions. Call `void cf_ts_fini(void)` when the host is done, before unloading.
The first initialization runs top-level statements in dependency order.
The final matching close releases module globals. Multiple host sessions
share one module graph, so serialize calls and balance each init with a fini.
Initialization after the last close starts with fresh module globals.
Shared libraries skip the CLI entry function and start with empty process.argv.

Include `<cfabric-ts.h>` from the host. A TypeScript `string` argument is
a borrowed `CfTsString *` valid for the duration of a call. Returning a
string transfers one reference to the caller. Use `cf_ts_string_from_utf8`
to copy bytes, `cf_ts_string_retain` to return an existing argument and
`cf_ts_string_release` when done. Free the copy from `cf_ts_string_to_utf8`
with `free()`. Pass a length pointer to preserve embedded NUL bytes or
`NULL` to reject them.

Import `NativeHandle` with `import type { NativeHandle } from "cfabric:native"`
in the entry module and the native spec. This borrows a host pointer without
converting it to a number. Pass it directly between typed functions within
the host call. Boxes, closures and optional arguments cannot hold a handle.

## Exact integers

Use an `n` suffix on decimal, hexadecimal, binary or octal integers, or
pass a string to `BigInt` to preserve every digit. `BigInt(number)` converts
the integer already represented by the double. Use `Number.isSafeInteger`
before conversion when the original digits matter. `Number(bigint)` can
round large values. Use `value.toString(radix)` for exact output in bases
2 through 36. Convert BigInts to strings before calling `JSON.stringify`.

Arithmetic requires two BigInts or two numbers. Ordered numeric comparisons
can mix them. Division truncates toward zero. Negative shift counts reverse
the direction and `>>` extends the sign. Use `BigInt.asUintN(bits, x)` before
shifting a fixed-width unsigned value. BigInts have no `>>>` operator.
`BigInt.asIntN(bits, x)` interprets the low bits as a signed integer.
See [bigint.ts](bigint.ts) for a 128-bit example.

CFabric compiles the C source in `src/runtime/ts/ts_bigint.c` into the native
runtime for both JIT execution and `--exe`. Values are immutable boxes
with a sign and a variable number of 32-bit words. Small values use native
word arithmetic. The compiler shares the arithmetic in `bigint.h` with the
runtime and folds bounded literal expressions into the read-only pool.
Runtime results use the same reference counting as other boxed values.

## TypeScript modules

Use relative imports such as `import items, {read as load, type Item} from "./items.ts";`.
The compiler resolves `.ts`, `.js` and extensionless paths beside the importing
file. An explicit `import type` needs no runtime file. Each dependency runs
once before its importer. Cyclic imports are diagnosed. Default exports can
be function declarations or value expressions. Native registry specs still
use a default import. Ambient variable and function declarations and
`declare global` blocks provide no runtime implementation. References to
ambient bindings need an implementation from the host. A shorthand ambient
module declaration such as `declare module "vendor";` supplies no runtime code.

Bare imports search ancestor `node_modules` directories, including scoped
packages. The resolver handles exact package exports with `import`, `node`
and `default` conditions, then `main` or `index` when `exports` is absent.
It checks for a TypeScript sibling before loading a `.js` file. JavaScript
dependencies use this same native frontend. For a JavaScript entry file
select it explicitly with `./cfabric --lang=ts path/to/entry.js`. Packages
must use the compiler's supported source subset. Package export patterns
and declaration files alone do not provide executable implementations.
Named re-exports such as `export {default as read} from "./reader.js";`
share the original binding. `export * from "./reader.js";` forwards named
exports and excludes the default. Explicit exports take priority. If two
stars expose different bindings under one name, explicitly re-export the
one you want. `export * as reader from "./reader.js";` exposes the module
namespace, including `reader.default`. Qualified reads resolve the original
bindings. Passing the namespace as an object takes a snapshot of its values
at module initialization.

Static CommonJS modules can bind a literal `require("pkg")` or
`require("./file").name` at file scope. Package resolution selects the
`require` condition for these imports. Assignments to `exports.name`,
`module.exports.name` and `module.exports` expose functions and values.
Named CommonJS exports can also be accessed through a default namespace
import. The compiler resolves these bindings ahead of time. CommonJS
modules can predeclare names with `exports.a = exports.b = void 0;`
and define each once. Unfilled declarations stay `undefined`. A data
descriptor such as `Object.defineProperty(exports, "__esModule", {value: true})`
also exposes a named value. In a CommonJS cycle, a child may bind a module
namespace already published by its parent, such as
`const data = require("./lib").constants;` after the parent has assigned
`exports.constants = require("./constants");`. An ES namespace import can refer
back to a module still being registered for calls to its exported functions
from function bodies. Literal `import("./part.js")` calls include the module
at compile time. Computed imports can only retrieve registered modules.
Other paths reject with `ERR_MODULE_NOT_FOUND`. Cyclic value reads and
named ES import cycles are unsupported.

A single parameterless function wrapping a module may be invoked with
`()` or `.call(this)`. A destructured require such as
`const {readFileSync: read} = require("fs")` uses the named exports.
A file-scope `var a, b;` can be followed by a static import or function
assignment. These bindings must be established before use and stay fixed.
Module-level functions and classes may also be assigned directly, including
`const C = class { ... };` and `module.exports = C = class C { ... };`.
A parameterless immediately invoked function can declare a class, install
getters and setters using `Object.defineProperty(C.prototype, "name", ...)`
and return that same class. The compiler checks the complete factory body.
Prototype assignments such as `C.prototype.prefix = "#"` and data descriptors
such as `{ value: shared }` initialize shared data once. Instances can shadow
writable prototype properties with their own values. Other factory statements
and dynamic property descriptors are unsupported.

A relative namespace import such as `import * as tools from "./tools.js";`
supports direct calls to exported functions and reads of exported constants.
Export lists can refer to later declarations and rename bindings, for example
`export {read, count as size};`. The CLI accepts an initial shebang and a
`"use strict";` directive.

Functions, initialized module-level `const`, `let` and `var` declarations, enums,
interfaces and type aliases can be exported. Imported bindings are read-only.
Comma-separated declaration lists may mix initialized and uninitialized
`let` or `var` bindings. Uninitialized variables start as `undefined`.
Simple local `var` declarations use function scope, including declarations
inside branches and repeated declarations of the same name. Enums accept string and numeric literals, including
hexadecimal numbers. Numeric members support
automatic numbering and reverse lookup.
The generated entry point initializes module constants, runs
top-level logs, calls the root file's `main`, then releases the constants.
Use that entry point for programs with module constants. Functions called
directly through the embedding API have no initialized module state.

Interfaces, inline object types, tuples, unions, `unknown`, `Record<K, V>`, arrays
(`string[]`, `readonly Item[]`, `Array<T>`, `ReadonlyArray<T>`) and type
aliases use the boxed representation. These
annotations do not perform structural type checking. Primitive annotations on
function boundaries still select the native ABI.

## Native modules

`native.ts` imports a module with methods implemented by C, Fab, and Vala. Run it
through the in-process linker or build an executable on a hosted ARM64 target.

```sh
./cfabric --profile=posix --link examples/ts/native.ts examples/c/ts/native/math.c \
  examples/ts/native/math.fab examples/ts/native/math.vala
echo $?  # 0

./cfabric --profile=posix -o ./native-demo examples/ts/native.ts examples/c/ts/native/math.c \
  examples/ts/native/math.fab examples/ts/native/math.vala
./native-demo
echo $?  # 0
```

The TypeScript module spec follows React Native's pattern of an exported interface
and a default export from a typed registry. The application uses an ordinary
default ESM import, and CFabric lowers each method call to a native symbol.
[React Native native-module introduction](https://reactnative.dev/docs/turbo-native-modules-introduction#1-declare-typed-specification)

`NativeModuleRegistry.getEnforcing<Spec>("native_math_")` binds each method to
the C symbol made by joining `native_math_` and the method name. An empty prefix
binds names directly, such as `abs` from libc. Export matching native function
signatures from the linked source files or objects. An embedded host can also
register functions with `cf_add_symbol()`.

| Spec type | C ABI | Fab | Vala with `--profile=posix` |
| --- | --- | --- | --- |
| `number` | `double` | `f64` | `double` |
| `boolean` | `bool` | `bool` | `bool` |
| `Int32` | `int32_t` | `i32` | `int` |
| `string` | `CfTsString *` | — | — |
| `NativeHandle` | `void *` | — | — |
| `void` | `void` return | `void` return | `void` return |

Pass numbers within the signed 32-bit range to `Int32` parameters. CFabric
truncates the fractional part toward zero and converts `Int32` results back to
TypeScript numbers. Relative spec paths resolve beside the importing file, or
from the working directory for inline source and `cf_compile_ts()`. The `.js`
specifier resolves to the corresponding `.ts` spec.
[TypeScript file extension substitution](https://www.typescriptlang.org/docs/handbook/modules/reference.html#file-extension-substitution)

To check the example with TypeScript's own compiler, include the declaration
for the built-in `cfabric:native` module.

```sh
tsc --strict --noEmit --module esnext --moduleResolution bundler \
  include/cfabric-native.d.ts examples/ts/native.ts
```

## Upstream compatibility tests

Run `make test-ts` for the local frontend suite. To compare real programs
under both the JIT and standalone native execution, pass one or more local
source directories to the upstream runner.

```sh
python3 tests/frontends/ts/upstream.py --utfmt ../utfmt \
    --stable ../node_modules/fast-json-stable-stringify
```

The runner uses [utfmt](https://github.com/trufae/utfmt) at `e816b7e`
with Deno and the npm package `fast-json-stable-stringify@2.1.0` with
Node. It runs the CLI on three inputs and checks the package's four
examples and sixteen tests. A small Tape adapter enforces the assertion
counts and strict equality checks in the original JavaScript test files.
The runner uses local sources and installs no dependencies.

Use `--env-replace /path/to/node_modules/@pnpm/config.env-replace` to
include the original TypeScript spec from version 1.1.0. The runner
prepends a synchronous Jest adapter, compiles the reference with `tsc`
and runs it with Node. The eight cases cover regular expression captures,
escaped placeholders, fallback values and missing-variable exceptions.

Use `--macho ../macho-ts` with checkout `ecb6092` and its Node type
declarations installed. The runner replaces the Vitest and assert imports
with a synchronous adapter and executes the original parser checks against
the bundled binary fixture. The fixture is read as data.

Use `--which ../node_modules/which` with `which@2.0.2` and its dependency
`isexe@2.0.0` installed. On macOS, the runner compares the original CLI's
exit status, stdout and stderr with Node for ten cases, including PATH
lookup, option handling, missing commands and mixed success and failure.

Use `--r2rea ../r2rea` with checkout `7c02eb52b` and its dev dependencies
installed. Six cases compare the argument parser, environment helpers and
result constructors with a fresh TypeScript build running under Node.
This exercises three source modules independently of the full CLI.
