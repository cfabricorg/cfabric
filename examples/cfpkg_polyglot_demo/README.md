# Polyglot quote — TypeScript → Python → C

Three source packages, one native executable. TypeScript imports a typed
native module, Python exports the matching signed 32-bit function and calls a
C declaration, and C supplies the calculation. The results travel back up
the native call stack, then TypeScript prints them. No Python or JavaScript
interpreter, script orchestration, or hardcoded result.

```sh
cd examples/cfpkg_polyglot_demo/app
cfpkg check
cfpkg run
```

Expected stdout and exit status:

```text
Quote: 37
Signed: -33
```

Exit status: 0. The Python and C packages are independent translation units;
`cfpkg` compiles Python to a native object and CFabric links that with the
TypeScript app and C source. The negative input exercises signed return values.
On Linux x64, `nm target/host/dev/bin/polyglot` (see the actual artifact path printed by
`cfpkg build`) shows `py_quote` and `c_adjust`. Change the multiplier in
`charge/src/lib.c` and run again to see the result change.

This is a **hosted native** example, validated on Linux x64. It is not a
Wasm multi-TU build or an RV64 browser demo. TypeScript's typed native-module
ABI is not available on all architectures. The `@cfabric_extern` and
`@cfabric_export` annotations are CFabric Python extensions; they currently
support up to four explicitly annotated `i32` parameters and `i32` return
values, not arbitrary Python objects. Export units are function-only native
libraries with no module initializer.
