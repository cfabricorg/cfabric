# Wren compiler/runtime (vendored)

This directory contains the Wren VM and optional built-in modules used by
CFabric's hosted Wren baseline (`--lang=wrenvm`).

- Upstream: <https://github.com/wren-lang/wren>
- Revision: `99d2f0b8fc2686134b32b18166e037639f7e9f2c` (current upstream
  development revision; the VM still reports API version 0.4.0). This revision
  includes the upstream GC-stress root fix that tag 0.4.0 lacks.
- License: MIT (see `LICENSE`)

Only the files needed to build the VM library are vendored:

- `src/include/wren.h`
- `src/vm/*`
- `src/optional/*`

The CFabric integration lives in `src/frontend/wrenvm/wrenvm.c`; upstream
translation units are compiled with unused-parameter/variable warnings
suppressed.

Local modification: `src/vm/wren_vm.c` adds `cfWrenSetGcStress(int)`, a tiny
runtime-selectable equivalent of upstream's compile-time
`WREN_DEBUG_GC_STRESS`. It lets `CF_WREN_GC_STRESS=1` force collection on every
allocation without building a second VM. No other upstream source is changed.

The static MicroWren frontend is separate under `src/micro/` and does not use
this VM.
