# Objective-C on macOS

CFabric supports two compilers for Objective-C. The default uses the host
Clang and Apple SDK for ordinary source files. The experimental native mode
extends CFabric's C parser and emits typed calls to the Apple runtime.
Both can produce Mach-O objects for the system linker.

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
Use a separate Clang invocation for special compilation flags such as
`-fobjc-arc`. The built-in static linker does not import these Mach-O files.

## Native subset

The C parser handles C declarations and expressions. Objective-C support
includes `id`, `Class`, `SEL`, `nil`, `NSInteger`, `NSUInteger`, nested
messages, UTF-8 string literals, multi-part selectors and `@selector(...)`, and
`@autoreleasepool`. Pool cleanup covers fallthrough, return, break and
continue. Labels and goto inside pools are rejected.

The Foundation import uses built-in declarations. The shared
[method table](../src/frontend/objc/abi.h) supplies the ABI for each
built-in selector. Declare additional class and instance methods with
`@interface Name : NSObject ... @end`. These declarations describe an existing
runtime class. They do not implement it. Pointer arguments and results, int,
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

Local noncapturing `void (^callback)(void) = ^{ ... };` blocks support direct
calls such as `callback();`. The compiler lifts the body into a private
function. Captures, block arguments and escaping blocks require Clang.

Native string literals create autoreleased strings. Use a pool and avoid
embedded NULs in these literals. Use Clang for full headers, class implementations,
protocols, properties, ARC and arbitrary message signatures.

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
