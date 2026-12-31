# The CFabric Frontend Zoo

A purely informal map of the frontends in `src/frontend/` — one animal per
language, chosen from the shape of the code, its file layout, and what the
frontend actually does. This is not a conformance measure (for that, see the
[frontend matrix](../doc/languages.md)); it is just what happens when you stare
at too many parser files and start seeing creatures.

| Frontend | Animal | Why it fits the code |
| :--- | :--- | :--- |
| **C** | **Grizzly bear** | The primary, mature heavyweight; huge synth/parser surface, zero-dependency attitude, and it reaches into JIT, Verilog/HLS, assembly, and almost everything else. |
| **C++** | **Elephant** | Enormous monolithic files (`cpp_lower.c` and `cpp_parse.c`), carries a whole mini-STL prelude, and remembers every historical C++ feature. |
| **Rust** | **Beaver** | A meticulous borrow checker, monomorphizer, parser, and macro machinery; obsessively guards ownership rules and builds a very large dam of type checking. |
| **Swift** | **Orca** | Large, intelligent, social frontend with many files; interoperates smoothly with ObjC/Foundation and hunts across several ecosystems. |
| **V** | **Wild boar** | One enormous `v.c` bulldozing through modules, threads, x86 asm blocks, and even the Vinix kernel; tough, self-contained, single-minded. |
| **Vala** | **Raccoon** | Many small files scavenging GNOME/GObject conventions, adaptively typing and lowering to native ABI. |
| **Python** | **Octopus** | A huge lowerer with tentacles reaching into `exc`, `vec`, `intern`, `http`, fibers, `dlopen` hybrid mode, and more. |
| **TypeScript** | **Bee** | Dozens of tightly organized `.inc` files, swarm-like worker logic, vectorization, and `--parallel` support; busy, structured, and highly optimized. |
| **Ruby** | **Otter** | Small, nimble frontend, playful with dynamic values/interpolation/hashes, but quickly specialized and lowered. |
| **Lua** | **Tree frog** | Tiny and lightweight, adaptable; easy to embed and hop from source straight into IR. |
| **Lisp** | **Chameleon** | Code-as-data, closures and captured environments; effortlessly changes shape between AST, IR, and RTL stack. |
| **Chapel** | **Falcon** | High-flying numerical/parallel frontend with strided views, `forall`, reductions, and CUDA/MLX projection dives. |
| **HolyC** | **Honey badger** | Doesn’t care: `#exe` runs native code during compilation, direct IR, raw assembly, TempleOS chaos. Fearless and dangerous. |
| **Fab** | **Weaver bird** | Small indentation-based frontend that neatly weaves its source into the C frontend’s nest. |
| **Ada** | **Armadillo** | Single compact file focused on safety: protected objects, guarded entries, tasks — small but hard to hurt. |
| **Objective-C** | **Platypus** | Odd, lovable hybrid: C roots, Smalltalk-style messaging, Clang/ARC/macOS integration, and mixed Swift linkage. |
| **CFPerl** | **Cuttlefish** | Regex-heavy, many-armed MPL/dynamic/value modules, color-changing semantics and threads — clever and hard to pin down. |
| **OpenQASM** | **Mantis shrimp** | Quantum weirdness with multiple specialized “eyes” — statevector, stabilizer, density-matrix, and noise backends in one file. |
| **Typed Forth** | **Mountain goat** | Terse, sure-footed, stack-effect checked, and stubbornly low-level; climbs the stack without slipping. |
| **Hosted Wren (`wrenvm`)** | **Remora** | Just a tiny wrapper riding on the upstream Wren VM; attached, useful, and serves as the baseline oracle/fallback. |
| **Assembly** | **Ant** | Builds everything instruction-by-instruction across ARM64, x86-64, and RV64; tiny, exact, and indispensable under the larger frontends. |

The shared `driver.c` / `diag.c` / `frontend.c` glue is the **zoo keeper** — or
perhaps the coral reef everyone lives on.

If you count `src/micro/` too, that is a whole **tide pool of krill**: dozens of
tiny, nearly identical translator frontends swimming in parallel.
