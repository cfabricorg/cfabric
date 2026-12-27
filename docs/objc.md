# Objective-C for macOS

CFabric supports two compilers for Objective-C. The default uses the host
Clang and Apple SDK for ordinary source files. The experimental native mode
extends CFabric's C parser and emits typed calls to the Apple runtime.
Both can produce Mach-O objects for the system linker. Native single-file
builds can also emit ad-hoc signed Mach-O executables on Linux and macOS.

## Run a file

```sh
./cfabric examples/objc/hello.m
./cfabric --objc-compiler=cfabric examples/objc/hello.m
./cfabric --lang=objc --objc-compiler=cfabric -e 'int main(void) { @autoreleasepool { return [@"abc" length] != 3; } }'
```

The first command builds and runs a temporary executable. The other two
use the JIT. Native mode requires a build with the C frontend enabled.
To select the default explicitly, pass `--objc-compiler=clang`.

The CLI recognizes `.objc` directly. MicroMATLAB also uses `.m`, so the
driver checks the first 4 KiB of a regular file for C or Objective-C syntax.
Use `--lang=objc` or `--lang=matlab` for ambiguous single-source inputs.
Use extensions to select each language in a mixed build.

## Link Swift, Objective-C and C

```sh
./cfabric -o /tmp/mixed examples/objc/main.swift examples/objc/bridge.m examples/objc/adjust.c
/tmp/mixed
```

The [Swift entry point](../examples/objc/main.swift) prints 4 for the UTF-16
length of `A😀é`. It calls [decimalLength](../examples/objc/bridge.m) through
`@_extern(c)`. The bridge calls [adjust](../examples/objc/adjust.c) to divide
123456 by ten, then counts the five digits in the resulting NSNumber's
description. Add `--objc-compiler=cfabric` to compile all three files with
CFabric. The system linker still produces the executable.

Swift sources form one compilation unit in command-line order. C and
Objective-C sources compile separately. Match Swift `Int` with C `long`
and Swift `NSString` with Objective-C `NSString *` on macOS.

```sh
./cfabric -c examples/objc/bridge.m -o /tmp/bridge.o
./cfabric -o /tmp/mixed examples/objc/main.swift /tmp/bridge.o examples/objc/adjust.c
```

The driver adds Foundation and libobjc for Objective-C sources and mixed
Swift links on macOS. For C with prebuilt Objective-C objects, pass
`-framework Foundation -lobjc` explicitly. Add other frameworks as needed.
Pass `-fobjc-arc` to enable ARC. The built-in static linker does not import
precompiled Mach-O objects.

## Build a macOS executable without an SDK

```sh
./cfabric --target=arm64-macos --objc-compiler=cfabric --linker=cfabric \
  -fobjc-arc -o /tmp/demo tests/frontends/objc/arc.m
./cfabric --target=x86_64-macos --objc-compiler=cfabric --linker=cfabric \
  -o /tmp/demo-intel tests/frontends/objc/cocoa.m
```

The native writer embeds install names for libSystem, libobjc and Foundation.
Importing `<Cocoa/Cocoa.h>` or `<AppKit/AppKit.h>` adds AppKit. Importing
`<WebKit/WebKit.h>` adds AppKit and WebKit. These are required dynamic libraries
on the destination Mac. The build host needs no framework binaries, headers,
stub files or Apple linker for these single-file examples. Use the system linker
on macOS for multiple translation units and explicit `-framework` arguments.

The built-in [Cocoa declarations](../src/frontend/objc/cocoa.inc) cover a
subset of application, window, menu, task and web view operations. They do
not import arbitrary SDK headers. The executable signature is for local use.
Distribution signing and notarization are separate steps.

## Native subset

The C parser handles C declarations and expressions. Objective-C support
includes `id`, `Class`, `SEL`, `nil`, `NSInteger`, `NSUInteger`, nested
messages, UTF-8 string literals, multi-part selectors and `@selector(...)`, and
`@autoreleasepool`. Pool cleanup covers fallthrough, return, break and
continue. Labels and goto inside pools are rejected.

The Foundation import uses built-in declarations. The shared
[method table](../src/frontend/objc/abi.h) supplies the ABI for each
built-in selector. Declare additional class and instance methods with
`@interface Name : NSObject ... @end`. An interface can describe an existing
runtime class or precede a local implementation. Pointer arguments and results, int,
long, their unsigned variants, float, double and void results are supported.
Variadic methods use a trailing `, ...` after the last named parameter.
Instance methods sharing a selector must agree on their signature.
The compiler rejects unknown selectors. It does not
check the dynamic class of an instance receiver.

| Receiver | Supported messages |
| --- | --- |
| NSArray | Array literals including `@[]`, `arrayWithObjects:count:`, `count`, `objectAtIndex:` |
| NSString class | `alloc`, `stringWithUTF8String:`, `stringWithFormat:` |
| NSString instance | `initWithBytes:length:encoding:`, `length`, `lengthOfBytesUsingEncoding:`, `UTF8String`, `uppercaseString`, `lowercaseString`, `stringByReplacingOccurrencesOfString:withString:`, `substringFromIndex:`, `stringByAppendingString:` |
| NSNumber class | `numberWithLong:`, `numberWithDouble:` |
| NSNumber instance | `longValue`, `doubleValue` |
| Objects | `description`, `retain`, `release`, `autorelease` |

## Native classes and ownership

```objc
#import <Foundation/Foundation.h>

@protocol Scoring
- (int)points;
@end

@interface Player : NSObject <Scoring>
@property(nonatomic, assign) int score;
@end

@implementation Player
- (int)points { return self.score * 2; }
@end

int main(void) {
    @autoreleasepool {
        Player *player = [Player new];
        player.score = 21;
        return [player points] != 42;
    }
}
```

Compile this example with `-fobjc-arc`. The runtime registers classes and
protocols on entry to a C function in the translation unit. Declare the base
class before its subclasses. The native compiler supports instance and class
methods, `self`, `_cmd`, `super`, ivars, synthesized accessors, `@synthesize`
and `@dynamic` before method bodies, and required and optional protocol methods.
Properties support assign, copy, retain, strong, weak and readonly. Accessors
are nonatomic. Object types and lightweight generics are erased, and the
compiler does not check every protocol requirement at compile time.

Array and dictionary literals, numeric boxing, indexed and keyed subscripts,
and fast enumeration use Foundation methods. Geometry sends support NSPoint,
NSSize, NSRect and NSRange through Foundation invocation or arm64 register
arguments. Callback implementations support a single NSPoint parameter.
Other structure layouts and variadic structure messages are unsupported.

Native ARC supports single object locals with implicit or explicit `__strong`,
`__weak`, `__unsafe_unretained` or `__autoreleasing` ownership. It handles
standalone assignments, direct returns of strong locals, lexical cleanup,
zeroing weak references, strong and weak ivars, and default strong object
properties. Explicit retain, release, autorelease and dealloc sends are rejected.
Keep assignments in separate statements inside braced scopes. Use Clang for full
ownership inference, complex control flow, autoreleasing out parameters,
bridging, categories, exception handling and arbitrary SDK code. Native string
literals are autoreleased UTF-8 strings. Avoid embedded NULs.

Typed local blocks can capture simple scalar and object locals by value.
The [block interoperability test](../tests/frontends/objc/block_producer.m)
passes a native block to a separately compiled Clang consumer. Inline void
completion handlers and Boolean block parameters cover the WebKit confirmation
callback. Simple noncapturing `void (^)(void)` locals use direct calls only.
General block signatures, mutable `__block` captures and nested block literals
remain limited.

## Use NSString in Swift

With `import Foundation`, use `NSString(string: text)` or `text as NSString`
and convert back with `as String`. The `length` property counts UTF-16 code
units. The properties `uppercased` and `lowercased` and the methods
`appending(_:)` and `replacingOccurrences(of:with:)` dispatch to Foundation
and return Swift strings.

```swift
import Foundation
let text = "A😀é" as NSString
print(text.length)                                      // 4
print(text.replacingOccurrences(of: "😀", with: "."))   // A.é
```

## Pass strings through a Swift wrapper declaration

With `import Foundation`, CFabric accepts nonoptional `NSString` parameters
and results in `@_extern(c)` declarations. For example, compile these two
files together with `./cfabric -o /tmp/app main.swift bridge.m`.

```swift
import Foundation
@_extern(c) func shout(_ text: NSString) -> NSString
let reply = shout(NSString(string: "hello"))
print(reply as String)
```

```objc
#import <Foundation/Foundation.h>
NSString *shout(NSString *text) {
    return [text uppercaseString];
}
```

Swift stores UTF-8 bytes and lends each argument to the wrapper for the
duration of the call. Return a nonnull, unowned (+0) string. Returning an
argument or an autoreleased object works because Swift copies the bytes
before releasing the arguments and draining its pool. A nil result, failed
UTF-8 conversion or result exceeding the Swift string byte limit traps.
Object identity is not preserved. User-defined interfaces still need wrappers.

## Packages and tests

```sh
./cfpkg new --lang objc demo
./cfpkg new --lang objc --lib bridge
make test-objc
```

Native C and Swift executables can depend on Objective-C library packages.
Objective-C executables can use C and Objective-C library packages.
The mixed package check performs a temporary link to verify external symbols.
