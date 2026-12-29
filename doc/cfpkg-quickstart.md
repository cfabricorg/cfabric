# cfpkg Quick Start

`cfpkg` is CFabric's zero-dependency C99 package manager and build tool. It
reads a Cargo-style `cfpkg.toml` manifest (falling back to `cfabric.toml` in
the same directory), resolves dependencies and features, and drives CFabric or
a configured external toolchain. For the complete manifest reference, feature
guide, and known limitations see [`docs/cfpkg.md`](../docs/cfpkg.md).

## Build and verify

Build `cfpkg` with the repository Makefile:

```sh
make cfpkg
./cfpkg --version
./cfpkg --help
```

Or compile it standalone from a C99 compiler checkout:

```sh
cc -std=c99 -O2 -Wall -Wextra -Werror -Itools/cfpkg \
  tools/cfpkg/*.c src/lsp/json.c -o cfpkg
./cfpkg version
```

`cfpkg` looks for `cfabric` through `--cfabric <path>`, `$CFABRIC`, a sibling of
the `cfpkg` executable, or `PATH`. For the examples below, either put the local
binary on `PATH` with `export PATH="$PWD:$PATH"` or substitute `./cfpkg`.
To build CFabric itself through cfpkg:

```sh
./cfpkg build -j
./cfpkg run -- --version
```

The rebuilt tools land in `target/host/dev/bin`. Run the cfpkg regression suite
with:

```sh
make test-cfpkg
```

That target runs the 106 cfpkg integration tests plus the native build-graph
and formatter suites (`cfpkg tests: 106 passed`). The CLI help is also
authoritative for individual commands: `cfpkg help <command>` or
`cfpkg <command> --help`.

## Create and run a package

```sh
cfpkg new demo
cd demo
cfpkg run       # prints: Hello, world!
cfpkg test
cfpkg tree
cfpkg metadata | python3 -m json.tool
cfpkg clean
cd ..
```

`cfpkg new` creates `cfpkg.toml` and `src/main.rs` for the default Rust binary
scaffold. `cfpkg init [path]` initializes an existing directory and leaves
existing source files untouched.

### Scaffolds and package languages

```sh
cfpkg new --lang python py_demo
cfpkg new --lang ts ts_demo
cfpkg new --lang c --lib c_math
cfpkg init --lang rust --lib existing-lib
cfpkg new --workspace workspace
```

- `--bin` is the default; `--lib` creates a library scaffold where the language
  has a library template.
- `--lang <id>` accepts every registered compiler frontend ID and alias
  (currently 44 IDs in `src/frontend/frontend.c`; package IDs and aliases live
  in `tools/cfpkg/languages.def`). Examples include `rust`, `rs`, `python`,
  `py`, `ts`, `typescript`, `c`, `cpp`, `objc`, and `swift`.
- `--name <name>` overrides the package name derived from the directory.
- `--workspace` creates a virtual workspace manifest with `members =
  ["crates/*"]` and a `crates/` directory.

## Manifest essentials

`cfpkg` searches the current directory and then its parents for the nearest
`cfpkg.toml` or `cfabric.toml`. If both exist in one directory, `cfpkg.toml`
wins.

```toml
[package]
name = "demo"
version = "0.1.0"
language = "rust"
kind = "bin"                 # "bin" or "lib"; default "bin"
build = "build.rs"           # optional; false disables build scripts

[[bin]]
name = "demo"
path = "src/main.rs"

[dependencies]
util = { path = "../util" }
alias = { package = "real", path = "../real", optional = true,
          default-features = false, features = ["magic"] }

[features]
default = ["extra"]
extra = ["dep:alias", "util/feature-name"]
```

For a native C executable using the default CFabric toolchain, list
additional source files in the binary's `extra-sources` relative to the
package root. The selected CFabric compiler infers each language from its
extension and checks that the frontend was enabled at build time. The
frontend must support native linking on the target. Export functions with
a compatible calling convention and declare them in the C caller. For
example, Chapel uses `export proc` and C++ uses `extern "C"`.

```toml
[package]
name = "mixed"
version = "0.1.0"
language = "c"

[[bin]]
name = "mixed"
path = "src/main.c"
extra-sources = ["src/helper.c", "src/math.chpl"]
```

Common workflows:

```sh
cfpkg build
cfpkg run -- --some-arg
cfpkg check
cfpkg test
cfpkg build --release
cfpkg run -nf extra
cfpkg build --features extra
```

## Workspaces, features, and dependencies

```toml
[workspace]
members = ["crates/*"]
exclude = ["crates/old"]
default-members = ["crates/app"]

[features]
default = ["fast"]
fast = { description = "Fast mode", category = "speed", requires = ["core"] }
```

- Workspace members share `<workspace>/target/` and `<workspace>/cfpkg.lock`.
- Select a member with `-p, --package <name>` or build everything with
  `--workspace`.
- Feature lists accept `-f <list>`, `-n/--no-default-features`,
  `-nf <list>`, `--no-features <list>` (native cc), and `--all-features`.
  Dependency features use `dep:name`, `dep/feature`, and weak
  `dep?/feature` syntax.
- Dependencies can be local `path`, registry-style `version` (offline
  `vendor/` or caches, with opt-in online crates.io sparse-index fetch), or
  local/cached `git` sources (`branch`, `tag`, or `rev`).

Useful inspection commands:

```sh
cfpkg tree
cfpkg features
cfpkg features --tree swift
cfpkg metadata --format-version 1
```

## Targets, profiles, and watch mode

```toml
[profile.release]
debug = false
flags = ["-O3"]

[target.wasm]
backend = "wasm"

[target.verilog]
backend = "verilog"
```

```sh
cfpkg build --release
cfpkg build --target wasm
cfpkg run --bin demo -- one two
cfpkg build --watch
cfpkg build -j8      # native cc packages only
```

Native `cc` packages add generated files, tasks, probes, cross-toolchains, and
staged installation; see [`docs/cfpkg-native.md`](../docs/cfpkg-native.md).

## Format, inspect, and package

```sh
cfpkg fmt --check src
cfpkg fmt --style linux --stdout file.c
cfpkg fmt --no-config --lang c - < file.c
cfpkg fmt --list-styles
cfpkg fmt --list-languages
```

`cfpkg fmt --external` allows formatter commands configured per language in
`[fmt.<lang>]`.

```sh
cfpkg dist --list
cfpkg dist
cfpkg distcheck --test -j4
cfpkg package --output demo.tar
cfpkg install --root "$HOME/.local"
```

`cfpkg dist` and `cfpkg package` create source archives; `cfpkg package` also
vendors transitive path dependencies under `vendor/`, packages workspaces, and
`cfpkg package --verify` checks the extracted archive. `cfpkg install` builds
and installs binaries (release profile by default), including from an
extracted package archive.

## Import existing projects

```sh
cfpkg import cargo --workspace --dry-run ../some-cargo-workspace/Cargo.toml
cfpkg import pyproject --dry-run ../some-python-project/pyproject.toml
(cd ../some-python-project && cfpkg import requirements)  # writes vendor/
cfpkg import v --print ../some-v-project/v.mod
cfpkg import cpan --print ../some-perl-project/META.json
cfpkg import swiftpm --print
```

- `import cargo` converts Cargo manifests/workspaces without touching Cargo
  files or sources.
- `import pyproject` converts PEP 621 projects to `cfpkg.toml`; use
  `--best-effort` to warn and skip unsupported non-path dependencies.
- `import requirements` fetches pure-Python wheels/sdists from PyPI into
  `vendor/`, verifies SHA-256, and adds path dependencies to the manifest.
- `import v` and `import cpan` import V and Perl projects; `import swiftpm`
  runs inside a Swift package and uses SwiftPM's own manifest dump.

Each importer supports `--print`/`--dry-run`; use `--force` where supported to
replace an existing manifest.

## Where to read next

- Full guide and command reference: [`docs/cfpkg.md`](../docs/cfpkg.md)
- Native `cc` builds, tasks, probes, and installation:
  [`docs/cfpkg-native.md`](../docs/cfpkg-native.md)
- Python provider and PyPI workflow: [`docs/python.md`](../docs/python.md)
- Rust provider and test/build integration: [`docs/rust.md`](../docs/rust.md)
- Checked-in examples:
  [`examples/cfpkg-demo`](../examples/cfpkg-demo),
  [`examples/cargo-import-demo`](../examples/cargo-import-demo),
  [`examples/cfpkg_polyglot_demo`](../examples/cfpkg_polyglot_demo),
  [`examples/cfpkg-python-demo`](../examples/cfpkg-python-demo),
  [`examples/cfpkg-pypi-demo`](../examples/cfpkg-pypi-demo)
