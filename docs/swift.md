# The Swift frontend (S1 + S2)

`src/frontend/swift/swift.c` lowers a Swift subset directly to CFabric IR: no
generated C and no VM. Each `func` becomes a CFabric core, each parameter or
local is a flop slot (a struct occupies one slot per flattened field),
`if`/`while`/`switch` become labels and branches, and calls are ordinary
`OP_CORE_CALL` / `OP_ARG` nodes. `Int` is 64-bit like `swiftc`, so checksums
compare directly.

```sh
cfabric bench/swift/fib.swift        # 832040
cfabric --lang=swift -e 'var i = 0; var s = 0; while i < 10 { s = s + i; i = i + 1 }; print(s)'
cfabric --verilog --tb --lang=swift -e 'func fact(_ n: Int) -> Int { if n < 2 { return 1 }; return n * fact(n - 1) }; print(fact(10))'
```

## Language target

The frontend targets the current Swift language only. The macOS reference
toolchain for these checks is Apple Swift 6.4.2 with `-swift-version 6`.
Update the reference as Swift advances. The project does not maintain
older language modes. The features below describe the implemented subset.

## Standalone examples

Run these from the repository root. Each file also runs with Apple Swift.

| Command | Features |
| --- | --- |
| `./cfabric examples/swift/features/parcels.swift` | Generic shipping calculator, protocol conformance and enum payloads |
| `./cfabric examples/swift/features/scores.swift` | Optional parsing, dictionary updates and iteration over a snapshot |
| `./cfabric examples/swift/features/replies.swift` | macOS UUID lookup, one-shot replies and cancellation |

## Multiple Swift sources

Pass consecutive Swift paths in declaration order, for example
`./cfabric -o app Index.swift main.swift`. The driver combines the files
into one compilation unit. Use `--grow-buffers` if an input exceeds 1 MiB
or the combined sources exceed 4 MiB. A struct field can refer to
a later named type directly, as an optional or as an array element.
Concrete struct methods and getters, class methods and initializers,
static methods and free functions can refer to later types in their signatures. Other declarations, including
generic signatures, can require dependencies to appear first. Recursive value layouts are rejected.
Diagnostics identify the original path and line. Use `--` before program
arguments that end in `.swift`. This mode shares a single visibility scope
and entry point. It does not produce a Swift module for Apple tools.

For an explicit entry point, mark one concrete enum, struct or class with
`@main` and give it a `static func main()` with no arguments or result.
The method may be `async` or `throws` under the same inline execution rules
as other functions. Mixing this form with top-level statements is an error.

The frontend accepts `public`, `package`, `internal`, `private` and `fileprivate`
access modifiers and `final class` declarations. Package boundaries are
not enforced. `Sendable` and `@unchecked Sendable`
are marker conformances only. CFabric does not perform Swift's full concurrency checks.
Top-level code and main-actor contexts can construct and access supported
`@MainActor` classes. Other contexts can call their `nonisolated static`
helpers. There is no executor hopping. Actors also support nonisolated
static functions without a mailbox send.
Classes support nested concrete classes and enums, stored string literals, restricted
`private(set)` writes and fields whose simple type name is declared later.
Structs support read-only single-index subscripts and mutating getters.
For `@dynamicMemberLookup`, a read-only generic subscript can directly
forward `base[keyPath: key]` through a stored or computed struct property.
Declared members take precedence. General key path expressions and custom
forwarding bodies remain unsupported.
On macOS, the Foundation bridge supports `UserDefaults.standard.bool(forKey:)`.
Importing `UserNotifications` exposes `UNAuthorizationStatus` cases and raw
values, `UNUserNotificationCenter.current()` and `supportsContentExtensions`.
Use a bundled executable with a bundle identifier for the notification center.
The macOS `Observation` subset preserves `Observable` conformance and ordinary
storage for `@Observable` classes, including `@ObservationIgnored` properties.
It supports programs without observation tracking. The frontend does not
synthesize registrar calls or implement `withObservationTracking`.
`IOKit.pwr_mgt` provides assertion IDs and levels backed by checked `UInt32`,
the on/off constants and a zero success value represented as `Int`.
Power assertion functions remain unsupported.

`Range<Int>` and `ClosedRange<Int>` support stored bounds, equality,
`lowerBound`, `upperBound` and `contains`. A stored `id` can supply the
`Identifiable.ID` witness. Refined protocols can bind an inherited associated
type used by property requirements, as in `where ID == UUID`.

Structs and enums can nest concrete structs, enums and classes. Use a qualified
name such as `Tools.View` outside the enclosing type. Static methods and
initializers can use the short name inside it.
Concrete enums, classes and structs support static functions and read-only
computed properties such as `static var next: Int { current + 1 }`. Each
read evaluates the getter. On native targets, main actor isolation permits
stored static Boolean flags initialized with literals, empty typed arrays
and empty typed dictionaries. Structs and enums outside the main actor can
use `nonisolated(unsafe) static var` with a string literal. The caller must
serialize access to that storage. Computed setters remain unsupported.
The same types support `static let` constants with integer ranges, integer,
Double, Boolean and plain string literals,
integer and string arrays, string-to-string dictionaries and direct constructors such as `static let shared = Store()`.
Typed array literals can contain constructors and sibling constants, including
arrays of structs declared in later files. Trailing commas are accepted.
A static array can map a sibling array with a named closure parameter,
as in `static let names: [String] = items.map { item in item.name }`.
Without an annotation the transform assumes the source array type.
Appending through an indexed nested array of value types preserves
earlier copies of the original array.
An explicit result type also allows function calls and immediately invoked
zero-argument closures such as `static let answer: Int = { return 42 }()`.
These initializers and constructors run on first access and share one cached value
across callers in the inline runtime. This preserves reference identity for
class instances. Constructor arguments may reference sibling constants.
Static sets support chained `union` calls with sets, arrays or dictionary
keys. For example, `current.union(renamed.keys).union(legacy)` preserves
the original sets and removes duplicate keys.
Use qualified calls such as `Index.get(1)`. Static methods can reference
sibling members directly or through `Self`. Static constants are excluded
from instance layout and encoding.
A guard can bind optionals and run several statements before exiting.
Inside a loop, `continue` targets the enclosing loop even within a switch.
Integer literals accept decimal, binary (`0b`), octal (`0o`) and hexadecimal
(`0x`) digits up to `Int.max`. Integer and decimal `Double` literals accept
underscore separators, including in the fraction and exponent.
Decimal `Int(String)` returns nil on invalid input or signed 64-bit overflow.
`Int64` is distinct from `Int`. It supports signed arithmetic, comparisons,
compound assignment, `min`, `max` and explicit conversion to and from `Int`.
The frontend uses the same 64-bit representation for `UInt` and `UInt64`.
Typed unsigned literals accept the full range through `0xffff_ffff_ffff_ffff`.
Integer shifts (`<<`, `>>`) reverse direction for negative counts. Shifting
by 64 or more drops all original bits, preserving the sign for signed
right shifts. The `UInt64` subset includes `min`, `max`, unsigned division, remainder,
comparisons and decimal printing. Numeric literal syntax is still limited
to the nonnegative signed 64-bit range before applying unary minus.
Integer ranges support `contains`. Ranges formed with `UInt32` bounds
preserve the bound type during iteration. Ternary expressions evaluate
only the selected arm.

## Probing the pmai REPL

The [pmai build report](swift-pmai.md) tracks the first failures, the
Swift module boundary and the working hybrid build on macOS.

From the repository root, use a trusted sibling checkout. The first command
compiles the local Swift targets of the `pmai` product separately with CFabric.
The second also groups first diagnostics from individual files by target and
shows one source location per group. These are diagnostic reports. A successful
scan means the probe finished, even when some targets failed to compile.

```sh
python3 tests/frontends/swift/check_maicore.py ../pmai --repl
python3 tests/frontends/swift/check_maicore.py ../pmai --repl --scan
```

The probe uses a list of targets from `MaiCore/Package.swift`. It does not
run SwiftPM, resolve packages or link the objects. Missing types in an isolated
file may be declared elsewhere in the target. An accepted file may also have
its entire implementation excluded by conditional compilation.

On macOS, omit `--repl` to compare the MaiCore list index resolver and
selected chat and signal declarations with Apple Swift. Use `--scan` to
include isolated MaiCore diagnostics. To reproduce the first error across
the whole MaiCore target, pass its sources together.

```sh
python3 tests/frontends/swift/check_maicore.py ../pmai --scan
./cfabric -c -o build/MaiCore.o ../pmai/MaiCore/Sources/MaiCore/*.swift
```

## Dictionaries

Use `var scores: [String: Int] = [:]` or a nonempty literal. Typed struct
fields also accept `[:]` as a default. Keys can be `Int`, `UInt64`, `Bool`,
`String`, concrete `Hashable` structs or macOS Foundation `UUID` and file
`URL` values. Subscript reads return
optionals. Subscript writes insert or replace, and assigning `nil` removes
an entry. Dictionaries with equatable values compare by key and value
regardless of insertion order. A missing key differs from a key whose
optional value is nil. The subset includes `count`, `isEmpty`, `removeValue(forKey:)`,
`removeAll()` and iteration over `values`. `Array(d.values)` captures a
snapshot for iteration and does not provide general array operations.

A stored struct field can refer to a dictionary value type declared later,
including in another file. For example, `let state: [String: JSONValue]?`
can precede the declaration of `JSONValue`. The key type must already be known.

Lookup scans entries. Mutation copies the entries into the bounded field
arena, so copies retain their previous contents. Space is not reclaimed.
`keepingCapacity` is accepted as a hint and does not reserve space.

## Regular expressions

Use Swift 6 regex literals with the frontend's bounded ASCII strings.
Literals can appear directly in a call or in a `let` binding. The extended
delimiter `#/.../#` allows unescaped slashes.

```swift
let token = /(?i)[a-z]+\d+/
let path = "src/Foo42.swift"
print(path.contains(token))
print(path.starts(with: #/src//#))
print(path.firstMatch(of: token) != nil)
print("Foo42".wholeMatch(of: token) != nil)
```

The compiler uses string operations for plain patterns and embeds tables
from the shared regexp compiler for other searches. The subset includes
`^` and `$`, dot, character classes and ranges, `\d`, `\s`, `\w` and their
negations, grouping, alternation, `*`, `+`, `?` and a leading `(?i)`.
Group alternatives inside anchors, as in `/^(cat|dog)$/`. The table compiler
allows up to 63 consuming atoms and 127 live states. Unsupported patterns
produce a compile error. `firstMatch` and `wholeMatch` require an immediate
`== nil` or `!= nil` check. Match objects and captures are unavailable.

## Sets

Immutable sets of `String`, `UUID`, file `URL` and concrete `Hashable` structs support
array literals, construction from matching arrays, empty constructors,
membership with `contains`, `count`, `isEmpty`,
iteration and order-independent equality. Construction removes duplicates
by linear search in bounded storage. Iteration order is unspecified.

## Extensions

Concrete struct and enum extensions can add static functions, static
constants and instance methods, including mutating methods. The extension
may appear before the type. Extensions cannot add stored instance
properties or enum cases.

An extension of a generic struct may add instance methods under one
`where T == ConcreteType` or `where T: Protocol` requirement. The extension
can precede the struct declaration. Only matching specializations receive
the methods. Additional conformances and computed properties in these
extensions are unsupported.

## Protocol inheritance

A conformance list can name a protocol declared later in the compilation
unit, including another input file. Protocols can inherit properties and
non-generic methods from multiple parents. A concrete conformer can be used
through either interface, and a child protocol value can be upcast to a
parent. Shared ancestors contribute their requirements once. Cycles,
conflicting requirements and missing definitions are diagnosed.
Inheriting associated types or generic requirements is unsupported.

## Native Swift values and extensions

`Float` arithmetic rounds at binary32 precision. The frontend widens the
result exactly for transport in a 64-bit slot. Explicit `Float` and `Double`
conversions and contextually typed nested arrays such as `[[Float]]` are
supported. Concrete `Result<Success, Failure>` types use enum payloads for
`.success` and `.failure`. The failure type must conform to `Error`.

Struct extensions can define computed getters. String extensions support
getters including `fileprivate` properties scoped to a single input file.
String and Foundation UUID extensions can declare static functions.
Native types such as `URLSession` support instance method extensions.
On macOS, `URLSession.shared` supports creating suspended data tasks
and cancelling them. A `URLSession` parameter may default to `.shared`
or `URLSession.shared`. Network delivery remains untested.

Stored struct fields support typed key paths and reads via `[keyPath:]`.
Generic free functions taking `inout [T]` write back the array storage
and count. Arrays support inline `map`, `compactMap`, `filter` and
`firstIndex(where:)`. A stored Boolean field can serve as a filter key
path. `reduce` supports a scalar Int, Double or Bool accumulator with a
single expression using `$0` and `$1`. Integer arrays also support
`min()` and `max()`, returning nil for an empty array.

Value arrays of unmanaged structs support index-preserving `ArraySlice`
views with full, suffix and bounded ranges. Read-only slices support
iteration, subscripting, count, emptiness and start and end indices.
Assigning a mutable stored field through a local array subscript copies
the array storage, preserving earlier values and slices.

For unmanaged value arrays and slices, `.span` provides a zero-based
`Span<T>` with count and indexed reads. This uses the compiler's existing
slice storage. Swift's full nonescapable lifetime checking is incomplete.
Floating-point `rounded` accepts a `FloatingPointRoundingRule` parameter
and supports all six rules.

Free and static functions may end in one variadic parameter without
defaults or overloads. Calls accept up to 16 total arguments and pack
the variadic tail into an array, including optional and tuple elements.
Callback types can include local names such as `(_ id: Int) -> Void`.
Function defaults can use shared actor instances, integer bounds,
payload-free enum cases or a case with one unlabeled literal payload.
The compiler evaluates the payload when the caller omits the argument. On native macOS, file URL defaults accept literal paths or
`NSHomeDirectory()`.

`Decodable` and `Encodable` have independent checks for stored fields and
generic constraints. These checks do not expand the JSON decoder's set
of supported values.

On macOS, `CommandLine.arguments` snapshots the host process arguments as
`[String]`, including the executable at index zero. It uses NSProcessInfo and
the bounded field arena. In JIT mode the host process is CFabric itself.

On macOS, `ProcessInfo.processInfo.environment` produces a snapshot of
the process environment as a Swift dictionary. Each snapshot consumes
space in the bounded field arena. Class-bound protocol values retain
managed class instances through upcasts and optional storage.

A SwiftPM C header under an explicit include root can declare anonymous
integer enums and aliases of `uint8_t`, `int32_t`, `uint32_t`, `int64_t` and
`uint64_t`. An `@_exported import` resolves the same bindings as an ordinary
import in the shared compilation unit. Darwin also accepts a
`typedef void (*Callback)(...)` with one to six parameters of type
`int`, `int32_t`, `uint32_t`, `void *` or `const void *`. Static
noncapturing closures use one native argument per nullable raw pointer.
The importer does not bind arbitrary C functions.

## Cross-compiling Swift for Apple Silicon

A Linux host can emit a macOS ARM64 object with the Swift frontend.
For example, compile this file on Linux and link the object on a Mac.

```sh
cat > geometry.swift <<'EOF'
import CoreGraphics
enum Alpha: CGFloat { case full = 1, dark = 0.75 }
let size = CGSize(width: 4, height: 3)
print(size.width * Alpha.dark.rawValue == 3.0)
EOF
MACOSX_DEPLOYMENT_TARGET=13.0 ./cfabric --target=arm64-macos -c -o geometry.o geometry.swift
```

```sh
MACOSX_DEPLOYMENT_TARGET=13.0 cc -arch arm64 geometry.o -framework Foundation -lobjc -o geometry
./geometry
```

The Swift frontend implements selected SDK operations directly. Importing
a framework exposes only the declarations that the frontend implements.
Run the AppKit object tests from the repository root on Linux or macOS.

```sh
PYTHONPATH=tests/frontends/swift python3 -B -c 'import test_swift as t; t.check_arm64_appkit_objects()'
```

The test checks the Mach-O header and architecture on both hosts. On
Apple Silicon it also runs each program through the JIT and links and
runs the object. The broader framework tests live in
`check_macos_terminal_features` in the same file.

* AppKit support includes NSApplication, NSColor and NSFont, including
  failable named font lookup. Swift classes can directly subclass NSView,
  NSVisualEffectView, NSScroller, NSSplitView, NSTextView and NSButton. Buttons support
  a Swift `didSet` observer on `isEnabled`. Views expose `bounds` and `frame`
  and can register cursor rectangles with `addCursorRect`. Windows can
  invalidate these rectangles. Supported callbacks include
  hit testing, layout, resizing, drawing, cursor resets, backing layers,
  first responder changes, editing commands and selected keyboard and mouse
  events. Subclasses inherit main actor isolation. Native callbacks and
  `@objc` actions use Objective-C dispatch. Direct calls to a Swift coder
  initializer do not establish that AppKit can instantiate the subclass
  from a nib. Swift view subclasses can inherit fields and methods from a
  Swift-defined view, forward frame and coder initializers, and override
  supported AppKit callbacks. If neither class defines an initializer,
  frame construction initializes stored defaults in both classes.
  Views support `didSet` on `frame` and `isHidden`, an optional event argument to
  `acceptsFirstMouse(for:)` and method overrides across Swift view subclasses.
  Computed `@objc` Bool and Double properties can expose getters and setters
  to Objective-C. Construct the view from Swift to run Swift field defaults.
  Direct Objective-C allocation can leave these fields zero-initialized.
* NSWindow subclasses support buffered windows, style masks, levels,
  event delivery, first responder changes and frame constraints. NSSplitView
  subclasses can customize divider drawing, color and thickness. Selected
  drag callbacks use NSDraggingInfo and NSDragOperation. NSPasteboard
  supports string access and type selection on named and unique boards.
* Swift subclasses of NSWindowController can call `super.init(window:)`.
  NSViewController subclasses can call `super.init(nibName: nil, bundle: nil)`,
  assign `view` in `loadView()` and override `viewDidAppear()`. These controller
  subclasses require explicit initialization. Their coder initializer is
  limited to a `fatalError` path.
* NSEvent supports key codes, repeat state and optional character strings.
  The key event factory accepts key-down and key-up events with
  `NSEvent.ModifierFlags` and a nil graphics context. The same option set
  represents the current modifiers and those recorded on an event.
  Importing Carbon.HIToolbox provides selected virtual keys for arrows,
  editing and the numeric keypad.
* Views expose their optional window and its window number. Native find
  and select-all callbacks accept an optional sender. A menu item sender
  supports a conditional cast to NSMenuItem and reading its tag. NSAlert
  supports message text, informative text and synchronous modal responses.
* CoreGraphics includes CGPoint, CGSize and CGRect. The current AppKit
  graphics context exposes a CGContext for saving and restoring drawing
  state and setting antialiasing. NSImage supports drawing focus and
  NSBezierPath supports line segments, rectangles, dashes, fill and stroke.
  CoreText includes font registration, font sizes, color glyph traits and
  font table queries. Foundation includes Bundle, custom NSAttributedString
  keys, attributed string comparison and mutable attribute removal by NSRange.
* QuartzCore includes CATransaction, CALayer and CAMetalLayer operations.
  CoreVideo includes display link creation, display selection and start/stop.
  Display link output callbacks still require compiler work.
* Metal includes device lookup, shared buffers and 2D textures. MetalKit
  can load texture data. Device lookup can return nil on a headless Mac.

A successful object build checks code generation. Link and run on Apple
Silicon to test framework calls, Objective-C callbacks and object lifetimes.
The individual framework tests do not cover a full terminal renderer.

## Value structs and JSON on macOS

Concrete structs can contain up to 64 stored fields within the 768-word
flattened value limit and up to 32 instance methods including getters. An explicit initializer accepts named parameters and
a sequence of `self.field = expression` assignments. Parameter names, order
and types can differ from the stored fields. Defaults include integer, string
and Boolean literals, static constants, `nil`, `[]`, `UUID()` and constructor
calls with supported arguments. Typed fields and initializer parameters can also default
to a payload-free enum case such as `status: Status = .active`. Omitted
constructor arguments create fresh instances. Initializer defaults also
support `.init()`, `UUID().uuidString`, literal UTF-8 Data and enum cases
with a single numeric, Boolean, string or collection literal payload.
Nested cases such as `.object(["type": .string("object")])` are evaluated
when the argument is omitted. Methods can default an array parameter
to a type-qualified static constant. Native macOS also supports
noncapturing closure defaults with explicit parameter names.
Concrete structs conforming to `ExpressibleByStringLiteral` can implement
`init(stringLiteral: String)` to convert a plain string literal in a typed
binding, a static constant or a function argument. Interpolated strings and
values already bound as `String` do not receive this conversion.

A `RawRepresentable` struct can wrap a single stored `rawValue` of type `String` or `Int`
and supply a nonfailable `init(rawValue:)`. Default JSON encoding for
these wrappers emits the raw value. A `CustomStringConvertible`
struct can supply a computed `description: String` for printing and
interpolation. `Hashable` structs support equality and linear collection
lookup. A custom `==` and `hash(into:)` can select an identifier and
ignore stored callback fields. `Hasher.combine` accepts String, Int and
Bool. `finalize()` returns a CFabric-specific hash. Hash values differ
from Swift's randomized implementation.

Concrete extensions such as `extension Optional where Wrapped == Int`
and `extension Array where Element == Part` support instance methods,
including private helpers, file-scoped methods and overloads. For
`extension Array where Element: P`, the frontend specializes getters
and methods for conforming structs known after protocol validation.
Associated types such as `Element.ID` resolve separately per struct.
Generic struct methods and
their constrained extensions can use labeled defaults, throwing calls
and nonmutating methods with `inout` arguments. The compiler checks
the supported `inout` types after substituting generic parameters.

A concrete `OptionSet` struct stores one `rawValue` of type `Int`, `UInt` or
`UInt64` and supplies `init(rawValue:)`. Typed bindings and explicit struct
initializer arguments accept lists of options such as `[.read, .write]`.
Use `[]` for an empty default. Supported operations include equality,
`isEmpty`, `contains`, `union`, `intersection` and `subtracting`. Default JSON
encoding of an encodable option set emits the integer mask. Mutating
set operations remain unsupported.

A struct initializer can delegate with a single `self.init(...)` call.
The target evaluates field defaults. Cyclic delegation is rejected.
Struct initializers can overload by argument labels, including `_` and
separate external and local names. Calls must select a unique signature
after accounting for omitted defaults. When labels coincide the compiler
evaluates the arguments once and uses their types to select the overload.
A failable struct initializer can use local bindings and a guard that returns
`nil` before delegating. Throwing and failable initializers cannot be combined.

Concrete instance methods on structs and enums can overload by argument labels
and parameter types. Direct calls support exact matches, promotion to
optional parameters and trailing `nil` defaults. Protocol requirements and
default implementations can overload by argument count. Selection between
same-arity protocol requirements by label or type is unsupported.

A `Comparable` struct can implement `static func <` to supply all four
ordering comparisons. `ExpressibleByIntegerLiteral` uses an
`init(integerLiteral: Int)` initializer for contextual integer literals.

A concrete struct can define `static func ==` with two operands of its own
type and a `Bool` result. Equality comparisons also use this implementation
inside arrays, optionals and other equatable structs.

Concrete structs and enums support read-only computed properties with an
implicit getter or an explicit `get` block. Getters can read other getters,
stored struct fields and the `rawValue` of string enums. They take no space
in the stored layout or memberwise initializer.

Concrete struct stored properties can use `private(set)` or
`public private(set)`. The declaring struct can write them, and callers
can read their values. A `public internal(set)` property is writable
throughout the compilation unit. A `fileprivate(set)` property in a struct or
class restricts writes to the declaring source file.

A stored `var` can have a `didSet` observer. Direct assignments and compound
updates pass the pre-write field value as `oldValue` or the explicit observer
parameter. Initializing a field leaves the observer untouched. Struct methods
look up local names before implicit fields. A struct declaring `Equatable`
gets field-wise comparisons, including string contents and nested equatable
structs.

For two arrays, `zip(a, b).prefix { $0 == $1 }.count` counts matching pairs
until the first difference or the shorter input ends. The predicate can be
any supported single Boolean expression. `zip(a, b).allSatisfy { $0 < $1 }`
uses the same short-circuit loop.

Enum payloads can refer to concrete types declared in later files.
Arrays and dictionaries can break cycles between structs and enums.
Recursive inline storage is rejected.

Free functions, class methods and nonmutating concrete struct and enum
methods accept `inout` parameters for concrete structs, sets, `Int`, `Int?`,
`String` and `String.Index`. Pass a whole mutable variable with `&`. The
caller copies the fields in and writes them back on return. Passing the
same variable twice as `inout` in one call is rejected.

Concrete enums can derive `Equatable` when their associated values support
equality. Only the active case’s payload participates in comparison.
Nonthrowing, nonfailable enum initializers support labels, defaults, local
bindings and exhaustive `if`/`else` chains. Each path must finish with
`self = value`. A `guard` failure must also explicitly `return` after
assigning `self`.

Payload-free enums declaring `CaseIterable` synthesize `allCases` in
declaration order. Structs can supply an explicit `static let allCases`
array of their own type. Sets accept payload-free enums and enums whose
associated values support derived `Hashable` conformance.
Foundation's `LocalizedError` supplies nil defaults
for its four optional string properties. Concrete getters can override them.

String-backed enums support implicit and explicit case values, `rawValue`
and failable `init(rawValue:)`. A nested `enum CodingKeys: String, CodingKey`
can rename encoded fields or omit fields that have defaults. String coding
keys support `stringValue` and return `nil` for `intValue`.

Foundation `Date()` and `Date.now` read the macOS wall clock.
`Date.distantPast` and `Date.distantFuture` use the Darwin reference
intervals. Dates support
comparison, construction and conversion using `timeIntervalSince1970` or
`timeIntervalSinceReferenceDate`, plus `addingTimeInterval(_:)`,
`timeIntervalSince(_:)` and `timeIntervalSinceNow`. `TimeInterval` is a
`Double`. Default JSON encoding writes seconds since 2001-01-01 UTC with
up to 17 significant digits.

On macOS, `Calendar.current` supports day comparisons, component lookup,
date addition and date intervals. `DateInterval.contains` includes both
endpoints. `DateFormatter` supports calendar, time zone, locale and format
assignment for string output. The native ISO 8601 bridge supports
`Date.ISO8601FormatStyle(includingFractionalSeconds: true)` formatting and
parsing. A custom `JSONEncoder.dateEncodingStrategy` can call a named
function or static method that writes through a single-value container.

`Duration` uses signed 64-bit nanoseconds. Integer factories accept seconds,
milliseconds, microseconds and nanoseconds. Durations support addition,
subtraction, comparisons and literal parameter defaults. On native macOS,
`ContinuousClock.Instant.advanced(by:)` and `min` support deadline calculations.

The supported subset of `Any` holds `Int`, `Double`, `Bool`, `String`,
Foundation `NSNull()`, `[Any]` and `[String: Any]`. Use explicit collection
annotations for mixed literals. Values retain their concrete type for
`is` and `as?` checks. Numeric bridging and arbitrary Swift objects are
unsupported.

With `import Foundation`, `try JSONEncoder().encode(value)` produces immutable
`Data` for supported `Encodable` and `Codable` structs and enums.
String enums encode their raw values. Other enums require an explicit
`encode(to:)` that creates a single-value container and switches on
`self`. Each case must forward its single bound payload with `try
container.encode(value)` or call `try container.encodeNil()` for an
empty case. Recursive arrays and dictionaries of these enums are supported.
A default `JSONEncoder()` can also be stored in a variable or struct
field and reused with `try encoder.encode(value)`. Configuration properties
such as `dateEncodingStrategy` and `outputFormatting` are unsupported.
Synthesized encoding omits nil optional fields. A nil top-level optional
encodes as JSON `null`. A custom `encode(to:)` can create a keyed container
using `CodingKeys.self` and write stored fields once each. For nil fields,
`encode` writes `null` and `encodeIfPresent` omits the key. General control
flow and arbitrary encoding expressions are unsupported. Encodable fields
include `Double`, `Date`, `UUID`, `Int`, `UInt`, `UInt64`, `Bool`, UTF-8 `String`, string enums and nested encodable
structs. Arrays and String-keyed dictionaries encode as JSON arrays and
objects. Nonfinite numbers throw an encoding error. Recursive struct
encoding is unsupported. Read `data.count` or iterate over the bytes with `for byte in data`.
CFabric stages the output in a bounded buffer and copies one word per
encoded byte into the 16,384-word field arena. Actor handlers allocate directly encoded values in
a separate field arena of the same size. Neither arena reclaims space. Unsupported field encodings fail at compile time.
Decoding and the Foundation binary ABI are unsupported.

## Module type aliases

Top-level `typealias` declarations can name concrete types, including
specializations such as `typealias Row = Box<Int>`. A named target declared
later is resolved after the declaration scan. Signatures parsed before that
resolution still require the target to be known. Generic aliases are unsupported.

## Function references on macOS

Named, noncapturing free functions can take up to 16 arguments within
the flattened call limit and
return scalar or flattened values, other callbacks or `Void`. Stored callback
fields can be invoked directly. Async references such as
`@Sendable (ProviderEvent) async -> Void` require `await`.
Class and actor aliases such as `Host.Runner` can name a throwing callback
like `@Sendable (String) async throws -> String`. The usual `try` rules apply.
Scalar callbacks support optional invocation. Parameters may use `@escaping`
and `@Sendable`.
A synchronous `@MainActor` callback requires a main-actor context.
Captured environments remain unsupported. Generic free and static functions
can use `rethrows` with one synchronous throwing callback. The compiler
specializes the calling convention separately for throwing and ordinary
function references.

Static methods can use the enclosing type’s static literal constants
as parameter defaults, including qualified and unqualified strings.
Callback types may combine `@MainActor` and `@Sendable` in either order.
The frontend preserves actor isolation but does not check sendability.

Free and static functions may default a zero-argument `async -> Void`
callback to `{}`. Argument labels let callers omit this or a `nil` default
before a required parameter.

## Async streams on macOS

Concrete structs can conform to `AsyncSequence` and `AsyncIteratorProtocol`.
Call `makeAsyncIterator()` and use `while let` with `try? await iterator.next()`
to stop on either an error or the end of the sequence. The compiler checks
the iterator conformance, optional result and explicit `Element` aliases.
A mutating async method writes its receiver back even when it throws.
These checks do not provide general `for try await` lowering.

`AsyncStream<Element>.makeStream()` and
`AsyncThrowingStream<Element, Error>.makeStream()` return a stream and
continuation sharing one FIFO. Use `yield` as a statement, then `finish()`
or `finish(throwing: CancellationError())`. A mutable iterator drains
buffered values before observing completion or the terminal error.
An empty open queue blocks the calling thread on a semaphore. Only one
waiting reader is supported. The queue uses the bounded field arena and
does not reclaim drained nodes. Managed elements, termination handlers,
automatic task cancellation and buffering policies remain unsupported.

`Data` supports checked integer subscripts, `startIndex`, `endIndex` and
appending a typed `UInt8`. `URLResponse` stores an immutable URL, MIME type,
expected content length and text encoding. A stream preserves response
identity. On native macOS, `HTTPURLResponse` accepts a file URL, status
code, HTTP version and optional header dictionary. It supports
`statusCode` and case-insensitive `value(forHTTPHeaderField:)` lookup.
`URLError` supports construction from selected `URLError.Code` values,
code comparisons and `rawValue`. Typed error propagation and `userInfo`
are unsupported. This subset does not implement `URLSession` networking.

## Task handles on macOS

`Task { try await work(input) }` executes one expression inline and stores
its result in the bounded field arena. Handles can be copied, returned,
stored in structs and read repeatedly with `await handle.value`. Throwing
tasks require `try`. Explicit types accept `Task<Result, Never>` and
`Task<Result, Error>`. Failure carries a flag without an error object.

Copies share `isCancelled`. Calling `cancel()` marks the completed task
and leaves its result intact. There is no background scheduling, interruption
of running work or reclamation of individual task records.

## Task-local values on macOS

An `@TaskLocal static var` can have a nil optional default or an integer
or Boolean literal default. `Scope.$current.withValue(value) { expression }`
binds the property for nested calls and restores its previous value on
exit, including when a throwing call propagates cancellation. Async calls
execute inline. The implementation uses one binding per
key. Actor instances can read immutable defaults. Dynamic bindings
require inline execution without actor instances. Uninstantiated actor
declarations can coexist with bindings.

Free and static functions with one `isolated` actor parameter can be
called with top-level `await`. A synchronous nonthrowing body runs in a
single dispatcher case. It can access the receiver’s fields and call
its synchronous methods directly. Calls from other actors, nested actor
method calls and generic isolated methods remain unsupported.

## Async functions and checked continuations

Free functions, class methods, nonmutating struct methods and nonmutating
protocol requirements can declare `async`, `throws` or both. Calls run inline. Use `await` for async calls and `try` to propagate
`throw CancellationError()` through throwing callers. The compiler carries
a success flag alongside the result. A direct `try?` call yields an optional
and `try!` traps on failure. Task groups and general error handling are
outside this subset.

### Checked continuations on macOS

Use an explicitly typed closure parameter with `await withCheckedContinuation`
(`CheckedContinuation<T, Never>`) or `try? await withCheckedThrowingContinuation`
(`CheckedContinuation<T, any Error>`). The subset supports `resume()` for
`Void`, `resume(returning:)`, and `resume(throwing: CancellationError())`.
A second resume traps even through another copy of the handle. Cancellation
returns nil with `try?`, traps with `try!`, and exits with status 1 for an
uncaught top-level `try`.

CFabric runs the registration closure inline and waits on a Darwin semaphore.
This blocks the calling thread. A continuation that nobody resumes will wait
indefinitely. The implementation uses CFabric's object arena and does not
provide Apple's task scheduler, arbitrary thrown errors or Swift ABI interop.

## macOS frameworks and C calls

With `import Foundation`, ASCII strings support `trimmingCharacters(in:)`
with `.whitespaces`, `.newlines` or `.whitespacesAndNewlines`.

The [dice example](../examples/swift/dice.swift) uses the same source with
CFabric and Apple Swift. Run these commands from the repository root on macOS.

```sh
./cfabric examples/swift/dice.swift
./cfabric -o /tmp/dice examples/swift/dice.swift -framework Security
/tmp/dice
swift examples/swift/dice.swift
swift run --package-path examples/swift Dice
(cd examples/swift && ../../cfpkg run)
```

The JIT resolves `SecRandomCopyBytes` from Security.framework. For a native
executable, `-framework Security` passes the dependency to the system linker.
Repeat `-framework` for additional libraries. With `-c`, supply frameworks
at the final link step. See [SwiftPM import](cfpkg.md#import-swiftpm).

On macOS, `import Foundation` exposes `NSInteger` as `Int` and `NSNotFound`
as the maximum signed 64-bit integer. These bindings and the built-in
`String.replacingOccurrences(of:with:)` need no framework link step.
The macOS `NSLock` subset uses a zero-initialized Darwin unfair lock in
CFabric's bounded object arena. It supports `lock()`, `unlock()`, `try()`
and `withLock` with a nonthrowing expression or a sequence of statements
with an optional final return. Nested returns are rejected. This reference
is internal to CFabric and cannot be passed to Objective-C as an NSLock.
`NSRecursiveLock` uses native Foundation objects and supports the same
operations, including recursive acquisition. Instances are retained for
the lifetime of the program. General class destruction remains unsupported.
`JSONDecoder().decode(_:from:)` supports `Bool.self` and `Int.self` with
UTF-8 Data containing a JSON boolean or a signed decimal integer token.
A throwing struct initializer taking `Decoder` or `any Decoder` can read
those scalars through `singleValueContainer()`. Fractional and exponent
notation, keyed containers, arrays and objects remain unsupported.
`UUID()` generates a version 4 value with Darwin's UUID routines. UUIDs
support equality, printing and the uppercase `uuidString` property.
`URL(fileURLWithPath:)` accepts absolute POSIX paths and supports `path`,
`isFileURL`, `lastPathComponent`, `deletingLastPathComponent()` and
`appendingPathComponent(_:)`. The initializer and append method accept
an optional `isDirectory:` argument. Equality compares the UTF-8 path bytes
and `hasDirectoryPath`. Without a hint, CFabric infers directories from a
trailing slash or the root path and does not consult the filesystem.
The path retains its UTF-8 bytes without filesystem normalization. Trailing
slashes are removed except at the root. Relative literal paths are rejected.
Computed relative paths and appends exceeding the string limit trap.
Network URLs and `standardizedFileURL` remain unsupported.

On native macOS, `Process` uses NSTask. Arguments are passed individually.
A `Pipe` can connect process streams to `FileHandle` endpoints. Reading
`availableData` copies the bytes into Swift storage. Dispatch serial queues
and timer sources support creation, timer resume and cancellation. Timer
scheduling and event delivery are unsupported. Native DispatchWorkItem
supports `perform()`, `cancel()` and `isCancelled`. The Darwin `winsize`
value supports zero initialization and four UInt16 fields. Passing its
address to C still requires a compatible native memory layout.

On native macOS, `FileManager.default` supports `fileExists(atPath:)`
and `currentDirectoryPath`. `NSRegularExpression` supports throwing
construction, case-insensitive options, `escapedPattern(for:)`,
`pattern` and `numberOfCaptureGroups`. Match enumeration remains
unsupported.

On native macOS, `FileHandle(forWritingTo:)` opens an existing file without
truncating it. Use `try handle.seekToEnd()` before appending. The standard
handles are available through `standardInput`, `standardOutput` and
`standardError`. Both `try handle.write(contentsOf: data)` and
`handle.write(data)` accept `Data` from `Data(text.utf8)` or
`JSONEncoder().encode`. Mutable buffers support `Data()` and `append`. A write is bounded to 1,024 bytes. The unlabeled
write traps on failure. Throwing operations use the frontend's existing
success flag and support `try?` without a Foundation error object.
Use `try handle.close()` explicitly. Aliases share the descriptor and its
closed state. Automatic close, file reads and file creation are unsupported.

Line-based `#if`, `#elseif`, `#else` and `#endif` select code before parsing.
Conditions support `os(macOS)`, `os(Linux)`, `os(Windows)`, `arch`, `canImport`,
`swift` and `compiler` version checks (both target 6.4.2 with `>=` or `<`),
boolean literals, parentheses, `!`, `&&` and `||`. Undefined flags are false.
`arch` checks the selected target using Swift names such as `arm64` and
`x86_64`. `targetEnvironment` evaluates to false because CFabric has no
simulator or Mac Catalyst target.
`canImport` checks CFabric's built-in modules (Swift plus Foundation and
Security on macOS). It does not probe the installed SDK.

The Swift frontend recognizes one Security binding,
`SecRandomCopyBytes(kSecRandomDefault, count, &variable)`. The count must be
a literal from 0 through 8 and the destination must be a mutable 64-bit
`Int`. The compiler copies that word to stack storage and back, preserving
bytes outside the requested range. The sample checks the return status and
discards values 252 through 255 so each die face has 42 possible byte values.
On macOS, `NSString(string: text).length` uses Objective-C dispatch and
returns the UTF-16 code unit count. See [Objective-C](objc.md) for mixed
Swift, C and Objective-C programs. General SDK module imports, Swift
overlays and arbitrary Objective-C method calls remain unsupported.

For a separate C implementation, CFabric also accepts Apple's experimental
`@_extern(c) func add(_ x: Int, _ y: Int) -> Int` syntax. Use an exact C
symbol name. Swift `Int` maps to a signed 64-bit integer. On macOS, CFabric
also accepts [NSString parameters and results](objc.md) with Foundation.
Build both files with
`./cfabric -o /tmp/app main.swift add.c`. Apple Swift requires
`-enable-experimental-feature Extern` and a linked C implementation for
this declaration. The dice app needs neither.

## Subset

S1 (the five benchmark kernels use only this):

- top-level `func name(_ a: Int, ...) -> Int { ... }` (or unlabeled `a: Int`)
- `let` / `var` with reassignment, `if`/`else` (and `else if`), `while`, `return`
- integer literals, `true`/`false`, `+ - * / %`, comparisons, unary `-`/`!`,
  parentheses; comparisons and logical `!` produce `Bool`, arithmetic requires
  `Int`, and conditions require `Bool`
- top-level statements, `print(expr)` (`Int` with `%lld`, `Bool` as
  `true`/`false`)
- recursive calls

S2 additions:

- `switch` on `Int`, enums and optionals: `case 0:`, `case 1, 2:`,
  `case -1:`, `case .red:`, `case .circle(let r):`, `case nil:`,
  `case .none:`, `case .some(let x):`, `case let x?:`, `case 1?:`,
  `default:` (must be last), `break` (also breaks `while`). There is no
  implicit fallthrough. Optional payload patterns bind the unwrapped value
  (including struct/tuple payloads); optional literal patterns match a scalar
  `Int` payload. Pattern matching is recursive, so nested payloads such as
  `.some(.just(let v))`, `.some(nil)`, `.some(.some(let v))` and
  `.some((let a, let b))` work through nested enums, optionals and tuples.
- short-circuit `&&` and `||`: lowered through control-flow blocks so the
  right-hand operand is evaluated only when needed, including chained and
  nested expressions.
- `enum`: payload-free cases (`enum Color { case red, green, blue }`, values
  sequential, `Color.red` / `.red` produce enum-typed scalars) and payload
  cases (`enum Shape { case none; case circle(Int); case rect(Int, Int) }`).
  Construct with `Shape.circle(4)` or `.circle(4)`; switch patterns bind the
  payload with `case .circle(let r):` or `case let .rect(w, h):` (positional or
  labeled fields). A payload enum is laid out as a tag wire plus the largest
  case payload, so the discriminant and payload cross calls/returns/fields like
  any other flattened aggregate.
- optionals: `Int?`, nested `Int??`, enum/struct/tuple optionals, `nil`,
  `.some(expr)` / `.none` constructors (including `.some(nil)`,
  `.some(.none)` and nested `.some(.some(v))`), single or comma-separated
  `if let`/`if var` clauses (`if let x = a, let y = b, x > 0 { ... }`) with
  tuple destructuring (`if let (a, b) = pairOpt(n)`, nested patterns and `_`),
  `while let` / `while var` clauses with the same bindings and boolean
  conditions, postfix `!` force-unwrap, `x ?? fallback`, `== nil`/`!= nil` and
  optional equality, optional function parameters and returns. Unqualified
  `.none` resolves to optional nil, or to a payload-free enum `none` case when
  the target is that enum; enum cases named `some`/`none` can always be
  qualified (`Enum.some` / `Enum.none`). Clauses evaluate left to right and stop
  on the first failure. An optional is a tag wire plus the flattened payload
  wires, so `Int.min` is a normal value; force-unwrapping nil does not trap.
  S11a adds optional `String`/`[Int]` values across locals, parameters,
  returns, methods, protocols, generic fields and stored fields/enum payloads:
  payloads get private bounded storage like other aggregate values, optional
  `==`/`!=` compares String/array contents, `??` handles optional or non-optional
  fallbacks, and printing quotes nested String payloads. S12a extends this to
  arbitrary nested optional chains (`String??`, `[Int]??`, including
  `.some(nil)`/`.some(.some(v))`, nested bindings and equality) with recursive
  tag storage and payload copy masks. Native actors support String and optional
  String fields. Assignment and append preserve earlier reply snapshots.
- flattened value-semantics structs: `struct Point { var x: Int; var y: Int }`,
  memberwise initializer `Point(x: 1, y: 2)` (labels or positional),
  field read and nested field assignment (`p.x = 5`, `r.a.x = 7`),
  whole-struct copy/assignment, passing a struct by value to a function,
  returning a struct by value (and fields may themselves be nested structs,
  enums or optionals). Any aggregate whose flattened shape has more than one
  wire is returned through a transient global return buffer: the callee stores
  its wires and returns the buffer address, and the caller immediately loads
  them into SSA wires.
- reference classes (S4a): `class Name { var field: Type; init(...) { self.field = ... }
  func method(...) -> T { ... } }`, implicit `self`, field reads/writes, method
  calls, aliasing with reference mutation (`let b = a; b.field = 10` affects
  `a.field`), class optionals, and identity `===` / `!==`.
  Instance methods support overloads by labels, arguments and defaults.
  Classes can implement `Equatable` with an explicit `static func ==`.
  Objects use a bounded 512-word bump arena. Reference counts track
  classes with `deinit` and classes owning those references. Parameters
  and `self` borrow their arguments. Local copies, returns, stored fields,
  optionals, structs and active enum payloads retain managed references.
  The last release calls `deinit` before releasing the stored fields.
  Destruction does not reclaim arena space or break strong cycles.
  General ARC remains incomplete. Collection insertion and conversions
  to `Any` or protocol boxes reject managed references.
  Field defaults include signed integers, booleans and fresh macOS
  `NSLock()` and `UUID()` values. Foundation `Data` fields can snapshot
  UTF-8 bytes and append data or a byte literal. A class with defaults
  for every field can omit its initializer. Read-only computed properties
  accept a single expression or return statement, optionally inside `get`.
  Unqualified field references resolve to the instance after local lookup.
  A nonoptional lazy class reference can call a constructor with `self`.
  Each instance caches the result on first read. An earlier assignment
  bypasses the initializer. A Swift class can inherit from a previously
  declared non-final Swift class with an explicit initializer. This supports
  one level of inheritance, `super.init`, overrides of ordinary non-generic
  instance methods called through base references, and subclass then base
  destruction. AppKit view inheritance is described above.
- protocols (S4b/S4c/S4d, class/struct/enum conformers): `protocol P { func f(...) -> T
  ... }` declarations with method requirements; `class C: P, Q { ... }`,
  `struct S: P { ... }` and `enum E: P { ... }` conformance validation (all
  requirements must match signatures); methods on structs and enums
  (`p.area()`, `k.describe()`, implicit flattened `self`), including
  `mutating func` value methods with value-semantics write-back and nested
  field receivers; protocol-typed local variables, fields, parameters, returns,
  optionals and `.some(...)`/nil values; dynamic dispatch through a type tag
  plus pointer, selecting the conforming method at runtime. Class values carry
  their object pointer; struct/enum protocol values are boxed in the bounded
  object arena when converted, then loaded back for dispatch. The explicit
  `any P` spelling uses the same representation. `Error` is a marker
  protocol, so `any Error` values can be stored and passed between
  functions. Throwing calls still propagate only a failure flag. Both the object
  and field arenas are bounded 64-bit word arenas allocated through the shared
  `cfrt_pool8_alloc` helper; copies and zero-fill use `cfrt_block_copy8` /
  `cfrt_block_fill8`, so RTL shares one copy/fill loop per design. An exhausted
  arena traps explicitly instead of writing past its bound. S4c adds
  `mutating` struct/enum methods (including enum whole-`self` reassignment and
  struct field updates), mutating protocol method requirements, and protocol
  property requirements `var x: T { get }` / `{ get set }` implemented by
  stored class/struct fields and dispatched through the same tag switch.
  Read-only requirements also accept computed getters on structs, classes
  and enums, including getters that determine an associated type.
  Protocol calls and witnesses use argument labels to distinguish methods
  with the same name and arity. Read-only properties introduced solely in
  a protocol extension dispatch statically through the protocol type.
  A concrete type can shadow such a property.
  Class extensions can add nested types and convenience initializers
  that delegate to explicit initializers. Struct extension initializers
  preserve the synthesized memberwise initializer.
  Mutating struct/enum concrete methods return updated `self` plus the result
  through the return buffer; mutating protocol calls and protocol property
  setters rebox struct/enum existentials so copies keep their old value, while
  class conformers update in place. S4d adds protocol extensions
  `extension P { func f(...) -> T { ... } }` whose non-mutating bodies are
  default implementations for existing requirements. A conformer may omit a
  defaulted requirement; dispatch selects its concrete method when present and
  otherwise calls the extension body with a protocol receiver, including
  concrete-value calls and defaults that call other requirements on `self`.
  Getter defaults fill missing witnesses. Instance helpers declared only
  in an extension use static dispatch. Static functions using `Self` are
  specialized on demand for the concrete conformer.
  `mutating` default methods, extension constraints,
  `mutating` on class methods, protocol `let` properties/initializers,
  associated types, and nested protocol property assignment are outside this
  slice and diagnosed.
- On native macOS a named callback can take one `inout` struct or dictionary parameter.
  Pass a mutable local of the exact type with `&`. The return buffer
  carries the callback result and updated fields. Generic functions can
  infer their result type from a throwing callback's return type.
- actors (S5b/S5c/S5d, runtime-first on the Phase G actor layer): `actor Name {
  var field: Type; init(...) { ... }; func method(...) -> Int { ... } }`,
  flattened stored state that persists across messages, actor-isolated fields
  accessed via `self` inside methods, and top-level construction and calls.
  Initializers and methods take `Int` parameters. On native macOS they also
  accept file URLs, whose immutable path address and length travel together
  through the mailbox. Synchronous throwing initializers support `try`,
  `try?` and `try!`. The dispatcher replies with a success flag so an
  initializer that throws never returns a usable actor handle.
  Generic actor methods infer concrete types at the call site. Each
  distinct specialization and each declaration uses one of 192 method
  slots per actor. Generic handlers accept scalar values, immutable
  structs and optionals of supported types. On native macOS they can
  also receive strings, UUIDs and file URLs. String arguments are copied
  before sending. A parameter such as `Value: Encodable` checks the
  supported encoding subset. Labeled arguments with `nil` defaults can
  be omitted before a required argument. Actor extensions can add methods,
  computed getters and static helpers in the same compilation unit.
  Actors can declare nested structs
  and classes, including generic types such as `Entry<Value: Encodable>: Encodable`. Use
  `Entry` inside the actor and `Log.Entry` outside it. CFabric checks
  the concrete fields for encoding support when specializing the struct.
  Generic stored fields can refer to later types such as `Context?`
  if those types are declared before the first specialization.
  Concrete actor overloads use external labels and argument types.
  Method signatures and return widths resolve after model collection.
  Native calls support immutable value arrays as arguments and results,
  plus bounded value structs as results, including async replies. Actor
  messages can carry `Data`, `Float`, `Double` and dictionaries. Both keys
  and values must pass the same recursive checks as struct fields. Actor types can
  declare ordinary static constants and functions alongside shared
  instances. Fields can be read by name or
  through `self`. At normal dispatcher shutdown, after pending calls finish,
  `deinit` runs once per initialized instance. Skipped and failed initializers
  get no cleanup. This lifetime follows CFabric's fixed construction sites
  and can outlast the final Swift reference. Each construction site gets its own
  hardware instance (up to four per actor declaration and eight total).
  A unit can declare 32 actor types with up to 64 fields per actor.
  An additional initializer with distinct labels can delegate directly to
  the designated initializer using `self.init(...)`. A generic method can
  share its name with concrete overloads. Exact concrete matches take priority.
  Each field has its own slots, so reading a member only loads that field.
  Actor values carry the instance id, aliases (`let b = a`) share that instance, and
  each instance has a dedicated mailbox and flattened state slots in the shared
  `__actor_dispatch` FSMD. The dispatcher scans ready mailboxes from a rotating
  cursor (the same round-robin policy as `cfrt_actor_next`), executes the
  matching instance/method case, and replies through `cfrt_actor_send`.
  S5d adds queued calls and correlated replies: every request carries a
  32-bit token after its method header, and every reply echoes that token
  before the two-word (low/high 32-bit) Int result. `async let r = c.add(1)`
  (also accepted with an explicit initializer `await`) sends without waiting;
  `await r` drains the shared reply mailbox into an eight-entry pending table
  and returns that token's result, so results may be awaited out of order.
  Synchronous `await c.add(1)` uses the same token path with one outstanding
  call. The request is sent eagerly in source order; Swift instead starts the
  child task when the parent next suspends, so programs that observe actor
  state before awaiting a pending call can differ even though awaited results
  and final state agree. A reused `async let` site (for example inside a loop)
  waits for its previous token before overwriting the entry, and top-level
  scope completion drains any still-unawaited calls before the dispatcher stop
  header. The
  reply mailbox is depth 32, enough for the eight pending entries plus a
  synchronous call, so request backpressure never deadlocks against a full
  reply queue. Natively the dispatcher runs in a pthread so the main script and
  actor state machines execute concurrently; on RTL `main` and
  `__actor_dispatch` are two pipeline kernels connected by one `cf_fifo_*`
  mailbox per actor instance plus the reply mailbox. An actor can declare
  `static let shared = Counter()` with its own nonthrowing zero-argument
  initializer. Each static instance reserves a mailbox and initializes
  its state once on first access. Native actor initializers support labeled
  omissions of integer and Boolean defaults, actor constructors and
  conforming struct constructors for protocols inheriting `Sendable`.
  Supplying an actor handle skips construction and mailbox reservation
  for its default. Free and static functions also accept integer and
  Boolean literal defaults. String literal defaults are also supported. An immutable field such as
  `let sources = Sources()` reserves a child mailbox per parent instance
  on native targets. The caller initializes children before sending the
  parent initializer, including when a child type is declared later.
  Cycles and throwing child initializers are rejected. Child handles
  count toward both instance limits. Explicit construction, static instance access,
  method calls and `async let` require top-level code. Actor
  fields are isolated from the caller; calling a method on `self`, actor
  inheritance/protocol conformance,
  and construction beyond the instance bounds are diagnosed. Integer and
  Boolean literal defaults and payload-free enum cases such as `.off`
  initialize each instance before its initializer
  body runs. On native macOS, `ContinuousClock.now` defaults sample the
  clock during instance initialization. An actor with defaults for every
  field can omit `init`.
  Read-only computed properties run on the dispatcher when accessed with
  `await`. Native getters can return optional value structs. Stored fields
  accept `private(set)` and remain isolated. Native actors also support
  `nonisolated let changes = Signal()` for a class marked `Sendable` or
  `@unchecked Sendable`, including classes declared later. The caller creates one object per
  actor handle before sending the initializer request. Both sides read the
  same reference without a mailbox round trip. CFabric trusts the declared
  conformance. The class must synchronize its own mutable state.
  A nonisolated actor handle can instead be assigned once from an
  initializer argument. Use direct `self.field = value` assignments before
  control flow. On macOS, actor methods accept trailing empty async
  callback defaults such as `{ _ in }` for one ignored argument and a
  `Void` result.
  Mutable local sets and isolated set fields support `insert` and `remove`.
  Inserting an existing member returns it with `inserted == false` and
  skips allocating a new snapshot. Removal returns the optional old member.
  Isolated dictionary fields accept `[:]` and subscript updates. A field
  such as `[String: any Provider]` can refer to a protocol declared later.
  Empty dictionary defaults on classes and actors also allow later
  declarations of key and value types. Hashability is checked after lookup.
  Native actors construct struct defaults such as `var policy = Policy()` once
  per instance. The initializer must accept zero arguments.
  Mutable actor fields with an optional named type, value array or tuple start
  at `nil` and can refer to later model declarations.
  The dispatcher boxes conforming value types in its own field arena.
  Native actor initializers and methods accept structs and enums containing
  supported value fields. Argument widths are checked after layout, so a
  payload can refer to a type declared later. Queued calls copy arguments at send time. An explicit
  immutable snapshot avoids depending on when Swift schedules a child task
  that captures a mutable variable.
  Native blocking calls can pass strings and named callbacks
  (including optional callbacks), and return strings or tagged async and
  throwing results. Native replies also support `Bool`, `UInt64`, enums
  with integer or Boolean payloads and optional forms of these values. Only blocking calls read extra reply words after their
  matching token. Pending `async let` calls still require scalar Int replies.
  There is no preemption, no shared-memory access to actor fields,
  and no async task spawning beyond these serialized/correlated mailbox calls.
- Arrays of `String`, `Bool`, `UInt64`, `UUID`, file `URL`, concrete structs and
  enums use immutable storage in the field arena. They support indexing,
  `count`, `isEmpty`, iteration and equality for equatable elements. Mutable
  locals and isolated actor fields support `append`. Each append copies the
  prefix into a fresh snapshot in the bounded arena, so retaining an older
  value is safe. Actor fields can start with `[]`. An enum
  can contain an array of its own type, such as `case branch([Tree])`.
  Recursive enum values support traversal through pattern matching.
  Synthesized equality for recursive enums and structs follows nested arrays
  and dictionaries at runtime. Printing recursive enums is unsupported.
  A typed empty array can use `[]`. Only integer arrays support mutation.
- arrays (S6a/S6b/S6c/S6d/S6e/S6f): bounded `[Int]` values, array literals such as
  `[1, 2, 3]`, explicit `[Int]` annotations, `.count`, dynamic subscript reads
  and writes (`a[i]`, `a[i] = value`), and value-semantics copies
  (`var b = a`, `a = b`). An array value is a pointer plus a live count;
  literals fix a capacity up to 64 elements, while `.count` is the runtime
  count and is not necessarily a compile-time constant. Copies materialize
  immediately (there is no copy-on-write). Free functions can take `[Int]`
  parameters and return `[Int]`; unless the parameter is declared `inout`
  (S6d, below), the callee receives a private bounded copy of
  each array parameter, return values carry pointer plus count through the
  return buffer, and callers copy returned arrays into their own storage.
  Per-declaration storage lives in the data arena, so arrays work at top level
  and in ordinary functions, including inside `while` loops. Constant
  out-of-bounds indices are diagnosed when the capacity is known; dynamic
  out-of-bounds access has hardware/native subset semantics and tests keep
  indices in range. Arrays in actor programs, tuple elements and optionals
  are outside this slice and diagnosed; S9b adds array parameters/returns to
  methods and protocol requirements and S10a/S10b add stored array fields,
  enum payloads and protocol properties (see below). `print` of `[Int]`
  renders `[1, 2, 3]`. S6c adds `a..<b` and
  `a...b` ranges, `for i in range` loops, `for x in array` iteration and
  range slices `a[lo..<hi]` / `a[lo...hi]`. Slices materialize a fresh bounded,
  zero-based `[Int]` copy rather than Swift's index-preserving `ArraySlice`
  view, so they can be passed to `[Int]` functions but do not keep the original
  indices. `for-in` lowers to an index plus the existing branch/loop machinery;
  `break` works there. Per-site storage is reused across calls, so arrays in
  recursive functions are not part of this slice. S6d adds `inout [Int]`
  parameters on free functions: `func f(_ a: inout [Int])` called as
  `f(&values)`. The callee borrows the caller's pointer and live count instead
  of taking a private copy, so element reads and writes, `.count`, `for-in`
  and slices over the parameter observe and update the caller's storage. An
  inout parameter can be forwarded again (`g(&a)`), and `var b = a` inside the
  callee still makes a value copy. S6f completes the borrow: assigning a new
  array to an inout parameter (`a = [7, 8, 9]`, `a = src`, `a = make()`) copies
  into the caller's storage and returns the live count through the aggregate
  return buffer, so the caller observes the new length as well as the new
  elements, including through nested forwarding and early returns. Because a
  callee can change the length, a variable that has been passed `&` loses its
  literal capacity for later constant-index and slice diagnostics; those checks
  stay best-effort. Element borrows (`&a[i]`), overlapping `&a, &a` in one call,
  and `inout [Int]` on mutating methods,
  protocol requirements or actors remain diagnosed. Class methods and
  nonmutating value methods support array writeback. Recursive functions that only borrow their array
  through `inout` parameters work, because the callee allocates no per-site
  storage of its own. S6e adds the dynamic members `isEmpty`, `first`/`last`
  (`Int?`), `contains(_:)`, and the mutating methods `append(_:)`,
  `insert(_:at:)`, `removeLast()`, `remove(at:)` and `removeAll()`, which
  require an array variable receiver. Appends and inserts are guarded by the
  64-element physical storage, so growth beyond it is dropped (Swift grows the
  array); empty or out-of-range removals and inserts are guarded no-ops that
  return `0` where a value is needed (Swift traps). A count-changing method
  also invalidates the literal capacity for later constant-index and slice
  diagnostics, and mutating through an `inout` parameter updates the caller's
  length through the S6f write-back. Mutating calls are statement-shaped; using
  their `Void` result as a value is diagnosed.
- strings (S7a/S7b/S7c/S7d/S7e): the `String` type with UTF-8 literals and the escapes
  `\n`, `\t`, `\r`, `\0`, `\\`, `\"` and `\'`; locals, `let`/`var`
  bindings, value-semantics copies and reassignment; `+` concatenation;
  lexicographic `==`, `!=`, `<`, `<=`, `>` and `>=`; `.count` (characters),
  `.isEmpty`, `.hasPrefix(...)` and `.hasSuffix(...)`. A string value is a
  pointer plus a byte count, with one byte per word. The default capacity is
  64 bytes. A multiline literal or a longer literal selects 1,024 bytes for
  the compilation unit. More than 1,024 literal bytes in one string selects
  8,192 bytes. Extended delimiters work in single-line and multiline strings.
  In `#"a\s+\#(n)"#`, the regex escape stays literal and `n` is interpolated.
  Literals support
  `\u{...}` scalar escapes. Concatenation uses the checked field arena
  when the result exceeds the fixed buffer. String arrays support `joined()`
  and `joined(separator:)`. Each join measures the output and allocates it
  once in the same bounded arena. `.utf8.count` counts bytes.
  `.count` counts Unicode scalars, so combined graphemes can differ from Swift.
  `String.Index` is distinct from Int. The start and end indices,
  `index(after:)`, `index(before:)`, character subscripts and range
  slices use scalar boundaries. `formIndex(after:)` and `formIndex(before:)`
  update a mutable index using those same boundaries. Arrays preserve
  both endpoints of `Range<String.Index>`. A string can append a
  `Substring` using `+=`. `String` and `Substring` support
  `dropFirst` and `dropLast` with an optional nonnegative count. They
  return a `Substring` and stop at the empty slice. Counts use Unicode
  scalars, so combined graphemes can differ from Swift. Convert a slice
  with `String(slice)`.
  `Array(text.unicodeScalars)[...]` snapshots UTF-8 once. Copies of the
  resulting `ArraySlice<Unicode.Scalar>` advance independently through
  `dropFirst()` and `popFirst()`. Scalar values expose `value` as `UInt32`.
  Darwin Foundation whitespace and newline sets support `contains`.
  `.first` returns an optional `Character` holding a copy of the first scalar.
  `Character` literals and `Set<Character>` elements support one Unicode scalar
  per character. Extended grapheme clusters are unsupported.
  Equality compares bytes without Unicode normalization. Both labeled and positional
  tuples can include String values. S10a/S10b add stored String fields,
  enum payloads and protocol properties (see below). S7b adds string
  output: `print` of a
  String (literal, variable, concatenation or temporary) writes each character
  through a per-character output loop, and the separators and trailing newline
  of a print containing a string are written the same way, so native output
  matches `swiftc` byte for byte. Natively the characters go through libc
  `putchar`; in RTL the Verilog backend turns each call into a simulation-only
  `$write("%c")`, so printed text appears on the simulator's stdout while
  synthesized hardware drops it with no LUT or BRAM cost. Numeric prints keep
  their `PRINTF=` diagnostic form, so a mixed print differs in RTL by design.
  S7c lets free functions take and return `String`: each parameter receives a
  private bounded copy at entry, returns carry pointer plus count through the
  aggregate return buffer, and callers copy a returned string into per-call-site
  storage so repeated calls in one expression keep their own values, and like
  arrays, per-site storage is reused across calls so strings in recursive
  functions are outside this slice. S7d adds
  interpolation (`"n=\(n)"`, including nested interpolation, calls and
  multiple parts) and the `String(Int)` decimal conversion. Interpolation
  supports `Int` and `String` expressions; each part is concatenated with the
  same bounded string path, and integer formatting uses the existing unsigned
  div/mod ops, so it repeats the divider hardware cost whenever a program
  interpolates an `Int`. `Int.min` formats correctly via unsigned division.
  S7e adds `.contains(_:)`, ASCII `.uppercased()` and `.lowercased()`,
  `.replacingOccurrences(of:with:)` (left-to-right non-overlapping replacement;
  an empty pattern leaves the source unchanged), and string `+=`. All are
  bounded memory loops and clamp results to the selected capacity. Case conversion only
  transforms ASCII `a`–`z` / `A`–`Z`. `replacingOccurrences` mirrors the
  Foundation method rather than the Swift standard library, so its tests are
  native/RTL instead of `swiftc`-oracle cases. S9a adds String parameters and
  returns to concrete struct/enum/class methods (including mutating methods
  and class initializers) and to protocol requirements and default
  implementations: each parameter receives a private bounded copy at entry
  and returns travel through the aggregate return buffer and are copied into
  per-call-site storage. Stored fields and protocol properties are
  covered by S10a/S10b below.
- generic free functions (S8a): `func name<T>(_ x: T) -> T { ... }` with 1–4
  unconstrained type parameters, monomorphized per call-site type vector.
  Parameter and return types may include `T`, `[T]`, `T?` and `T.Type`. Passing
  `UInt8.self` to a metatype parameter binds `T` to `UInt8`. Supported
  constraints include `StringProtocol` and `FixedWidthInteger`. Generic
  tuple patterns, `inout T` and explicit `f<Int>(...)` arguments remain
  unsupported. Type arguments are inferred from the concrete
  argument types, conflicting or unbound parameters are diagnosed, and
  instances are memoized per `(generic function, type vector)` with a cap of
  64 instances. Generic functions may call other generics, recurse, and use a
  type parameter anywhere a type is allowed inside the body (`var y: T`,
  `[T]` when `T` is `Int`, etc.), with existing per-instantiation rules applying
  to the substituted type. Operators and members are checked per
  instantiation (for example `func twice<T>(_ x: T) -> T { return x + x }`
  works for `Int` and `String` instances and fails for `Bool` through the
  existing `+` diagnostic; `swiftc` would require a constraint on `T`). Each
  instance is an ordinary core in the netlist, so native and RTL need no special
  lowering, and unused generic definitions emit nothing.
- Static generic functions on concrete structs and enums specialize at the
  call site and can reference sibling static members. Arrays, sets and
  strings satisfy the built-in `Collection` constraint, including equality
  checks on `T.Element`. Only operations supported by the concrete type are
  available in the specialized body.
- generic methods (S8b): `func name<T>(...)` on concrete structs, enums and
  classes, including `mutating` struct/enum methods and class methods. Type
  arguments are inferred from the method arguments and instances are memoized
  per `(owner method, type vector)` with the same 64-instance cap and
  per-instantiation checking as S8a. Mutating methods reuse the existing
  write-back and aggregate return buffer paths, class methods use the receiver
  pointer, and recursive generic methods work through `self.method(...)`.
  Generic methods on actors and protocol extensions (except concrete/default
  protocol methods) and explicit method type arguments (`obj.m<Int>(...)`) are
  diagnosed (S11b adds methods on generic types, S13a adds generic
  initializers on classes, and S13b adds generic protocol requirements and
  generic protocol-extension defaults). With S9a/S9b, method instances may use
  `String` and `[Int]` parameter and return types (including for `T = String`
  / `T = [Int]` substitutions).
- generic types (S8c): monomorphized `struct Name<T>`, `class Name<T>` and
  `enum Name<T>` declarations with 1–4 unconstrained type parameters. Generic
  type applications (`Box<Int>`, `Pair<Int, Bool>`) instantiate concrete types;
  generic struct/class constructors infer type arguments from memberwise
  initializer or `init` arguments (`Box(value: 7)`, `Cell(5)`) or accept
  explicit `Box<Int>(...)`; generic enum cases use explicit type arguments
  (`Maybe<Int>.just(6)`). Fields, enum payloads, methods, mutating methods,
  class `init` bodies and conformances are specialized per instance and emit
  ordinary concrete methods/cores. Generic structs support one custom
  initializer with explicit type arguments, static computed properties,
  static functions, labeled overloads and methods returning `[T]`.
  Existing limitations apply per
  instantiation (recursive generic layouts remain diagnosed; with S10a/S10b,
  substituted String/array fields and enum payloads are supported alongside
  same-type method parameters/returns and generic methods inside generic
  types; S13a adds generic initializers), generic type arguments containing a
  type parameter in signatures/fields, and mixed generic type parameters are
  outside this slice.
- constrained generics and associated types (S8d): generic type parameters on
  free functions, methods and generic types may carry protocol constraints
  (`func f<T: P>(...)`, `T: P & Q`, or `where T: P`), validated against the
  concrete instantiation's declared protocol conformances. Protocols may
  declare `associatedtype Item` (with an optional `: P` constraint);
  conforming types provide `typealias Item = Type` or have it inferred from
  their matching property/method requirement signatures, and protocol
  requirements and generic signatures/bodies may use `Item` / `T.Item`.
  Associated types are substituted from the conformer's alias when a
  constrained generic is instantiated, and conformer validation checks alias
  presence, alias protocol constraints, method signatures and property types.
  Use source-declared protocols as generic constraints. Derived struct
  conformances have limited support as described above. Protocols with
  associated types cannot be used as existential types. `where` clauses
  support `T: P` bounds and same-type equalities (`T.Assoc == Type`,
  `T == U`), and multi-protocol associatedtype constraints remain outside the
  slice.
- method String and array values (S9a/S9b): concrete struct, enum and class
  methods (including `mutating` value methods, class methods and class
  initializers) may take and return `String` and `[Int]` values, and protocol
  requirements, extensions/default implementations and tagged protocol
  dispatch support the same signatures. String/array parameters get private
  bounded copies at method entry; String/array returns travel through the
  aggregate return buffer (with updated `self` words first for mutating
  methods) and callers copy each returned value into per-call-site storage.
  Generic method and generic type instances may therefore substitute
  `String` or `[Int]` for method parameters/returns (including constrained
  generic/associated-type instances), while tuple elements and optionals
  remain diagnosed in this subset, as do `inout` array parameters on methods.
- stored String and array fields (S10a/S10b): concrete and generic structs,
  classes and enums may store `String`/`[Int]` fields and enum payloads, and
  protocols may require `String`/`[Int]` properties; tagged dispatch reads and
  writes conforming fields with value semantics. Aggregate field values live
  in immutable arena blocks: constructors and field assignments materialize a
  fresh block holding the live count, so copied structs/enums share blocks
  safely until a field write replaces the pointer/count. Reads return the
  field value, mutations replace it, and method calls/returns copy as usual.
  String fields print quoted inside containers and `[Int]` values print with
  brackets. Generic type fields/payloads substitute `T = String`/`[Int]`
  correctly. S12b adds mutable field lvalues for concrete and generic
  struct/class String and `[Int]` fields, including optional fields through
  `field!` (and repeated `!!` chains): element assignment, mutating array
  methods, nested field paths and String `+=`. Field mutations allocate a
  private writable field-arena block, copy the live elements, and write the
  new pointer/count back to the owning struct slot or class field, so copied
  structs stay independent while class aliases observe field changes. Actor
  fields, tuple elements and rvalue field mutation remain diagnosed; `inout`
  on fields and mutating `self` from non-mutating methods are also diagnosed,
  and the fixed field arena bounds total aggregate field allocations.
- generic completeness (S11b): generic methods (`func f<U>(...)`) may be
  declared inside generic structs/enums/classes, with method type parameters
  instantiated per concrete owner instance and bodies seeing both the enclosing
  type's substituted parameters and the method's own arguments. `where` clauses
  support same-type equalities (`T.Assoc == Type`, `T == U`) alongside protocol
  bounds, checked at instantiation. Associated type aliases may be inferred from
  conformers' matching method/property requirement signatures (conflicting
  candidates are diagnosed); explicit `typealias` still works. Protocols with
  associated types cannot be existential values (S13a adds generic
  initializers on classes).
- generic initializers (S13a): concrete and generic classes may declare a
  single generic initializer (`init<U: P>(...) where ...`) with protocol
  bounds and same-type equalities, including associated-type projections
  (`U.Item == T`). Concrete-class calls infer initializer type arguments from
  their arguments; generic-class calls accept explicit `Box<Int>(...)` or
  infer both enclosing and initializer type arguments from initializer
  parameters, with every involved parameter checked. Initializer bodies see
  the instantiated outer parameters and their own generic parameters, and
  emitted instances are ordinary class-init cores with memoized per-instance
  bodies. Duplicate/overloaded initializers, generic initializers on structs
  and actors, and recursive generic layouts remain outside the slice.
- generic protocol methods (S13b): protocol requirements may be generic
  (`func f<T: P>(...) -> R`, with `where` bounds/equalities), and protocol
  extensions may provide a matching generic default implementation. Existential
  calls infer the requirement's type arguments, specialize the signature and
  dispatch by conformer tag; each conformer's generic method (or generic
  default) is instantiated and memoized per type argument vector, including
  mutating requirements on value conformers. Conformance validation compares
  the generic requirement and implementation signatures, constraints and
  equalities after associated-type specialization. Generic methods on actors,
  generic methods over protocols with associated-type existential values, and
  general standard-library protocol constraints remain outside
  this slice.
- tuples: `(Int, Int)` types, `(a, b)` literals, `.0`/`.1` field access and
  assignment, tuple parameters and returns, declaration destructuring
  (`let (a, b) = ...`) and assignment destructuring to existing variables
  (`(a, b) = pair(...)`, `(a, b) = (b, a)`, nested patterns, `_` wildcards).
  The right-hand side is evaluated before any destination slot is written, so
  swaps work. Tuple elements may have labels in types and literals.
  A result declared as `(red: Int, green: Int, blue: Int)` can return three
  positional values. Both `.red` and `.0` access the first element.
- function signatures are collected before bodies, so a function can be
  called before its definition and mutually recursive functions work natively
  (for example `even`/`odd`). Self-recursive and mutually recursive functions
  also work on RTL (see below).
- `Bool`: `true` / `false`, function parameters/returns, struct fields,
  `Bool?`/`Bool??`, equality and ordering comparisons, `!`, `&&`/`||`.
  Conditions (`if`, `while`) require `Bool`; arithmetic requires `Int`.
  Optional comparisons (`== nil`, `!= nil`, optional equality) return `Bool`.
  `switch` on `Bool` is diagnosed; optional Bool switch via
  `case nil` / `.some(let b)` works.
- `print` with multiple arguments and non-scalar values: structs print as
  `Point(x: 3, y: 4)`, tuples as `(1, (2, 3))`, payload-free enums as the case
  name (`green`), payload enums with values and declared labels
  (`circle(4)`, `box(x: 1, y: 2)`), booleans as `true` / `false`, optionals as
  `Optional(5)` / `Optional(true)` / `nil`, and multiple arguments are
  space-separated. Nested struct values use CFabric's canonical `Point(...)`
  spelling without Swift's module-qualified reflection prefix.

Flattened values including optional tags are limited to 768 words. Concrete
structs allow 64 fields and enums allow 128 cases. The compiler accepts up to
256 classes with 256 fields and 1,024 methods each, subject to the overall compiler limits.
Native struct and enum
methods pass individual receivers or arguments wider than 127 words by
address and copy them into private callee slots. This also applies to
calls through value witnesses. The combined argument count after this
conversion still has to fit the call ABI. Struct and enum initializers
also pass the widest operands indirectly until the call fits.

## RTL lowering

Non-recursive functions reach `--verilog` as ordinary cores; `sq(7)` synthesizes
`main` and `sq` with no `cfrt_*` module and Verilator prints `PRINTF=49`
(`RESULT=0`, because the script entry returns 0). Recursive functions also
reach RTL now: the Verilog backend detects self-recursive `OP_CORE_CALL`, emits
a synchronous single-port `rec_mem` call stack (32 frames), saves all flop
slots, live cross-block wires and a return call id per frame, and dispatches
back to the call continuation on return. `fact(10)` and two-call `fib(8)` match
native in Verilator.

Mutual recursion is lowered by merging each strongly connected component of
scalar 64-bit cores into one synthetic core with an entry-selector parameter,
rewriting calls inside the component to self-calls on that core, and leaving
each original function as a thin wrapper that forwards to it with its selector.
The merged core reuses the same explicit activation stack, so `even`/`odd`,
non-tail mutual calls with live locals, and calls from the component to external
helpers all work on RTL (`__cf_scc_*` modules). Components with local-memory
frames, non-64-bit signatures, tail-call lowering or other unsupported shapes
still get a clear mutual-recursion diagnostic instead of cyclic module
instantiation. Swift function names that collide with Verilog reserved words
(`use`, `input`, `wire`, `module`, ...) are emitted as stable collision-free
`cf_*` module names; testbench top modules use the same safe spelling.

Non-scalar `print` on RTL emits the scalar integer leaves as `PRINTF=` lines
in order (and prints nothing for case names, booleans or `nil`), while native
output matches Swift's textual formatting.

Mutating value methods and protocol properties also reach RTL. A mutating
struct/enum method returns its updated flattened `self` followed by the method
result in the shared return buffer; the caller writes the updated words back to
the receiver variable/field and reads the result. Protocol property gets and
mutating calls branch on the same type tag as method dispatch: struct/enum
existentials create a fresh boxed value on mutation, preserving copy semantics,
while class conformers update their arena object. The mutating-value and
protocol-property tests cover nested struct receivers, enum `.off`/`.on`
toggling, protocol get/get-set properties, mutating protocol requirements and
mixed class/struct conformers against `swiftc -O` and Verilator.

Protocol extension defaults also reach RTL. Each default body is emitted once
as a `__proto_default_<Protocol>_<Method>` FSMD taking the protocol tag and
pointer alongside the method arguments; tag dispatch calls the concrete
implementation when a conformer has one and falls back to that default core
otherwise. The protocol-default tests cover class, struct and enum conformers,
concrete default calls and defaults that call other requirements.

Bounded arrays also reach RTL when the program has no actors. An array value
is a pointer plus live count over fixed per-declaration storage in the data
arena; literal initialization, subscript loads/stores, parameter copies and
value copies lower through the existing 64-bit `OP_MEM_LD`/`OP_MEM_ST` path and
the shared memory port. Array parameters receive private buffers at function
entry, and array returns travel as pointer/count pairs through the existing
aggregate return buffer. The array tests run native, Verilator and Yosys with
literal initialization, indexed mutation, local copies, `while` sums, array
parameters, array returns, arrays returned through helper calls, range
`for-in`, array iteration and sliced-array copies. Range and slice loops lower
to the same branch and memory path as `while` and subscripting. Because actor
kernels are pipeline kernels without an external memory bus, arrays and actors
in one program are diagnosed rather than silently sharing memory.

Swift actors also reach RTL. `--verilog` emits `module main`, one
`module __actor_dispatch` FSMD, one `cf_fifo___cf_sw_actor_<Name>_<n>` channel
per actor instance and one `cf_fifo___cf_sw_actor_reply` channel, wired by
`cf_top`; the two pipeline kernels start together and the script sends the
dispatcher a stop header after draining pending async calls. Requests carry
`method, token, low/high args...`; replies carry `token, low/high result`.
`main` keeps the token counter and eight pending entries (token, ready, result)
in flop slots, while the dispatcher reads and echoes the request token. Native
execution starts the same dispatcher core in a pthread before the top-level
script and joins it after the stop header, so both paths exercise the same
mailbox send/receive/ready contract. The optimized backpressure loops use
conditional-branch fallthrough rather than an extra jump state, which keeps
the actor FSMDs compact enough for Yosys synthesis.
Actor methods can call ordinary scalar helper functions; aggregate helpers that
use the shared return buffer are rejected for RTL pipeline kernels because
concurrent FSMDs do not share external memory.

Not in the subset: live index-preserving `ArraySlice` views, tuple elements,
optional `[Int]` actor fields, mutable `[Int]` actor parameters,
rvalue field mutation, `inout` parameters on methods or aggregate
fields, array element compound assignment, string
methods beyond the S7e set and Unicode strings,
generic initializers on structs/actors, explicit generic type arguments in
calls, standard-library protocols, existential protocols with associated
types, closures, ARC, throwing functions, and the full Swift standard library.
Actor
calls are the restricted S5b/S5c/S5d subset above rather than general Swift
concurrency. Division by zero and dynamic out-of-bounds array/slice access use
the hardware semantics, unlike Swift's traps; the benchmark kernels and array
tests keep indices nonzero and in range.

## Verification

`bench/swift/{fact,fib,gcd,sumsq,primes}.swift` are the same five kernels as the
Lisp, Scheme and C suites; `tools/oracle.py` runs `swiftc -O` and the direct IR
lowering side by side and requires identical checksums.
`tests/frontends/swift/test_swift.py` (`make test-swift`) covers S1, the S2
cases (including tuple assignment, short-circuit operators, optional switch,
optional binding destructuring, nested optional patterns, optional `.some`/
`.none` constructors, Bool semantics, multi-clause `if`/`while let`, reference
classes, class/struct/enum protocols, protocol extensions/default methods,
mutating value methods and protocol properties, actors with state/init/mailbox
calls, multiple instances/aliases,
`async let` queued/out-of-order replies and loop-reused pending sites, bounded
`[Int]` arrays with indexed mutation, local copies, array parameters, array
returns, helper-function arrays, `inout` array element mutation, forwarding,
whole-array replacement and recursive inout fills, dynamic members and methods
(`isEmpty`, `first`/`last`, `contains`, `append`, `insert`, `remove`,
`removeAll`), UTF-8 `String` literals, concatenation, comparisons, `count`,
`isEmpty` and `hasPrefix`/`hasSuffix`, `contains`, ASCII `uppercased`/
`lowercased`, `replacingOccurrences(of:with:)` and string `+=`, string printing
(native stdout compared byte for byte, RTL stdout checked for the printed
text), string parameters and returns (in free functions, methods, mutating
methods, protocol requirements/defaults and generic instances), interpolation
and `String(Int)`, generic
free functions and
monomorphized instances (including per-instantiation operators and recursive
generics, with the generic oracle cases kept to valid unconstrained Swift),
generic methods on structs/enums/classes (including mutating and recursive
methods), monomorphized generic structs/classes/enums with inferred and
explicit type arguments, protocol constraints and associated types
(including `String`/`[Int]` associated-type conformers), String and array
method parameters/returns with value copies and return detachment, stored
String/array fields and enum payloads with value-copy independence, protocol
String/array properties, generic field substitution, array printing, optional
String/array values with nil/binding/`??`/content equality/fields/params/
returns and generic methods inside generic types, where same-type equalities
and inferred associated types, generic initializers on concrete and generic
classes, generic protocol requirements/defaults and existential dispatch,
nested optional `String`/`[Int]` chains, field/optional field lvalues with
element assignment and mutating array/String field operations,
ranges, `for-in`, array iteration
and slices,
mutual recursion, non-scalar/multi-argument printing, compared against
`swiftc -O` when it is installed), and Verilator runs of non-recursive,
self-recursive, struct-return, SCC-mutual, short-circuit, optional-switch,
nested-pattern, boolean-condition, multi-clause, optional-constructor,
Verilog-keyword-name, reference-class, protocol, mutating-value, multi-instance
actor, queued actor, protocol-default, bounded-array, array-parameter/return,
`inout`-array element/replacement, array-method, string, string-print,
string-function, interpolation, method-string, method-array, field, optional,
nested-optional/field-lvalue, generic-initializer, generic-protocol,
generic-method, generic-type, constraint/associated-type and range/slice RTL
with Yosys synthesis when installed.
The frontend is enabled in the Makefile build with `FRONTENDS` containing
`swift` (`CF_FRONTEND_SWIFT`, enabled by default); the embeddable meson build
sets it to 0.

## Frontend layout, diagnostics and malformed input

The Swift frontend is split under `src/frontend/swift/` without changing the
emitted IR:

- `swift_lex.c` — lexer, tokens and interpolation chunks
- `swift_types.c` — types, conversions and parser/type helpers
- `swift_generics.c` — generic functions/types, constraints and conformers
- `swift_lower.c` — IR builders, arenas, capabilities, calls and actor helpers
- `swift_expr.c` — expression parsing
- `swift_json.c` — JSON encoding of Swift value structs
- `swift_continuation.c` — checked continuations on Darwin
- `swift_aggregates.c` — arrays, strings, fields and optional aggregates
- `swift_url.c` — absolute file URLs and path operations
- `swift_file.c` — file handles, standard streams and byte writes
- `swift_stmt.c` — statements and pattern matching
- `swift_defs.c` — declarations, instantiation emission and validation
- `swift_diag.c` / `swift_limits.h` — diagnostics wrapper and central limits
- `swift.c` — pipeline orchestration

Micro diagnostics share `src/frontend/diag.c`: the first line keeps the existing
`path:line: language: message` contract, followed by the source line and an
optional caret when a column is supplied. Swift, Lisp and TypeScript set the
source in their pipeline entry points. Recursion limits (`SW_MAX_NESTING`) and
arithmetic-literal overflow checks turn deeply nested or malformed input into
diagnostics instead of stack overflow/UB. `tests/fuzz/fuzz_micro.py` (also
`make test-micro-malformed`) runs fixed malformed cases and deterministic
source mutations; it is intended to be run under `make asan` as well.

## Test tiers, fixtures and Q2

Swift test programs live in `tests/frontends/swift/fixtures/` (with expected
results in `expected.json`) rather than large inline strings. `test_swift.py`
selects independent tiers:

- `make test-swift` / `--tier fast`: native checks, diagnostics, fixture
  oracle/`swiftc` runs and malformed smoke tests.
- `make test-swift-rtl` / `--tier rtl`: Verilator parity, parallelized across
  `SWIFT_TEST_JOBS` workers.
- `make test-swift-synth` / `--tier synth`: Yosys synthesis cases plus
  `tests/performance/rtl_budgets.py` (node/code-size/Verilog/LUT/BRAM/time
  ceilings).
- `make test-swift-all` / `--tier all`: every tier.

Verilator and Yosys jobs are content-addressed under `build/test-cache/` using
the source, options, compiler stamp and tool versions; `--refresh-cache`
forces a rerun. `tests/frontends/micro/test_micro_q2.py` runs a multi-program corpus from
`tests/frontends/micro/q2/fixtures/` (scalar/control flow, aggregates, strings/arrays and
recursion), native/oracle checks for Swift/Lisp/TypeScript, diagnostics with
source excerpts, and Verilator parity for Swift/Lisp.

## Phase 3 exit audit

The initial-phase Swift subset (S1–S13b) is frozen. The Phase 3 audit passed a
clean `-Werror` build, fast Swift/oracle tier, expanded Q2 gate, malformed/fuzz
suite under ASan/UBSan, representative Verilator/Yosys tiers, runtime
capability tests, and cross-target smoke checks; emitted IR/Verilog from the
Phase 2 refactors matches pre-refactor snapshots. The readiness matrix,
measured Verilog/LUT/test costs, limits and deferred feature boundary are
recorded in [`M10_RELEASE_READINESS.md`](M10_RELEASE_READINESS.md#7-initial-phase-swift-exit-audit-phase-3).

## Next

Initial phase complete. Post-phase Swift work remains explicitly deferred:
standard-library protocols, Unicode strings, live `ArraySlice`, closures/ARC,
unbounded dynamic memory, and further standard-library breadth. Future backend
work can build on the tiered fixture/cache test infrastructure and shared
bounded-memory/runtime primitives.
