# Java source in CFabric

Run a source file with `cfabric File.java`, pass inline source with
`cfabric --lang=java -e '...'`, or build a native executable with
`cfabric -o program File.java`. The experimental frontend translates a
subset of Java to CFabric's C frontend. It runs without a JDK. The separate
[`--jvm` target](jvm-target.md) emits a class file.

## Classes and methods

[Hello.java](../examples/micro/java/Hello.java) is the smallest example.
A file can contain multiple top-level classes in any order. Give one class a
`public static void main(String[] args)` method. Static methods can call one
another recursively, by name or through a class qualifier. Parameters and
locals support the scalar numeric types, `boolean` and `String`. Use
`System.out.print` or `System.out.println` for output.

[Overloads.java](../examples/micro/java/Overloads.java) shows how the
compiler picks a method signature from the declared argument types.
Overloads support primitive widening and reference conversions. The
receiver's runtime class then selects the override of that signature.
Ambiguous calls are rejected.

## Packages

Run `cfabric examples/micro/java/packages/demo/app/Main.java` to compile
[the entry point](../examples/micro/java/packages/demo/app/Main.java) with
[its imported class](../examples/micro/java/packages/demo/math/Scale.java).

Use the usual `package demo.app;` directory layout. CFabric infers the
source root from the entry file and its package declaration. Add more roots
with `-I path`. Explicit type imports, same-package siblings, wildcard imports
and fully qualified names can load source files. Keep each external type
in a matching `Type.java` file. Automatic discovery expects lowercase package
names and capitalized types. Inline source can use `-I` to locate dependencies.
JARs, class paths and general static imports are unsupported.

## Arrays

[Arrays.java](../examples/micro/java/Arrays.java) uses array literals, rectangular
allocation, indexing, `length`, enhanced `for` loops and `String[] args`.
Run `cfabric examples/micro/java/Arrays.java one two` to pass arguments.

Arrays of scalars, strings and objects can be shared, returned from methods
and nested up to eight dimensions. Declare the brackets on the type, as in
`int[] values`. Indexing and allocation raise catchable
`ArrayIndexOutOfBoundsException` and `NegativeArraySizeException` errors.
Array covariance and array library methods are unsupported.

## Control flow

[ControlFlow.java](../examples/micro/java/ControlFlow.java) demonstrates
loops. A `do ... while` loop runs the body at least once. A `continue`
in the body jumps to the condition. A `for` loop accepts several initializers
and updates, as in `for (int i = 0, j = 9; i < j; i++, j--)`. Updates run
left to right, including after `continue`.

Use `break label;` to leave a labeled statement or block, and
`continue label;` to advance an enclosing loop. Both run the `finally`
blocks they exit.

[Switch.java](../examples/micro/java/Switch.java) shows how to switch on
integers, characters and strings. Colon labels fall through, and arrow rules
select one arm. Both forms accept comma-separated cases. A plain `break`
leaves the nearest loop or switch. A `continue` targets a loop.

A switch expression accepts arrow rules with a value or a `throw`, as in
`int n = switch (key) { case "a" -> 1; default -> 0; };`. Include a default
rule or an unconditional type pattern. Only the selected arm runs. Blocks that use `yield` are unsupported.

Assertions are disabled by default. Compile or run with `cfabric -ea File.java`
to enable `assert condition;` and `assert condition : detail;`. A failed
assertion evaluates the detail and throws `AssertionError`, catchable as
`AssertionError`, `Error` or `Throwable`. Use a string or scalar detail.
With `-da` neither expression runs.

[Varargs.java](../examples/micro/java/Varargs.java) uses a final
`T... values` parameter in constructors and methods. Callers can pass
an array or zero or more elements. Fixed-arity matches take precedence.

## Local type inference

[Inference.java](../examples/micro/java/Inference.java) uses `var` and
`final var` for initialized locals, loop variables and lambda parameters.
Each inferred local needs one initializer with a known type. A bare
`null`, array literal or lambda supplies no type on its own.

## Enums

[Enums.java](../examples/micro/java/Enums.java) uses enum constructors,
fields, methods, `values()`, `valueOf(String)`, `name()`, `ordinal()` and
exhaustive switches. Each call to `values()` returns a new array containing
the same constants in declaration order. Member enums can be used by simple
name inside the enclosing class. Constant-specific class bodies are unsupported.

## Constants

Use `final int limit = 10;` for a local and `static final int LIMIT = 10;`
for a class constant. Java reserves `const` and uses `final` for this purpose.
A final reference prevents reassignment. Its object can still change.
Static field initializers run before main, including direct dependencies on
fields in later classes. Lazy class loading and static initializer blocks
are outside this subset.

## Objects

Use `new`, instance fields, `this` and instance methods.
[Constructors.java](../examples/micro/java/Constructors.java) overloads
constructors and delegates with `this(...)` and `super(...)` as the first
statement. Classes without explicit constructors get a no-argument constructor.
A final instance field can be initialized at declaration or with a single
assignment in the constructor. Objects live until the end of the run.

## Inheritance

Single inheritance supports `extends`, `super(...)`, `super.method()` and
`@Override`. Calling an overridden method through a base reference selects
the implementation on the actual object. A final class cannot be extended,
and a final method cannot be overridden.

[Shapes.java](../examples/micro/java/Shapes.java) shows an abstract base
class with a constructor, a concrete method and an abstract method.
Concrete subclasses must implement inherited abstract methods.

Use `instanceof` to test classes, interfaces, strings and exact array types.
An `Object` variable can hold these references. A null reference never
matches a type. Primitive boxing is unsupported.

[Nulls.java](../examples/micro/java/Nulls.java) uses `null` with objects,
arrays and strings. Accessing a field or calling an instance method on a
null receiver throws a catchable `NullPointerException`. Null references print
as `null`, including in string concatenations. Calling `toString()` directly
on a null reference throws `NullPointerException`.

[ToString.java](../examples/micro/java/ToString.java) overrides
`public String toString()` in a class, a subclass and an enum.
Direct calls, printing and string concatenation use the runtime class's
implementation, even through an interface or `Object` reference.
Use `super.toString()` to call the parent implementation. By default,
objects and arrays use a simple type name and identity hash, and enum
constants use their declared name.

[Patterns.java](../examples/micro/java/Patterns.java) demonstrates pattern
variables in conditions and ternaries. In `x instanceof Point p && p.x > 0`,
the right side can use `p`. A negated guard such as
`if (!(x instanceof Point p)) return;` makes `p` available afterward.

A pattern switch tests cases in source order. A guard such as
`case Point p when p.x > 0 -> ...` runs only after a type match.
Use `case null` to handle a null selector explicitly. Otherwise it raises
`NullPointerException`. Record patterns are unsupported.

## Interfaces

[Interfaces.java](../examples/micro/java/Interfaces.java) calls methods on two
implementations through an array of interface references. A class can
implement several interfaces, and an interface can extend several others.
Abstract method signatures, default methods, static methods, constants and
`@FunctionalInterface` are supported. A concrete class must supply all
required methods with matching signatures.

## Lambdas

Run `cfabric examples/micro/java/Lambdas.java`. [The example](../examples/micro/java/Lambdas.java)
returns a function that captures a parameter, passes a two-argument lambda
to a method and uses a block body with an explicit return.

Use an interface with one abstract method as the target type. A lambda can
capture `this` and final or effectively final locals. Captures retain object
and array references. Inferred and typed parameters work with expression
or block bodies. Supported targets include user-defined interfaces,
`Runnable` and these primitive interfaces from `java.util.function`.

- `IntUnaryOperator`, `IntBinaryOperator`, `IntPredicate`, `IntConsumer`, `IntSupplier`
- `BooleanSupplier`, `LongUnaryOperator`, `DoubleUnaryOperator`

Method references, generic targets such as `Function<T,R>` and the Streams
API are unsupported.

## Threads

[Threads.java](../examples/micro/java/Threads.java) runs a lambda and a
`Thread` subclass on separate POSIX threads. Use `start()` to launch a
worker and `join()` before reading its results. Calling `run()` directly
runs the task on the caller's thread. A second `start()` throws
`IllegalThreadStateException`.

The hosted JIT and native executables also support `Thread.sleep(millis)`,
`Thread.currentThread()`, `isAlive()`, `getName()` and `setName()`.
Each worker has its own pending exception. The process waits for started
workers when main returns. Use separate output slots per worker and join
before sharing results.

[Interrupts.java](../examples/micro/java/Interrupts.java) uses `interrupt()`
to wake a thread during `sleep()` or `join()`. Both clear the flag and throw
`InterruptedException`. Call `Thread.currentThread().interrupt()` to restore
the flag after catching it. `isInterrupted()` reads the flag, while
`Thread.interrupted()` reads and clears it on the calling thread.
`join(millis)` bounds the wait, with zero meaning no timeout.

Daemon and virtual threads, monitors,
`volatile` and the full Java memory model are unsupported.

## TCP networking

Run `cfabric examples/micro/java/TcpEcho.java` to start a local server
and client in one process. [TcpEcho.java](../examples/micro/java/TcpEcho.java)
uses `InetAddress.getLoopbackAddress()` and port zero, so the OS picks a
free port on the loopback interface. `new ServerSocket(port)` listens on
all IPv4 interfaces. Use the three-argument constructor to restrict it to
loopback. Get the bound port with `getLocalPort()` and wait for a client
with `accept()`.

Connect with `new Socket(host, port)` using an IPv4 address or host name.
`getInputStream()` and `getOutputStream()` provide blocking byte streams.
`read()` returns a byte from 0 to 255 or -1 at end of stream. Reads into
a `byte[]` can return fewer bytes than requested. Both streams support
offset and length arguments. Use `shutdownOutput()` to finish sending
while continuing to read. Closing either stream closes the socket.
Use `finally` for cleanup and catch `java.io.IOException` for I/O failures.

This subset uses POSIX TCP sockets on hosted targets. IPv6, UDP, TLS,
HTTP client classes, socket timeouts and nonblocking channels are unsupported.

## Strings

String literals, variables, parameters and method results can be printed
and joined with `+`. Concatenation supports strings, integers and booleans.
Strings use NUL-terminated bytes. Embedded NULs, full Java UTF-16 behavior
and the standard String methods are outside this subset.

## Exceptions

Run `cfabric examples/micro/java/Classes.java`. In [the example](../examples/micro/java/Classes.java)
a `StepCounter` overrides `advance()` and inherits a method that rejects a
negative increment. The handler reads the message and execution continues.

```text
Count = 16
Doubled = 32
Rejected: negative increment
Still 16
```

Explicit `throw new Type(message)` propagates through method calls to the
first matching `catch`. Nested handlers, rethrowing a caught exception and
`getMessage()` work. An uncaught exception reports its message on stderr
and returns status 1.

[Finally.java](../examples/micro/java/Finally.java) demonstrates cleanup on normal
and exceptional exits. A `finally` block runs when control leaves the try or
catch body, including a return, break or continue. A return or exception from
the finalizer replaces the pending result or exception.

[Exceptions.java](../examples/micro/java/Exceptions.java) defines an exception
with a message and a numeric field. Extend `Exception`, `RuntimeException`,
a supported subclass or another custom exception. Throw an instance and
catch it by its own type or an ancestor. Rethrowing preserves identity.

The built-in hierarchy includes `Throwable`, `Exception`, `RuntimeException`,
`IllegalArgumentException`, `IllegalStateException`, `ArithmeticException`,
`NullPointerException`, `IndexOutOfBoundsException`,
`ArrayIndexOutOfBoundsException`, `NegativeArraySizeException`,
`UnsupportedOperationException`, `Error` and `AssertionError`.
[MultiCatch.java](../examples/micro/java/MultiCatch.java) handles several
unrelated exception types in one `catch (A | B e)` block. The variable is
implicitly final and exposes members of their common superclass.
Checked-exception analysis and stack traces are unsupported.

## Calling C

Run `cfabric examples/micro/java/Foreign.java` to call C's `abs` and `strlen`.
[Foreign.java](../examples/micro/java/Foreign.java) uses the standard
[Java Foreign Function & Memory API](https://docs.oracle.com/en/java/javase/27/docs/api/java.base/java/lang/foreign/package-summary.html).
CFabric recognizes a statically resolvable subset and emits direct calls
using the existing C declarations. No JNI bridge is needed.

```text
abs = 42
strlen = 11
```

Use a local `Linker.nativeLinker()`, its `defaultLookup()`, a literal symbol
name and an inline `FunctionDescriptor.of(...)`. The linker accepts
`findOrThrow` or `find(...).orElseThrow()`. Invoke the resulting local
`MethodHandle` with `invokeExact` and an explicit result cast. The table
lists supported signatures for 64-bit hosts.

| C functions | Return layout | Argument layouts |
| --- | --- | --- |
| `abs`, `toupper`, `tolower` | `JAVA_INT` | `JAVA_INT` |
| `llabs` | `JAVA_LONG` | `JAVA_LONG` |
| `sqrt`, `sin`, `cos` | `JAVA_DOUBLE` | `JAVA_DOUBLE` |
| `pow` | `JAVA_DOUBLE` | `JAVA_DOUBLE, JAVA_DOUBLE` |
| `strlen` | `JAVA_LONG` | `ADDRESS` |
| `puts` | `JAVA_INT` | `ADDRESS` |
| `strcmp` | `JAVA_INT` | `ADDRESS, ADDRESS` |

For `ADDRESS`, pass an input string using `arena.allocateFrom(text)` inside
`try (Arena arena = Arena.ofConfined())`. CFabric reuses the string's
storage for these read-only calls. The block limits the scope of the
segment. Arbitrary libraries and symbols, writable native memory, structs,
callbacks, variadic calls and general resource management are unsupported.

To compare with Java, use a JDK with
[`findOrThrow` (Java 23+)](https://docs.oracle.com/en/java/javase/27/docs/api/java.base/java/lang/foreign/SymbolLookup.html#findOrThrow(java.lang.String)).

```sh
java --enable-native-access=ALL-UNNAMED examples/micro/java/Foreign.java
python3 tests/frontends/micro/test_micro_java.py
```

## Remaining gaps

- Class files as input, non-static inner classes, records,
  and generics are unsupported.
- Collections, boxing and most library APIs are missing.
- Access modifiers are parsed without enforcement. Type checking and
  definite assignment checks are partial. Numeric operations and
  floating-point formatting follow the underlying C implementation.
- No garbage collector, reflection or full JVM runtime checks.
  Use the hosted native targets for the object, exception and foreign
  examples. The simple numeric subset also supports Verilog generation.

The foreign support above is a compile-time mapping to C symbols, so it cannot
reach the Java Class Library. Hosting or reusing an existing JCL instead of
reimplementing it is analysed in [Reusing the JCL](jcl-reuse.md).
