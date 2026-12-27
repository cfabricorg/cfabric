# Building the pmai REPL with CFabric

CFabric cannot build the complete Swift REPL yet. On arm64 macOS, Apple
Swift 6.4.2 compiled all 147 MaiCore sources into a library object. The CFabric
probe below uses the local pmai checkout at `6952324b`.

## Reproduce the build probes

```sh
make cfabric
python3 tests/frontends/swift/check_maicore.py ../pmai --repl --scan
./cfabric -c -o build/MaiCore.o ../pmai/MaiCore/Sources/MaiCore/*.swift
```

The [probe](../tests/frontends/swift/check_maicore.py) feeds each target's
unmodified sources to CFabric in sorted path order. The `pmai` executable
starts in `MaiCommand`, which calls `MaiCLI.main()`. Startup then reaches
`MaiCLI.run()` in `Startup/CLIStartup.swift` and `runREPL` in
`REPL/REPLLoop.swift`.

| Target | Swift files | First failure |
| --- | ---: | --- |
| MaiCore | 147 | `AgentModels.swift:507` needs `AutoModelSelection` during layout of the first `AgentRuntime.run` result. |
| MaiCLI | 119 | `CLIOptions.swift:2` imports `MaiCore`. |
| MaiCommand | 1 | `Main.swift:1` imports `MaiCLI`. |

Across all 15 local Swift targets, 0 compiled as complete units. Ten stopped
at an unsupported module import. The 395 Swift files alone occupy 4.89 MB,
exceeding both the 256-file and 4 MiB limits of a single compilation unit.
The count excludes the C targets and external packages.

In isolation, `ListIndex.swift` and `WebXDCPocketMaiBridge.swift` compiled
in MaiCore. The latter uses an extended multiline string. The probe prints
the script and compares all 2,871 output bytes with Apple Swift. The other five
accepted files across the package were four Windows implementations and an
AVFoundation implementation with their bodies excluded by conditional
compilation. Of the 119 MaiCLI files, 110 stopped at imports. These are first
errors only. For example, 18 MaiCore files refer to `AgentRuntime` in an
extension without its declaration present. The type is an actor in
`AgentRuntime.swift`. A separate two-declaration test confirms that CFabric
also rejects extensions on a known actor.

The declaration scan reaches `AgentRuntime.swift`, the 52nd sorted file.
The diagnostic points back to an earlier model declaration. CFabric has yet to resolve all declarations
or check the method bodies. The declaration pass accepts the generic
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

The first `run` declaration at `AgentRuntime.swift:110` accepts the
`{ _ in }` callback default. Computing the width of `async throws ->
AgentResult` requires `AutoModelSelection` before the scan reaches
`AutoModel.swift:51`. A separate probe ending after this method reproduced
the error. Replacing just the result with `Int` exposed the actor parameter
restriction on `[AgentMessage]`.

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
   and import resolution. Reusing SwiftPM objects also requires compatible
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
   `AgentConversationContext.swift:16` until field layout. The build stops
   before checking the closure's schema edits or resolving the full
   recursive `JSONValue` model. A separate probe takes the seven case
   declarations from `AgentModels.swift` and compares recursive equality
   and a recursive sum with Apple Swift. A second comparison includes the
   original `encode(to:)` method and checks the resulting JSON for all seven
   cases. The declaration pass records both enum initializers and accepts
   the `Any` return type of `jsonObject`. Initializer signatures and bodies
   are checked later. The full enum still needs throwing initializers,
   `JSONSerialization`, and single-value decoding with `JSONDecoder`.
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
   membership, capability masks and empty defaults. Other failures include failable initializers
   and generic static methods. The computed static getter in
   `AgentExecutionScope.swift:16` now parses. In isolation, its body fails
   on optional chaining in `current?.workingDirectory` at line 17.
3. **Scale the frontend and runtime.** The [fixed tables](../src/frontend/swift/swift_limits.h)
   allow 1,024 interned types, 512 structs, 256 enums, 32 actor types and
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
   insertion and removal. MaiCore still needs relative paths, `standardizedFileURL`, `FileManager` and JSON decoding.
   CFabric accepts the throwing actor initializer signature and the
   `deinit` block that closes the log at dispatcher shutdown. The full
   body still depends on `FileManager` and other Foundation types.
   The probe uses the original `record<Value: Encodable>` signature and
   nested `Entry` fields with a fixed fractional `Date`, a reduced method
   body and a one-field context model declared after the actor. It
   compares three complete JSON records with Apple Swift after parsing them to ignore key order.
   CFabric can open an existing log, seek to the end and write encoded
   bytes with a stored default `JSONEncoder`. The logger also configures
   date encoding and key ordering, which still need support. The package imports C modules including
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
