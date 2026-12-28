# Building the pmai REPL with CFabric

## Run the hybrid REPL on Apple Silicon

With a local Xcode debug build of pmai in `../pmai/MaiCore/.build`, run

```sh
make cfabric
python3 tests/frontends/swift/build_pmai.py ../pmai --smoke
./build/pmai-hybrid/pmai
```

The [builder](../tests/frontends/swift/build_pmai.py) combines the real
`MaiCommand/Main.swift` and `MaiCLI/MaiCLI.swift` entry declarations into
one Swift source, replacing the import with the local declaration. CFabric
compiles both entry bodies and a call to a C ABI adapter. Apple Swift
compiles the adapter, which starts `MaiCLI.run()` on the main actor.
The linker replaces the original `Main.o` with these objects and reuses
the remaining debug objects, including MaiCore and the REPL loop. The
result runs in one process. It does not launch the original executable.

This build requires debug modules with testing enabled, the matching
Xcode link file list, dependency checkouts and MLX resources. Changes to
the prebuilt modules need a new upstream debug build. The smoke test uses
a temporary home and checks `--version`, `/help`, `/version` and `/exit`.
Version 1.17.13 also ran interactively. The linker warned about duplicate
`_rust_eh_personality` in the tokenizers and Forwiroh archives.

## CFabric-only status

CFabric compiled all 147 MaiCore Swift files together on Apple Silicon
with pmai at `f9f5bfcb`. Run the following from the CFabric checkout.

```sh
make maicore
```

This produces `build/MaiCore.o` and `build/mai_winhttp.o` without SwiftPM,
Apple Swift or prebuilt pmai objects. Set `PMAI_DIR` to use a checkout
outside `../pmai`. The Swift object exports only `_main`.

A separate Swift caller can now use `import MaiCore`. With an explicit
`-I` source root, CFabric finds Swift files in the named module directory
and follows transitive imports. Imported sources precede callers in one
compilation unit. They still share a namespace and access visibility.
This example printed `MaiCore` on macOS. The system linker links the
CFabric objects with the system frameworks.

```sh
make maicore
mkdir -p build/maicore-check/import
d=build/maicore-check/import
cat > "$d/main.swift" <<'EOF'
import MaiCore
let headers = ProviderHeaders.parse(lines: ["X-Test: first", "X-Test: MaiCore"])
print(headers["X-Test"] ?? "failed")
EOF
./cfabric --grow-buffers -I ../pmai/MaiCore/Sources -c -o "$d/main.o" "$d/main.swift"
cc "$d/main.o" build/mai_winhttp.o -framework Foundation -framework CoreFoundation -lobjc -o "$d/run"
"$d/run"
```

### CLI object build in progress

```sh
make pmai-cli-object
```

This starts at the unmodified `MaiCommand/Main.swift` entry point. Set
`PMAI_CHECKOUTS` to the directory containing the dependency source trees
if they live outside `../pmai/MaiCore/.build/checkouts`. The target uses
local sources only and does not fetch packages. It compiles the three
CMaiTerminal C files and CMaiWinHTTP, then attempts `build/MaiCommand.o`.
The first Swift failure with these checkouts is a static generic
protocol method in Swift Crypto's `Sources/Crypto/AEADs/Cipher.swift:64`.
The parser stops at `static func seal`. The signature also uses typed
throws. The build has yet to emit the CLI object or link the REPL.

## Reproduce the build probes

```sh
make cfabric
python3 tests/frontends/swift/check_maicore.py ../pmai --repl --scan
./cfabric --grow-buffers -I ../pmai/MaiCore/Sources -c -o build/MaiCore.o ../pmai/MaiCore/Sources/MaiCore/*.swift
```

The [probe](../tests/frontends/swift/check_maicore.py) feeds each target's
unmodified sources to CFabric in sorted path order. The `pmai` executable
starts in `MaiCommand`, which calls `MaiCLI.main()`. Startup then reaches
`MaiCLI.run()` in `Startup/CLIStartup.swift` and `runREPL` in
`REPL/REPLLoop.swift`.

| Target | Swift files | Result |
| --- | ---: | --- |
| MaiCore | 147 | Compiled to a 13 MB arm64 Mach-O object. |
| MaiCLI | 120 | With only the local source root, the build reaches MaiOpenAI's external Crypto import. |
| MaiCommand | 1 | With the package roots above, compilation enters Swift Crypto. |

The standalone MaiPluginSDK object exports only `_main`. It cannot yet serve
as an importable Swift library. To exercise the SDK, compile a caller and
the unchanged source together. This native round trip prints
`req provider.models models 9` on macOS.

```sh
sources=../pmai/MaiCore/Sources
mkdir -p build/sdk-probe
cat > build/sdk-probe/main.swift <<'EOF'
let request = NativePluginRequest(id: "req", operation: NativePluginOperation.providerModels,
                                  kind: "models", payload: .integer(9))
let encoded = try PluginWireCodec.value(request)
let incoming = try PluginWireCodec.decode(NativePluginRequest.self, from: encoded)
print(incoming.id, incoming.operation, incoming.kind, incoming.payload?.intValue ?? 42)
EOF
./cfabric -I "$sources" -o build/sdk-probe/run "$sources"/MaiPluginSDK/*.swift build/sdk-probe/main.swift
build/sdk-probe/run
```

In a scan before source imports were supported, 24 of 147 MaiCore files compiled in isolation. This probe omits declarations
from sibling files, so missing types such as `AgentMessage` and `JSONValue`
also count as failures. The comparison suite runs
`MessagePinning.swift` unchanged with two conforming structs. It checks
String and Int identifiers, missing messages, filtered order and copies
made before mutation. On macOS, the suite also
runs the complete `AgentExecutionScope.swift` and verifies the default
working directory, a temporary task-local override and its restoration.
The Swift reference build needs the Swift macro server for `@TaskLocal`.
The suite also checks
`ListIndex.swift` and the complete `ProviderPolicyError.swift` against Swift.
The provider cases exercise optional fields, billing detection and joined
messages longer than the default string buffer.
`WebXDCPocketMaiBridge.swift` uses an extended multiline string. The probe prints
the script and compares all 2,871 output bytes with Apple Swift. The other five
accepted files across the package were four Windows implementations and an
AVFoundation implementation with their bodies excluded by conditional
compilation. That earlier scan stopped at imports for 111 of the 120 MaiCLI files. These are first
errors only. For example, 18 MaiCore files refer to `AgentRuntime` in an
extension without its declaration present. The type is an actor in
`AgentRuntime.swift`. CFabric collects actor extension methods and
getters even when the extension precedes the actor. Compiling just
`AgentDiagnosticHistory.swift` with `AgentRuntime.swift` still needs the
declaration of `AgentPID` at `AgentRuntime.swift:36`.

With `CFABRIC_SWIFT_TRACE_PHASES=1`, the 147-file build reaches
`swift-phase: codegen` after the actor handlers, deferred closures and
generic specializations. Large native actors use separate method handlers
to stay within the 16-bit wire limit. This build checks the combined
sources. It does not instantiate every generic or exercise every runtime
path. Tasks including `Task.detached` use eager execution, and concurrent
scheduling and priority handling remain incomplete.

Local native probes ran the redirect policy with synthetic responses.
A 303 changed POST to GET and cleared the body. A 307 preserved POST and
its body. Both retained the same-origin authorization header, and the
policy rejected changes of host or port. A separate probe ran
`ProviderHTTPTransport.body(of:)` on a five-byte memory stream. No live
HTTP transfer was tested. Repeated byte arrays and stream reads use a
bounded pool of 131,072 elements. A successful read copies the destination
to preserve snapshots. Large streams and concurrent use of shared arenas
still need work.

The extracted `ReminderDate` parser and formatter round-tripped UTC
timestamps with and without fractional seconds and rejected an invalid
leap day.

Function-local `async let` calls currently execute inline. The provider
status code can await multiple results together, but the requests run
sequentially.

The native tests check HTTP status and header lookup using locally
constructed responses, plus selected `URLError.Code` values. They do
not exercise network delivery or the full redirect policy. Actor tests
check data snapshots, floating-point fields, dictionaries and arrays
of value structs across calls.

The probe compares the original `MessageContentFilter.skipTagWhitespace`
and `isTagWhitespace` methods with Apple Swift, including a multibyte
character after whitespace and a cursor that reaches the end. It also
runs `ModelUsage.accumulate` with absent and present optional counts.
These checks exercise writeback through `inout String.Index` and
`inout Int?` respectively.

On macOS, the suite runs all of `ChatDatePresentation.swift` against
Apple Swift. It checks grouping and timestamps using native calendar
operations, week intervals and localized formatting. Another probe
extracts `MaiJSONCoding.encodeFractionalISODate` from `ChatFileStore.swift`
and compares the encoded bytes for an array of dates. Separate frontend
tests cover the signed 64-bit arithmetic used in `DiskUsage` and the
deadline calculation in `MaiFileLock.acquire`.

The probe compares both original `ModelUsageTotals` key-path sum
overloads using a reduced two-field model. It also checks the unchanged
`ContextUsage.effectiveWindow` function with absent, nonpositive and
competing limits. A separate actor regression runs a synchronous
`isolated` function on two different instances. The complete
`AgentProcessTools.setPaused` body and its call from another actor still
need support. The slice tests preserve message indices and snapshots
across a return. The full prompt builder also needs optional and array
`flatMap` and reverse predicate lookup.

The comparison suite exercises the original `Optional<TokenUsage>` merge
methods with the stored fields, initializer and estimate factory from
`AgentModels.swift`. On macOS it also checks the original
`ContentRedactor.Rule` initializer with literal, regex and invalid inputs.
Matching and replacing text through the full redactor remain unsupported.

The native macOS subset allocates `NSObject` subclasses and registers
URLSession delegate conformances with the Objective-C runtime. Tests
compare inherited protocol membership, identity and destruction order.
Swift method dispatch from Foundation delegate callbacks is still missing.
The compatibility types in `LinuxURLSessionBytes.swift` also need concurrent
stream delivery and cancellation.

The comparison suite runs the original `ChatRecord` extension with a
concrete record type. It checks ordering and merging by UUID, including
timestamp ties and empty input. On macOS it also exercises the original
`LaunchGate` with `open()` before `wait()`. Concurrent waiting remains
untested.

The include path exposes SwiftPM C target headers such as
`CMaiWinHTTP/include`. The importer reads simple anonymous enum integer
constants and selected void callback typedefs. A reduced static closure
using the real `MaiWinHTTPCallback` signature matched Swift for null and
non-null pointer arguments and 32-bit integer limits. The WinHTTP functions
and the actual callback body still need support. The native
macOS process and pipe tests exercise argument boundaries, launch errors,
stream redirection and UTF-8 output. The URL tests cover file URLs and
selected URLProtocol overrides. On macOS tests create suspended data tasks
through `URLSession.shared` and cancel them without starting requests.

The configuration record occupies 209 words. A 210-word regression test
checks copies, mutation, free function arguments, generic methods and
protocol dispatch. The 698-word `AgentRuntime.RunState` fits the
768-word limit. A 700-word regression checks copies, mutation and indirect
arguments. Adding an optional tag to a 768-word record exceeds the limit.
The initializer for `AgentChat` requires indirect arguments even when no
single parameter exceeds the call limit.
Separate tests exercise nested Float arrays, concrete Result cases,
file-scoped String getters and computed struct extension properties.
Static UUID extension functions can be declared and called. The full
`UUID.stable` body with a local function and unsafe byte access remains
untested.

The comparison suite runs the original `LiteralParser` initializer,
whitespace loop, mutating end check and token consumer on copied slices
with multibyte input. The rest of the literal parser, including JSON
decoding, remains outside that test. A second probe uses the complete
`MaiArchiveSection` enum to check the order of `allCases`, set membership,
insertion, removal and copying.

Native tests for the types used in `LinuxURLSessionBytes.swift` cover
buffered stream delivery, terminal errors, byte indexing and response
metadata. They do not run a URL session or a concurrent producer.
See the [Swift subset](swift.md) for the limits of stream support.

Two comparisons exercise complete classes from MaiCore. The
`ChatTranscriptPin` probe substitutes a logging implementation of
`ChatStorageAccess` and copies a reduced snapshot. Clearing the first copy
leaves the pin alive. Releasing the last copy calls `unpin` exactly once.
The `ChatHistoryChanges` probe checks copying, equality and dirty ranges
using the class's lock and Foundation values.

Reduced native tests cover nested lock owners, recursive locking, integer
range bounds and generic `rethrows` functions. They do not execute the
storage backend. The scan passes the generic `ChatFileStore` declaration,
including its initializer, overloaded methods and static properties.
Custom `init(from:)` tests decode single booleans and decimal integers.
`AgentChat` uses a keyed container and nested records.
Full chat decoding, date strategies and file operations remain open.

`AwakeController` uses `@Observable`, main-actor callbacks and power
assertions. The frontend supports models without observation tracking and
the IOKit assertion types and constants. It cannot yet acquire and release
sleep assertions or run the controller's captured callbacks. Compiling that
file alone first reports an unresolved `LocalizedError` protocol.

The declaration pass accepts the generic
static method `resolvedName<Names: Collection>` in `AgentPrompts.swift`,
including `Names.Element == String`. Instantiating its original body with
`[String]` still fails at `names.contains(requested)`. It also uses
`filter` and Foundation's `caseInsensitiveCompare`. Both high-bit
`UInt64` seeds in the following UUID extension now parse.

`RunBudget` uses scalar actor defaults, computed properties, a restricted
setter, `TokenUsage` arguments and a `ContinuousClock.now` default. Native
tests with reduced models also cover `nonisolated let` references to
Sendable classes and optional enum replies. Each actor instance has its
own shared reference. Queued arguments are copied at send time, so a
mutable capture can differ from Swift's scheduled child task.

CFabric records the overloaded `run` signatures in `AgentRuntime.swift`
and defers model layout. Native examples cover message arrays, struct
results, optional process IDs, Boolean flags and labeled overloads.
Actor static constants and functions can coexist with a shared actor.
Actors accept 128 nested types and static members combined. The dispatcher
supports 192 methods per actor. A 192-method example
confirmed dispatch to the first and last methods.

The declaration pass accepts the generic `AgentTodoList.updateFile`
signature. A reduced example calls a throwing callback with an `inout`
struct and infers the generic result. The full body also needs Foundation
file operations and locking. The declaration scan
accepts the static array transform in `AgentTodo.swift`. A reduced test
maps structs and checks the original array. It does not exercise the full
nested JSON schema edits.

Other reduced tests cover the transcript subscript, appending to nested
conversation turns, and nonisolated static methods. The scan passes
`AppleReminderNotifications.swift` with a forward reference to
`ReminderStore` and a nested error enum. A bundled macOS executable built
by CFabric read `UNUserNotificationCenter.current().supportsContentExtensions`.
Authorization requests, scheduling and delivery remain untested.

The supervisor field and initializer signature are now recorded for later
resolution. In reduced native tests the initializer accepts a default
approval handler, a supervisor declared later and a Boolean flag. Supplying
a supervisor shares its identity across runtimes and skips reservation of
the default mailbox. Omitting it constructs an independent supervisor.
The real initializer and the full event payload still need verification.

Before this point CFabric records the child actor constructor, nested
types, dictionaries, optional caches, `InternetAccessPolicy()`, optional
strings, enum defaults and optional store references. Reduced tests cover
string snapshots across updates, a later enum with a `.balanced` default
and later actor, class and struct types. The enum test omits the unsupported
`CaseIterable` conformance. The real forward references and initializer
bodies still await a complete declaration pass.

Reduced native tests cover a registry with a later protocol declaration,
nested classes and structs, and independent struct defaults. For a field
like `let indexedSources = IndexedSources()`, the caller initializes each
child before sending the parent initializer. The test uses the same
32,000,000 capacity default as MaiCore. Children count toward the limits
of four instances per type and eight overall. The dispatcher loads fields
individually and supports up to 64 fields per actor within its storage
limits. Calls between actors remain unsupported.

The declaration pass accepts the `Task<AgentResult, Error>` field in
`AgentProcessTools.Launch`. Supported task expressions run immediately.
Copies of a handle share the result, failure flag and cancellation state.
Cancellation marks the handle after execution. Interrupting running work
and reclaiming task storage remain open.

The probe compares both versions of the planning instructions in
`SystemPrompt` with Apple Swift, including interpolation and replacement.
Static constants can reference later declarations. The limit is now 512
constants per compilation unit. CFabric also accepts the `Set<Character>`
prefixes in `AgentPrompts.swift` for single Unicode scalars.

The probe extracts `PmaiCommandHost` and substitutes `CancellationError()`
for `PmaiCommandError.noRunner`. It checks installation of an async throwing
string callback, a successful command, removal and the missing-runner path.
The runtime currently propagates a failure flag without a typed error payload.
Another probe uses the original `AgentProcessTools` constants to check the
union of current, renamed and legacy tool names against Apple Swift.

## Work needed for a native build

1. **Compile a library and import its public declarations.** Start with
   `ListIndex.resolve` called from a separate target. On macOS, `nm -g`
   on CFabric's standalone `ListIndex.o` shows only `_main`. Apple Swift
   exports the mangled resolver and type metadata with `-parse-as-library`.
   A CFabric module needs a library mode, exported symbols, type information
   and binary module resolution. Reusing SwiftPM objects also requires compatible
   calling conventions and value layouts, or explicit C bridges.
2. **Handle static initialization and model declarations.** The constructor
   at `AgentContextTools.swift:290` now matches Apple Swift with a reduced
   five-field model, including sibling constants, concatenated strings and
   `Set(toolNames)`. The declaration pass now accepts the typed closure
   at line 328 and the `[ToolDefinition]` array at line 346. The probe
   compares the unchanged array against Apple Swift with reduced models
   and stand-ins for `recallDefinition` and `messagesParameter`. The declaration
   pass also accepts the nested struct and enum at lines 563 and 679.
   CFabric defers the value type of `[String: JSONValue]?` in
   `AgentConversationContext.swift:16` until field layout. The complete target passes this
   phase. A separate probe takes the seven case
   declarations from `AgentModels.swift` and compares recursive equality
   and a recursive sum with Apple Swift. A second comparison includes the
   original `encode(to:)` method and checks the resulting JSON for all seven
   cases. The declaration pass records both enum initializers and accepts
   the `Any` return type of `jsonObject`. Initializer signatures and bodies
   are checked later. End-to-end JSON round trips through the full module remain unverified.
   Delayed enum payload layout lets `ContentPart.toolResult` refer to
   `ToolResult` before `ToolResultImportance` is declared in `Tooling.swift`.
   The array of `ContentPart` inside `ToolResult` has a fixed two-word
   representation, so this cycle needs no inline recursive storage.
   The probe runs the original `AgentRunInterruption.extend` and `disable`
   methods with a fixed `doubledLimit` getter. It compares all four cases
   and the updated `AgentRunLimits` fields with Apple Swift.
   The initializer in `PluginRegistry.swift` also uses default arguments. The probe compares the
   unchanged `ProviderID`, `ProviderCapabilities` and `ProviderDescriptor`
   declarations from `AgentModels.swift` against Apple Swift. It checks
   string literals, description, JSON bytes, dictionary lookup, set
   membership, capability masks and empty defaults. Guarded failable struct
   initializers can delegate to another initializer. General branching and
   failable enum initializers remain incomplete.
3. **Scale the frontend and runtime.** The [fixed tables](../src/frontend/swift/swift_limits.h)
   allow 2,048 interned types, 512 structs, 256 enums, 64 classes,
   64 protocols, 32 actor types and
   1,024 free or static functions per unit. MaiCore alone has over 250 struct
   declarations in the source before conditional compilation. The REPL
   also needs growing collections, long strings and managed lifetimes for
   history, callbacks and tasks. The probe compares the original multiline
   coordinator template from `AgentGoal.swift` with Apple Swift using a
   reduced goal model and fixed inputs. The largest string capacity is
   now 8,192 UTF-8 bytes.
4. **Support the host APIs and package dependencies.** Startup reads
   `CommandLine.arguments` and `ProcessInfo.processInfo.environment`.
   Absolute file URLs support path access, appending components and
   extracting the last component or parent. The `[URL: String]` and
   `Set<URL>` fields in `AgentInstructionsContext` now parse, including
   their empty defaults. Mutable local sets and isolated set fields support
   insertion and removal. Native macOS supports `FileManager.default`,
   `fileExists(atPath:)` and `currentDirectoryPath`. The transport also uses
   `temporaryDirectory` and explicit POSIX permissions at creation.
   CFabric accepts the throwing actor initializer signature and the
   `deinit` block that closes the log at dispatcher shutdown. The full
   body still depends on `FileManager` and other Foundation types.
   The probe uses the original `record<Value: Encodable>` signature and
   nested `Entry` fields with a fixed fractional `Date`, a reduced method
   body and a one-field context model declared after the actor. It
   compares three complete JSON records with Apple Swift after parsing them to ignore key order.
   CFabric can open an existing log, seek to the end and write encoded
   bytes with a stored default `JSONEncoder`. The logger also configures
   date encoding and key ordering. The package imports C modules including
   `CMaiTerminal` and `CMaiWinHTTP`, and Swift dependencies including
   Crypto, NIO, QRCodeGenerator and Forwiroh.
5. **Execute concurrent work.** Inline `await` can run the entry wrapper.
   The actual `run()` is `@MainActor`. The loop stores tasks while it
   processes input. `AgentChangeSignal.swift:26` races notification against
   a deadline using `withThrowingTaskGroup`, then cancels outstanding work.
   This needs scheduling, isolation, captured closures, cancellation and
   error propagation. An offline turn using `HelloProvider` is a useful
   first end-to-end check.

## Checks that work today

On macOS, run the source comparisons with a trusted checkout. For a hybrid
executable, the second command reuses a Swift Build debug build of `pmai`.
Omit `--reuse` to run `make repl-build` in the sibling checkout first.

```sh
python3 tests/frontends/swift/check_maicore.py ../pmai
python3 tools/build_pmai.py ../pmai --reuse
build/pmai/pmai --version
```

The comparisons cover 97 list-index cases, 48 chat-title cases, enum
properties, JSON encoding and selected chat and notification declarations.
The [hybrid build](../tools/build_pmai.py) compiles the terminal and process
C objects with CFabric. SwiftPM supplies the Swift objects and `swiftc`
links the executable. An interactive offline session printed the version,
answered through the hello provider and exited with `/exit`.
The separate `repl-compaction-smoke.py` test timed out at different prompts
on the hybrid and original SwiftPM executables. Compaction remains unverified.
