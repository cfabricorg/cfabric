# World3 runs as a cfpkg package

One binary per `RUN` in `../world3.dyn`. Each stub in `runs/` selects a run and
includes the deck:

```
SELECT FIGURE 7-35: CAPITAL LIFETIMES
INCLUDE "../../world3.dyn"
```

The manifest declares `language = "rust"` because cfpkg's manifest schema
requires a registered language provider, but the sources are `.dyn` files:
cfpkg invokes `cfabric` on each target path and cfabric dispatches on the file
extension to the DYNAMO frontend. No Rust is involved.

Build and run one scenario (the selector keeps each compilation under the
IR node budget):

```sh
cd examples/dynamo/world3-pkg
../../../cfpkg run --bin standard --cfabric ../../../cfabric
../../../cfpkg run --bin figure-7-35-capital-lifetimes --cfabric ../../../cfabric
```

`cfpkg build --bin <name>` produces `target/<target>/<profile>/bin/<name>`.
