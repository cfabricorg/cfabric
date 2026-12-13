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
