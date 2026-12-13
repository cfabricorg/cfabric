# Java source in CFabric

Run a single source file with `cfabric File.java`, pass inline source with
`cfabric --lang=java -e '...'`, or build a native executable with
`cfabric -o program File.java`. The experimental frontend translates a
subset of Java to CFabric's C frontend. It runs without a JDK. The separate
[`--jvm` target](jvm-target.md) emits a class file.

## Classes and methods

[Hello.java](../examples/micro/Hello.java) is the smallest example.
A file can contain multiple top-level classes in any order. Give one class a
`public static void main(String[] args)` method. Static methods can call one
another recursively, by name or through a class qualifier. Parameters and
locals support the scalar numeric types, `boolean` and `String`. Use
`System.out.print` or `System.out.println` for output.

## Constants

Use `final int limit = 10;` for a local and `static final int LIMIT = 10;`
for a class constant. Java reserves `const` and uses `final` for this purpose.
A final reference prevents reassignment. Its object can still change.
Static field initializers run before main, including direct dependencies on
fields in later classes. Lazy class loading and static initializer blocks
are outside this subset.

## Objects

Use `new`, instance fields, `this` and instance methods. Each class can
declare one constructor or use the implicit no-argument constructor.
A final instance field can be initialized at declaration or with a single
assignment in the constructor. Objects live until the end of the run.

## Inheritance

Single inheritance supports `extends`, `super(...)`, `super.method()` and
`@Override`. Calling an overridden method through a base reference selects
the implementation on the actual object. A final class cannot be extended,
and a final method cannot be overridden.

## Strings

String literals, variables, parameters and method results can be printed
and joined with `+`. Concatenation supports strings, integers and booleans.
Strings use NUL-terminated bytes. Embedded NULs, full Java UTF-16 behavior
and the standard String methods are outside this subset.

## Remaining gaps

- One source file per program. Packages, general imports, class files as input,
  nested classes, interfaces, abstract methods, overloading, enums, records,
  generics and lambdas are unsupported.
- The main parameter is recognized but its contents are unavailable.
  Arrays, enhanced for loops, collections, boxing and most library APIs
  are missing.
- Access modifiers are parsed without enforcement. Type checking and
  definite assignment checks are partial. Numeric operations and
  floating-point formatting follow the underlying C implementation.
- No garbage collector, reflection, concurrency or JVM runtime checks.
