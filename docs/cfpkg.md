# cfpkg — cfabric package and build tool

`cfpkg` is a zero-dependency C99 build tool for cfabric packages. It provides a
Cargo-style manifest, path/registry/local-git dependencies (including online
sparse-index lookup, checksum-verified `.crate` downloads, and offline cache
extraction), workspaces, lockfiles, deterministic fingerprint caching, build
scripts, targets/profiles, a Cargo manifest importer, dependency inspection,
source archives, and binary installation.

Build it standalone:

```sh
cc -std=c99 -O2 tools/cfpkg/*.c src/lsp/json.c -o cfpkg
./cfpkg --version
```

`cfpkg` looks for `cfabric` via `--cfabric <path>`, `$CFABRIC`, a sibling of the
`cfpkg` executable, or `PATH`.

`cfpkg kernel` drives OS kernel builds (Linux today; Vinix/Darwin-style
targets share the same umbrella, with target-specific pieces under
`kernel <target>` and shared binary tools under `kernel tool`). See
`docs/linux-kernel-boot.md` for the full bring-up story.
`cfpkg kernel linux build [--dry-run] [-jN] <srcdir>` runs the whole
make-free pipeline in-tree (config, generated headers including
`orc_hash.h`/`crc32table.h`/`inat-tables.c`/`capflags.c` and the
default initramfs cpio, vDSO/realmode images, TU compilation,
archives, kallsyms link, bzImage) ending at
`arch/x86/boot/bzImage`; `--dry-run` prints the enumerated
compile commands without writing anything. Set
`CFPKG_KERNEL_TIMING=1` for a per-phase breakdown (compile,
headers, images, link) on stderr. Measured clean builds on the
allnoconfig tree: cfpkg 9.1 s wall at `-j32` / 54.8 s at `-j1`
(after the flop-worklist/var-cache-prefix round; previously
10.9 s / 73.7 s),
vs GCC/kbuild 17.5 s / 151.4 s and CFabric/kbuild-shim
12.0 s / 99.8 s — see the timing matrix in
`docs/linux-kernel-boot.md`.

Kernel config Phase 1 (Kconfig compatibility layer):

```sh
cfpkg kernel linux config <srcdir>
# reads <srcdir>/.config, writes (creating dirs as needed):
#   <srcdir>/include/generated/autoconf.h
#   <srcdir>/include/config/auto.conf
```

Generation follows kbuild's `scripts/kconfig/confdata.c` rules:
in `autoconf.h`, bool `y` becomes `#define CONFIG_X 1`, tristate `m`
becomes `#define CONFIG_X_MODULE 1`, strings keep their quoted C
form, hex gains a `0x` prefix if missing; in `auto.conf`, values are
copied raw (strings unquoted/unescaped); unset symbols are omitted
from both files. The heading carries `Linux/<arch> <version>` from
the top-level Makefile. Output is set-identical to kbuild's own
generated files for the tested allnoconfig tree (entry order follows
`.config`; kbuild emits in symbol-table order).

Internal binary tools (no external `ar`/`objcopy`/`gzip`/`mkpiggy`
needed):

```sh
cfpkg kernel tool ar <out.a> <obj>...              # deterministic GNU ar, with symbol index
cfpkg kernel tool objcopy-binary <in> <out> [section ...]
cfpkg kernel tool gzip <in> <out>                  # fixed-Huffman DEFLATE gzip stream
cfpkg kernel tool mkpiggy <piggy.gz> <out.S>       # boot payload assembly wrapper
```

The tools target the kernel image pipeline's exact steps:
`built-in.a` archives, `vmlinux` → flat binary by PT_LOAD LMA
(and named sections for the 32-bit `setup.elf`), payload
compression, and the `piggy.S` wrapper. Each was verified
byte-identical to its GNU/kernel counterpart on the tested inputs
(`ar rcsD` archives including long member names, `vmlinux`,
`setup.elf`, a 30 MB payload roundtrip through `gzip -d`).
`gzip` emits fixed-Huffman DEFLATE (stored fallback for incompressible input).

Use `b` for `build`, `r` for `run`, `c` for `check`, and `t` for `test`.
`cfpkg new --lang <language>` accepts all 39 compiler frontend IDs and their aliases.
For a single-source Objective-C app, run `cfpkg build --target arm64-macos`
or `cfpkg build --target x86_64-macos` on Linux or macOS. These built-in
targets use CFabric's native frontend and Mach-O linker. A matching
`[target.NAME]` table overrides the preset. Set `flags = ["-fobjc-arc"]`
in the chosen profile for automatic reference counting. The executable
goes under `target/<target>/<profile>/bin/`. Running it requires macOS.

Each package uses its language's source extension and a matching scaffold.
`build` and `check` delegate target compatibility to CFabric; not all frontends
support every native architecture or output kind. In particular, `wrenvm` is a
hosted direct runner (`cfpkg run`), not an artifact generator. Assembly, DYNAMO,
MicroPython and the static Wren variants may require explicit target flags.
Rust and Python retain their own package-graph and test protocols; the generic
providers accept single-source packages and genuine native C/Python dependency trees
for C and TypeScript executables. Python dependencies must be explicit native
ABI libraries (see [the three-language example](../examples/cfpkg_polyglot_demo/README.md));
Python-root packages still use the Python module graph and cannot link C dependencies. Other mixed-language graphs are rejected
rather than silently dropping a dependency. A library scaffold is available
only where a matching template is defined.

The `-r` flag selects the release profile. For example, `cfpkg b -r` runs
`cfpkg build --release`, and `cfpkg help b` shows the build options.

## Checked-in examples

Real workspaces live under `examples/`. The [polyglot example](../examples/cfpkg_polyglot_demo/README.md) compiles and links TypeScript → Python → C in one hosted native process:

- `examples/cfpkg-demo/` — a multi-crate checksum/codec workspace (CRC32,
  Adler32, FNV-1a, Base64, LZ77) using fixed byte buffers because the cfabric
  Rust frontend has no `std`/alloc or runtime I/O yet. It exercises
  `default-members`, custom `[lib]` names, renamed optional dependencies,
  feature propagation, build scripts/caching, tests, `tree`, and `metadata`.
  See [`examples/cfpkg-demo/README.md`](../examples/cfpkg-demo/README.md).
- `examples/cargo-import-demo/` — a Cargo workspace with `default-members`,
  workspace inheritance, build scripts, optional/renamed dependencies, and
  features, intended for `cfpkg import cargo --workspace`. Only Cargo files are
  checked in; run conversion on a temporary copy as shown in
  [`examples/cargo-import-demo/README.md`](../examples/cargo-import-demo/README.md).

Run the manual smoke sequence in a disposable copy of `examples/cfpkg-demo`,
or simply run `make test-cfpkg`, whose tests copy both examples to temporary
directories and verify their outputs without leaving generated files in the
source tree.

## Project layouts

### Binary package

```sh
cfpkg new demo
cd demo
cfpkg run
```

`cfpkg new` creates `cfpkg.toml` and `src/main.rs`. Options:

- `--lib` — create a library package with `src/lib.rs`
- `--bin` — create a binary package (default)
- `--name <name>` — override the package name derived from the directory
- `--workspace` — create a virtual workspace with `members = ["crates/*"]`
- `--lang <language>` — choose package language (`rust` default, or `python` creating `src/main.py` / `src/lib.py` and `language = "python"`)

`cfpkg init [path]` accepts the same `--lib`, `--bin`, `--name`, and
`--workspace` options in an existing or new directory. Existing source files
are preserved.

### Package manifest (`cfpkg.toml`)

`cfpkg` searches the current directory and then its parents for either
`cfpkg.toml` or `cfabric.toml`. The nearest directory wins. If both files
exist there, only `cfpkg.toml` is used, even if it contains errors.

New packages and imports default to `cfpkg.toml`. Commands that edit an
existing manifest keep its filename. To migrate a package, rename
`cfabric.toml` to `cfpkg.toml`. Workspace members can use either name.

```toml
[package]
name = "demo"
version = "0.1.0"
language = "rust"
kind = "bin"          # "bin" or "lib"; defaults to "bin"
build = "build.rs"    # optional; false disables auto-detected build.rs

[[bin]]
name = "demo"
path = "src/main.rs"

[lib]
name = "demo"
path = "src/lib.rs"

[dependencies]
util = { path = "../util" }
alias = { package = "real", path = "../real", optional = true,
          default-features = false, features = ["magic"] }

[dev-dependencies]
testutil = { path = "../testutil" }

[features]
default = ["extra"]
extra = ["dep:alias", "util/feature-name", "util?/optional-feature"]

[profile.ci]
debug = false
flags = ["-g0"]

[target.wasm]
backend = "wasm"
runner = ["node", "runner.js", "{artifact}"]

[target.fpga]
backend = "verilog"
```

Key rules:

- `name` must be a valid package identifier (1–64 letters, digits, `_`, `-`,
  not starting with `-`).
- `version` must be `MAJOR.MINOR.PATCH` with optional `-prerelease`/`+build`.
- A package has one library target (`[lib]` or `kind = "lib"`) and/or one or
  more binary targets (`[[bin]]` or implicit `src/main.rs`).
- Binary and library target paths must be relative and stay inside the package.
- Dependencies may use local `path`, offline registry-style `version`
  (optional `registry`), or local/cached `git` sources (`git`, optional
  `branch`/`tag`/`rev`). See [Dependency sources](#dependency-sources) below.

## Native libraries with pkg-config

For the system compiler, see [native C builds](cfpkg-native.md). The following
section covers the default CFabric compiler.

List system libraries in the package that uses them. For example, a C
executable can request both zlib and SQLite with the following manifest.

```toml
[package]
name = "demo"
version = "0.1.0"
language = "c"
pkg-config = ["zlib >= 1.2", "sqlite3"]
```

For native CFabric builds, cfpkg passes each request from the package and
its active path dependencies to the compiler as a separate `--pkg` argument.
CFabric reads the `.pc` files directly, including their requirements, compiler
flags and linker flags. Set `PKG_CONFIG_PATH` to search additional directories
or `PKG_CONFIG_LIBDIR` to replace the default search directories.

System libraries are installed separately and are outside `cfpkg.lock`.
Builds and checks with these requests always rerun the compiler so changes
to installed packages take effect. External toolchains manage their own flags.

## Commands

| Command | Purpose |
| :--- | :--- |
| `cfpkg new [options] <path>` | Create a binary/library package or workspace |
| `cfpkg init [options] [path]` | Initialize a package/workspace in an existing directory |
| `cfpkg build [options]` | Build binaries or a standalone library |
| `cfpkg run [options] [-- args...]` | Build and run a binary |
| `cfpkg check [options]` | Type-check targets without emitting artifacts |
| [`cfpkg fmt [options] [paths...]`](#formatting) | Format source files or check their formatting |
| `cfpkg test [options]` | Run `#[test]` functions across targets |
| `cfpkg clean` | Remove the workspace/package `target/` directory |
| `cfpkg tree [options]` | Print the resolved dependency tree |
| `cfpkg metadata [options]` | Print Cargo-style JSON metadata |
| `cfpkg add <dep> --path <dir>` | Add/update a path dependency |
| `cfpkg remove <dep>` | Remove a dependency |
| `cfpkg distcheck [--test]` | Build and verify a freshly extracted distribution |
| `cfpkg dist [options]` | Create a versioned source release and SHA-256 checksum |
| `cfpkg package [options]` | Create a deterministic `.tar` source archive |
| `cfpkg install [options]` | Build and install package binaries |
| `cfpkg import <source> [options] [path]` | Import from `cargo`, `swiftpm`, `pyproject`, `requirements`, `v` or `cpan`. See `cfpkg import <source> --help` for options. |
| `cfpkg help <command>` | Show command help |

Common build options:

- `--profile <name>` / `--release`
- `--target <name>` (default `host`)
- `--bin <name>` — select one binary target
- `--lib` — select the library target
- `-p, --package <name>` — select a workspace member
- `--workspace` — select all workspace members
- `-f, --features <list>` / `-n, --no-default-features` / `--all-features`
  Combine the short options as `-nf <list>` to enable features without defaults.
- `--cfabric <path>`
- `--assume-deps-checked` (development only; Rust `check` only)

### Caching and iterative workflows

`cfpkg` keeps two persistent caches under `$CFPKG_HOME/cache/` (never in
`vendor/`, `$CARGO_HOME`, or Cargo caches), and writes cache entries atomically:

- **Resolved target graphs** — `$CFPKG_HOME/cache/graphs/`. The key includes the
  cfpkg version/format, root/workspace manifests, `cfpkg.lock`, active feature
  activation, and selected target. A cache hit skips dependency manifest
  scanning, feature unification, and graph construction for that target.
- **Per-crate Rust frontend checks** — `$CFPKG_HOME/cache/checks/`. The key
  covers a crate's tree checksum, active features, dependency closure hashes,
  target/profile flags, and build-script cfg values. Entries also record the
  cfabric executable's content hash, so changing the compiler/frontend
  invalidates dependency results automatically by default.
  `cfabric` still parses all crates (declarations are needed to check the root)
  but skips check/borrow/fold/lower work for trusted dependency crates.
  Progress is recorded per crate, so dependencies that completed before a
  later crate failed are reused on the next run.

For fast downstream iteration, `--assume-deps-checked` (or
`CFPKG_ASSUME_DEPS_CHECKED=1`) reuses cached dependency check results even when
the cfabric binary changed. This is a development-only escape hatch: a cached
dependency may hide a newly introduced frontend regression. Without the flag,
cached dependencies are only reused while the cfabric content hash matches.
Set `CFPKG_NO_CACHE=1` to disable both persistent caches.

Workflow tips:

- Keep `cfpkg.lock` between runs unless you are specifically testing lockfile
  generation; it lets the resolver and graph cache stay stable.
- Keep one workspace/target directory per feature set (for example, do not
  share one target directory between default features and
  `--no-default-features`).
- The existing per-target success fingerprint under
  `target/cfg/fingerprints/` remains the fast path for unchanged checks/builds;
  the per-crate cache makes a changed frontend or a previously failing check
  much cheaper instead of rechecking every dependency from scratch.

### Dependency sources

```toml
[dependencies]
local = { path = "../local" }
registry_crate = { version = "^1.2.3" }
git_crate = { git = "../repos/git-crate", rev = "0123456789abcdef" }
```

- **Path dependencies** resolve relative to the dependent package directory.
  An optional `version` requirement is checked against the target package.
- **Registry-style dependencies** require `version` and resolve from local
  caches first:
  1. project/workspace `vendor/` directories (`vendor/<name>/`,
     `vendor/<name>-<version>/`, or any directory containing matching
     `Cargo.toml`/`cfpkg.toml` package metadata)
  2. `$CFPKG_HOME/registry/cache/.../<name>-<version>.crate` and
     `$CFPKG_HOME/cache/.../<name>-<version>.crate` Cargo `.crate` archives
     (default `$CFPKG_HOME` is `$HOME/.cache/cfpkg`)
  3. `$CFPKG_HOME/registry/src/...` extracted crate directories
  4. `$CARGO_HOME/registry/src/...` only when explicitly enabled with
     `CFPKG_USE_CARGO_CACHE=1` (read-only)
  5. `$CARGO_HOME/registry/cache/.../<name>-<version>.crate` archives only
     when `CFPKG_USE_CARGO_CACHE=1` (read-only)
- When no local candidate satisfies the requirement (and `CFPKG_OFFLINE=1` is
  not set), cfpkg fetches the crates.io sparse index entry, selects the highest
  non-yanked matching version, downloads the `.crate` archive with the system
  `curl` executable, verifies its SHA-256 against the index `cksum`, and caches
  it under `$CFPKG_HOME/registry/cache/cfabric-online/`. Index files are cached
  under `$CFPKG_HOME/registry/index/cfabric-online/`.
- Online endpoints can be overridden with `CFPKG_INDEX_URL` (default
  `https://index.crates.io`), `CFPKG_CRATES_URL` (default
  `https://static.crates.io/crates`), and `CFPKG_CURL` (default `curl`).
  `file://` URLs are supported directly (without invoking curl), which is useful
  for local mirrors and tests. Set `CFPKG_OFFLINE=1` to disable network access.
- `.crate` archives are unpacked by cfpkg itself (no Cargo process is invoked)
  into `$CFPKG_HOME/registry/src/cfabric-archives/<name>-<version>/`. Archive
  extraction verifies the gzip CRC32/size trailer, tar header checksums, the
  expected top-level `<name>-<version>/` directory, the extracted package
  identity, and rejects path traversal, absolute paths, symlinks, hard links
  and device entries.
- Common Cargo-style semver requirements are supported: bare version (caret
  semantics), comparison operators, wildcards, and comma-separated clauses.
  The matching candidate with the highest version is selected deterministically.
- **Git dependencies** resolve from local paths (relative to the dependent
  package directory) or `file://` URLs, or from
  read-only checkouts under `$CFPKG_HOME/git/checkouts/...` or an opt-in Cargo
  git cache. `branch`, `tag`, and `rev` are mutually exclusive; the checked-out
  commit must match the requested ref. cfpkg never checks out, fetches, or
  mutates a repository.
- **Cache and safety policy:** cfpkg never writes to `vendor/`, `$CARGO_HOME`,
  or Cargo caches. Cargo registry source-cache entries must contain
  `.cargo-ok`; Cargo `.crate` archives are read-only and extracted only into
  cfpkg's own cache. Download caches live under `$CFPKG_HOME`; downloads are
  written atomically and verified against the sparse-index SHA-256 before
  becoming visible. External crate trees are rejected if they contain
  symlinks, and `.cargo-checksum.json` file hashes are verified when present.
- External registry/git packages may have `cfpkg.toml` or Cargo-only
  `Cargo.toml`. Cargo manifests are read in-memory (package metadata, library
  path, direct dependencies, and features); external build scripts are
  disabled and `proc-macro = true` dependency crates are skipped (the Rust
  frontend emulates the subset it needs) without pulling in their macro-only
  dependency trees. External Cargo target-specific dependency tables are
  filtered with a host `cfg(...)` evaluator, and feature references to
  target-excluded optional dependencies are ignored; self dev-dependencies
  (path `"."`) are skipped during graph resolution; `workspace = true`
  inheritance is still ignored for external crates.
- A `registry` name is accepted for manifest compatibility; custom registry
  names do not yet select separate online index/download namespaces.

### Standalone libraries

Run `cfpkg build` inside a library package, or `cfpkg build -p mylib` from
its workspace. For packages with both binaries and a library, use
`cfpkg build --lib` to select the library. Native Rust builds emit a
relocatable object at `target/host/dev/lib/lib<name>.o` by default.
Other backends check the library without emitting an object.
`cfpkg test --lib` compiles and runs the library's unit tests separately.
`cfpkg run` requires a binary.

### External Rust source libraries (experimental)

Set `CFABRIC_RUST_SRC` to an absolute path to the Rust source tree's
`library` directory. For example, with rust-src already installed:

```sh
CFABRIC_RUST_SRC="$HOME/.rustup/toolchains/stable-aarch64-apple-darwin/lib/rustlib/src/rust/library" cfpkg check
```

The native Rust provider adds `core/src/lib.rs`, then `alloc/src/lib.rs`
and `std/src/lib.rs` if present, in that order. Each layer can import
earlier layers. The package and its dependencies can import these crates.
CFabric reads their sources as part of the same compilation. Neither Cargo
nor rustc is invoked. Unset the variable to use the default virtual crates.
Builds with external sources bypass the artifact cache so edits to external
modules are visible immediately.

When loading `std`, the provider also looks for `libc/src/lib.rs`,
`unwind/src/lib.rs`, `std_detect/src/lib.rs`, `hashbrown/src/lib.rs` and
`cfg-if/src/lib.rs`, plus `rustc-demangle/src/lib.rs`. The last two crates
are imported as `cfg_if` and `rustc_demangle`. The provider does not download crates.

For Rust 1.95, assemble a separate tree using Python 3.12+ and local
`.crate` archives for these four registry packages. The helper verifies
their versions and SHA-256 checksums against `library/Cargo.lock` and
links the existing source directories without modifying the installation.
Run from the CFabric checkout with `LIBRARY` pointing to rust-src's
`library` directory and `CACHE` to a directory of archives. Additional
cache directories can follow `"$CACHE"`. The destination must be new.

```sh
python3 tests/cfpkg/rust_src.py "$LIBRARY" --stage "$PWD/rust-library" --cache "$CACHE"
export CFABRIC_RUST_SRC="$PWD/rust-library"
```

This supplies sources for the current import graph. The frontend cannot
yet compile the full upstream Rust 1.95 library.
To exercise an unmodified upstream module in isolation, run
`python3 tests/cfpkg/rust_src.py /absolute/path/to/library` from this repository.

For parser diagnostics with an external source tree, set
`CFABRIC_RUST_PROBE=crate::query cfpkg check` to parse only the package's
`query` module. Use `crate` for its root or a dependency path such as
`core::num::bignum`. The compiler still scans the graph and resolves imports.
Definitions from other modules can be unavailable during this isolated
parse. A probe always exits with a nonzero status, even when parsing
succeeds. It neither checks the entire program nor emits an object.
Unset the variable for normal builds.

### Rust packages requiring the standard library

CFabric is the default compiler. For a Rust package with a matching
`Cargo.toml`, set `toolchain = "cargo"` under `[package]` in `cfpkg.toml`
to use Cargo on the host for `build`, `check`, `test`, and `run`. This requires
`cargo` on PATH. Pass `--cfabric <path>` to explicitly use CFabric instead.

cfpkg selects the package by name and sets its target directory. Cargo uses
the local Cargo manifest, its own dependency graph, build scripts, profiles
and lockfile. A plain `cfpkg test` includes Cargo integration tests and
doctests. Use `--lib` to restrict the run to library unit tests.
This setting applies to the selected root, not to dependencies compiled as
part of a CFabric graph. It does not support `cfpkg install` or cross targets.

### C packages using external build tools

For a C package, set `language = "c"` and one of these `toolchain` values
under `[package]`: `make`, `configure`, `meson`, or `cmake`. The selected build
system owns the source list, include paths, flags, and platform definitions.

- `make` requires a local `Makefile` and runs `make all`. For `build` and `run`,
  `--bin NAME` selects a declared `[[bin]]` and runs `make NAME`. With
  multiple binaries, `run` defaults to the binary matching the package name
  if one exists.
- `configure` runs `./configure` followed by `make`.
- `meson` configures `build/cfabric` and compiles with Meson/Ninja.
- `cmake` configures `build/cfabric` and builds it with CMake.

`cfpkg build` invokes the selected build, `cfpkg run` builds and executes the
binary named by the manifest, and `cfpkg clean` cleans the toolchain output.
CFabric-specific build options such as `--release`, `--check`, tests, and
`cfpkg install` are not supported by these external toolchains.

### Native C projects

The repository root uses `toolchain = "cc"`. See the [native C guide](cfpkg-native.md)
for parallel builds, source groups, incremental compilation, generated files,
tasks, probes, cross-toolchains and staged installation.

```sh
./cfpkg build -j --compile-commands
./cfpkg run -- --version
./cfpkg task docs
```

### Formatting

Format a single file with no project configuration. The first command previews
the result, the second writes it, and the third checks it without writing.

```sh
cfpkg fmt --no-config --style radare2 --stdout file.c
cfpkg fmt --no-config --style radare2 --indent tabs file.c
cfpkg fmt --no-config --style radare2 --check file.c
cfpkg fmt --no-config --lang c --indent 2 - < file.c
```

By default, `cfpkg fmt` updates changed files in place using a temporary file
and rename. `--check` lists files needing changes and exits 1 if any differ.
Use `--stdout` with a single file or `--lang LANGUAGE -` with stdin.
`--list-languages` lists the registered languages and file extensions.
`--lang` overrides detection for explicit files and filters directory scans.

With no paths, formatting starts at the project root. With one path, configuration
discovery starts there. With multiple paths or stdin it starts in the current
directory. The nearest directory containing `cfpkg-fmt.toml` or either package manifest
wins, with the standalone file taking priority in the same directory.
`--config PATH` chooses a file explicitly. `--no-config` bypasses discovery and
requires explicit input. Directory scans skip symlinks, hidden entries, nested
Git checkouts and common dependency and build directories. Pass a nested
checkout as an explicit path to format it. Set `[fmt].include` to limit
directory scans to matching files. The default includes all recognized files.
`exclude` skips matching files or directories and takes precedence over
`include`. Patterns with a slash match project-relative paths and `*` can
span directories. Other patterns match individual names. Explicit files
bypass both lists.

#### Choosing a style

Run `cfpkg fmt --list-styles` to see the available presets and their scope.
Try a preset on a single file or check a mixed-language tree.

```sh
cfpkg fmt --style allman --stdout main.c
cfpkg fmt --style=compact --stdout src/app.ts
cfpkg fmt --style idiomatic --check src
```

| Shared preset | Effect |
| :--- | :--- |
| `default` | Keep each language's built-in defaults. |
| `tabs`, `spaces2`, `spaces4` | Set indentation to tabs, two spaces or four spaces. |
| `compact` | Use two spaces. The non-C formatter preserves existing comma and assignment spacing. |
| `readable` | Use four spaces and normalize spacing where the language allows it. |
| `idiomatic` | Use tabs for Go and V, two spaces for JavaScript, TypeScript, Ruby and Lua, and four spaces for most other languages. |

C presets model selected conventions of each style. The native formatter
uses soft column limits at argument and expression boundaries.

| C preset | Layout |
| :--- | :--- |
| `knr` | Four spaces and attached opening braces. |
| `allman` | Four spaces with opening braces on their own lines. |
| `linux` | Tabs, case labels aligned with their switch, 80 columns. |
| `llvm` | Two spaces, 80 columns. |
| `google` | Two spaces, pointer stars next to the type, 80 columns. |
| `radare2` or `r2` | Hard tabs, one level for continuations, switch-aligned cases, no column limit. |

Both TOML files use the same sections. A project can select a shared style
and override it for individual languages. During mixed directory scans a C
preset affects only C files. Pairing `--style linux` with `--lang python`
is an error. Use a single section per language, including aliases such as
`ts` and `typescript`.

```toml
[fmt]
style = "idiomatic"

[fmt.c]
style = "radare2"

[fmt.ts]
style = "compact"
space-after-comma = true
```

The formatter selects the first available preset from `--style`, the language
section, the global `[fmt]` section and `default`. It then applies explicit
global rules followed by language-specific rules. For example, the TypeScript
section above restores comma spacing while retaining compact assignment spacing.

Use `indent = "tabs"` for hard tabs or `indent = 4` for four spaces.
`--indent tabs` and `--indent N` take precedence over all built-in settings.
Space counts range from 1 to 16. The alternative `indent-width` takes 0 for
tabs. Use `--no-config` to try an unmodified preset.

#### Customizing individual rules

```toml
[fmt]
indent = 4
include = ["src/*.c", "include/*.h", "src/*.ts"]
exclude = ["generated", "src/tables/*.c"]

[fmt.c]
style = "radare2"
indent = "tabs"
space-before-calls = true
space-before-definitions = false
space-before-prototypes = false
space-before-controls = true
indent-cases = false
indent-extern-blocks = false
indent-unbraced = true
foreach-macros = ["each_item", "each_item_safe"]
tight-calls = ["WRAP", "TYPE_"]
type-names = ["item", "counter"]
space-before-ternary = false
space-after-ternary = true
column-limit = 140

[fmt.ts]
indent = 2
space-after-comma = true
```

The built-in C formatter classifies tokens before laying out code. The
`radare2` preset (alias `r2`) formats `int f(int x)`, `f (x)`, and `x? a: b`
and leaves declarations inside an `extern "C"` wrapper at their normal depth.
It preserves C tokens, so it indents unbraced statements without adding braces.
No external formatter is required.
C rules can also be set in the following groups.

| Area | Additional options |
| :--- | :--- |
| Layout | `braces-on-new-line`, `indent-labels`, `spaces-in-initializers`, `continuation-indent` and `condition-indent` (0–8 levels). A column limit of 0 disables wrapping. |
| Declarations | `space-before-pointer`, `space-after-pointer`, `space-around-member-declarators`, `space-before-attributed-prototypes` |
| Expressions | `space-after-casts`, `space-after-sign-before-parens`, `space-after-multiply-before-parens`, `preserve-header-expressions` |
| Macros | `format-macro-bodies`, `preserve-macro-calls`. Spliced definitions, stringification and token pasting are preserved. |

`indent-extern-blocks` adds a level inside `extern "C"` or `extern "C++"`.
`indent-unbraced` indents a control statement's body when it starts on the
next line. Both default to true, except that `radare2` turns off
`indent-extern-blocks`. The preset enables `space-after-negation-before-parens`
for expressions such as `! (a && b)` and `~ (x | y)`.

Projects can supply lists of C identifiers. Each list defaults to empty
and a language-specific list replaces the global list.

* `foreach-macros` gives loop macros the spacing and indentation of control
  statements, including unbraced loop bodies.
* `tight-calls` keeps named calls tight, such as `WRAP(x)`, even with
  `space-before-calls` enabled.
* `type-names` identifies typedefs and macros that expand to types. For
  example, listing `item` and `TYPE_` lets the formatter distinguish
  `item *p` and `TYPE_(item) *p` from multiplication.

Other frontends use conservative lexical formatting. They preserve line
boundaries and support `trim-trailing-whitespace`, `space-after-comma` and
`space-around-assignment` per language. Indentation uses brace depth or
existing nesting levels. Fixed-column Dynamo and Fortran keep their leading
columns. Some embedded text forms cause the formatter to preserve the file
apart from its final newline.

For language-specific parsing and layout, configure a formatter command and
run `cfpkg fmt --external` in a trusted project.

```toml
[fmt.rust]
command = ["rustfmt", "--emit", "stdout"]

[fmt.go]
command = ["gofmt"]
```

Each command receives one file on stdin and returns formatted source on
stdout. Arguments are passed directly without shell expansion. The command
controls its own indentation. A failed command, binary output or empty output
for a nonempty file leaves that file unchanged.

### Inspect package features

Run `cfpkg features` inside a package to see its features, activation state,
requirements and descriptions. The command resolves local feature selections
without compiling, running probes or invoking pkg-config. The `default` group
is excluded from the count. Inspect it with `cfpkg features default`.

```sh
cfpkg features swift            # Details, including native macros and source patterns
cfpkg features -nf swift        # Enable only Swift and its dependencies
cfpkg features --tree swift     # Follow requirements and enabled features
cfpkg features --reverse c      # Find features that depend on C
cfpkg features -d -q            # One disabled feature per line
cfpkg features -nf swift -a -j  # JSON for the full selection, including inactive entries
cfpkg features --has swift      # Silent exit status 0 for active, 1 for inactive or unknown
```

Use the build flags `-f LIST`, `-n`, `-nf LIST` or `--all-features` to simulate
a selection. Native cc projects also accept `--no-features LIST`. A simulation
shows enabled entries by default. Choose `-a/--all`, `-e/--enabled` or
`-d/--disabled` to control which entries appear. Tree output marks repeated
nodes with `(*)`. Use `-q/--quiet` for names or `-j/--json` for a JSON object
with `package`, `features`, `enabled_count` and `total`. Each entry includes its
direct edges, default state and current state.

Array declarations remain shorthand for `enables`. Use a table to add metadata
or constraints in any package.

```toml
[features]
default = ["fast"]
core = []
small = []
fast = { description = "Fast mode", category = "speed", requires = ["core"], conflicts = ["small"] }
```

Both `requires` and `enables` activate features transitively. Native builds can
skip an enabled member with `--no-features`, but disabling a requirement is an
error. A conflict declared on either side rejects the combination after
resolution. Native feature tables also accept build settings such as
`macro = "WITH_FAST"` and `pkg-config = ["libfast"]`. Detail and JSON output
show the defines and source patterns that enabling the feature contributes.

### Dependency features

Dependencies support:

- `path` — local package directory
- `version` — offline registry-style requirement resolved from `vendor/` or
  read-only caches
- `git` — local checkout/cached git source with optional `branch`/`tag`/`rev`
- `package` — real package name when the dependency key is a rename
- `optional = true` — include only when activated by a feature
- `default-features = false` — do not enable the dependency's `default` feature
- `features = [...]` — features to enable on the dependency

Feature members support:

- `"other-feature"` — nested feature
- `"dep:<dependency>"` — activate an optional dependency
- `"<dependency>/<feature>"` — enable a dependency feature and activate it if
  optional
- `"<dependency>?/<feature>"` — weak dependency feature; only applies if the
  dependency is enabled by something else

Optional dependencies also have an implicit feature of the same name.

Features are unified across all incoming dependency edges: when the same
package is reached again with additional requested features, cfpkg merges the
feature sets and re-expands the package's dependencies. The lockfile graph
activates every feature of the locked root package, but transitive crates only
receive features requested by their dependents, avoiding optional-dependency
cycles that can never be enabled together.

### Workspaces

Virtual workspace root:

```toml
[workspace]
members = ["crates/*"]
exclude = ["crates/old"]
default-members = ["crates/app"]
```

- Members are expanded from glob patterns and sorted deterministically.
- Workspace members share `<workspace>/target/` and `<workspace>/cfpkg.lock`.
- `default-members` limits the packages selected by root workspace commands
  unless `--workspace` or `-p` is passed.
- Selecting a member with `-p` works from the workspace root or member dirs.
- `cfpkg build` builds binaries and standalone libraries in the shared target directory.
- `cfpkg run` requires a single binary or an explicit `-p`/`--bin`.

## Watch mode

During development, keep a build running in the foreground:

```sh
cfpkg build --watch
cfpkg b -r --watch
cfpkg build -nf c,ts --watch -j4  # CFabric repository, native cc
cfpkg build --workspace --watch
```

The first build runs normally. Every 500 ms thereafter, cfpkg checks file
metadata for additions, removals and edits in the package/workspace trees and
their local path dependencies, including manifests, modules and other files
such as local headers or data consumed by the compiler. Build-script
`rerun-if-changed` paths from the saved script state are also watched, even
outside the package. Changes use the regular build/cache pipeline, so a
timestamp-only change with identical contents need not recompile a target.
Builds are serial and changes during a build are checked again afterwards.
A compilation error leaves the watcher running; press Ctrl-C to stop.

The watcher deliberately uses the same conservative package-tree inputs as
the build cache rather than attempting to infer language-specific imports.
Generated `target/`, `compile_commands.json` and `cfpkg.lock` entries at package roots and all
`.git/` entries are ignored, but source directories such as `src/target/`
are still tracked. Directory symlinks are not traversed, but explicitly
declared source and build-script paths are tracked. Other arbitrary inputs
outside these trees must be declared by build scripts; the compiler does
not expose a complete imported-file list to cfpkg.

The same `build --watch` command works for every language provider, native
`cc`, Cargo, Make, configure, Meson and CMake. Each rebuild rereads the manifest
and keeps the original build options. Normal target and toolchain limits still
apply. For native builds, keep generated files in `target/` to avoid extra
polls. For Make, configure, Meson and CMake, cfpkg takes a fresh tree snapshot
after the tool finishes so in-tree outputs do not cause a rebuild loop.
Edits made during those builds to files outside the declared source and
build-script paths may need a second save.

## Lockfile and cache

`cfpkg.lock` is generated at the package/workspace root. It contains one
`[[package]]` entry per workspace member and transitive dependency with sorted
names, versions, relative paths, SHA-256 package tree checksums, and sorted
dependency package names. Registry entries also record `source = "registry"`;
git entries record `source = "git"`, the git source, and resolved `rev`.

Build fingerprints cover:

- cfpkg version
- manifest, profile, target, feature, and mode settings
- cfabric binary identity
- each package graph node's source path and package tree checksum
- active dependency features and build-script cfg and generated output

On a cache hit `cfpkg` prints `Fresh <package> v<version> (<profile>)` and does
not rerun compilation or build scripts. Package tree checksums include all
files except root `target/`, root `cfpkg.lock`, and `.git`.

List generated files or directories in `.cfpkgignore` at the package root
to exclude them from tree checksums and watch scans. Use one literal
package-relative path per line, such as `examples/demo/build/`. Leading
and trailing slashes are optional. Lines beginning with `#` are comments.
Globs are unsupported. Keep all source inputs tracked. Changing
`.cfpkgignore` itself invalidates the package fingerprint.

For a package with a known set of sources, `[package]` can declare
`inputs = ["v.mod", "lib/v3d/*.v"]`. This replaces the recursive scan and
`.cfpkgignore` for lockfile, build and watch checks. Paths are relative to the
package root. Only the filename can contain `*` or `?`. Directories are
never traversed. The manifest, primary binary and library entries, and any
explicit build script are always included. List every other input, including
headers, embedded assets, extra sources and implicit build scripts.

On POSIX systems, declared inputs reuse file digests from
`target/cfg/inputs-v1` when the path, device, inode, size, modification
time and change time match. Set `CFPKG_TRACE_INPUTS=1` to see reuse counts.
Use `CFPKG_NO_CACHE=1` to force a content read on filesystems with coarse
or unreliable timestamps.

## Build scripts

`build.rs` is detected automatically, or configured with
`[package] build = "path.rs"`. `build = false` disables scripts.

Build scripts are compiled with cfabric and executed for the root package and
active path dependencies. Build scripts from external registry/git
dependencies are disabled by default. Scripts receive `OUT_DIR`, `CARGO_MANIFEST_DIR`,
`CARGO_PKG_NAME`, `CARGO_PKG_VERSION`, `PROFILE`, `DEBUG`, `OPT_LEVEL`, `TARGET`,
`HOST`, and `CARGO_FEATURE_*` variables.

Supported output directives (both `cargo:` and `cargo::` prefixes):

- `cargo:rustc-cfg=<cfg>` — passed to cfabric as `--cfg <cfg>`
- `cargo:rustc-env=<NAME>=<VALUE>` — exported while compiling and cached
- `cargo:warning=<message>` — printed on script runs
- `cargo:rerun-if-changed=<path>` — file/directory content checksum
- `cargo:rerun-if-env-changed=<VAR>` — environment value hash
- `cargo:rustc-check-cfg=<cfg>` — accepted and ignored

Unsupported directives such as `rustc-link-lib` and `rustc-link-search` emit
warnings. Cached `rustc-env` values are part of the build fingerprint.

Rust sources can read compile-time environment values with `env!("NAME")`,
which errors at compile time when the variable is missing. `option_env!` is not
supported by the cfabric Rust frontend yet.

Build-script binaries, outputs, and cached state live under
`target/cfg/build/<hash>/`. A cached script is rerun only when the script,
manifest, cfabric, watched inputs, or watched env vars change. Without
`rerun-if-changed`, package tree changes trigger a rerun. Cached warnings are
not replayed on hits.

## Targets and profiles

Built-in profiles are `dev` and `release`. Custom `[profile.<name>]` tables can
set `debug` and append raw `flags`.

Built-in target `host` uses the native backend. Custom `[target.<name>]` tables
support:

- `backend = "native" | "wasm" | "verilog"`
- `flags = [...]`
- `runner = [...]` — `{artifact}` is replaced with the built artifact path

Native targets produce `target/<target>/<profile>/bin/<name>`. Wasm targets
produce `.wasm` files and use the generated Node runner. Verilog targets
produce `.v` files under `rtl/` and cannot be run directly.

## Inspection and editing

- `cfpkg tree [--depth n] [-p pkg] [--workspace] [features...]`
- `cfpkg metadata [--no-deps] [--format-version 1]`
  - JSON includes `packages`, `workspace_members`, `workspace_root`,
    `target_directory`, `version`, `cfpkg_version`, and `resolve`.
  - Packages can include `include_dirs` and `grow_buffers` for
    [C analysis in the LSP and CFDoc](lsp.md#c-header-search-paths-and-buffer-limits).
    For native `cc` packages, `[build].includes` supplies the first search
    paths. The `dev` and `lsp` profiles can add `-I` and `--grow-buffers`.
- `cfpkg add <name> --path <dir> [--dev] [--optional] [--no-default-features]
  [--features a,b] [--package <real>]`
  - preserves unrelated manifest lines and comments
  - validates the dependency package name and resulting manifest
- `cfpkg remove <name> [--dev]`
  - refuses to remove a dependency still referenced by a feature

## Packaging and installation

### `cfpkg dist`

Run `cfpkg dist --list` to review the release contents. Run `cfpkg dist` to
create `target/dist/<name>-<version>.tar.gz` and a matching `.sha256` file.
Use `-o path.tar` for uncompressed ustar or `--output path.tar.gz` for gzip.
Files are rooted at `<name>-<version>/`. The archive normalizes ownership,
timestamps and permissions while preserving executable files.

At a Git checkout root, cfpkg uses the tracked file list and reads current
working-tree bytes, including unstaged edits. Missing tracked files, symlinks
and submodules are rejected. Outside a checkout root, it collects regular
files from the project tree, skipping build outputs such as `target/`,
`build/` and `dist/`. Review the list before distributing, especially for
private files. No dependencies outside the project are copied automatically.

### `cfpkg distcheck`

Run `cfpkg distcheck` to create the release, extract it with `tar` into a
temporary directory, build it and run `clean`. Native cc projects also
install into a temporary staging directory and uninstall from it. Pass
`--test` to run the package test command after building, or `-j4` to use
four parallel jobs for cc builds. The release archive remains in place.
This runs the project's own commands with your normal permissions.

From the CFabric checkout, `make dist` runs `./cfpkg dist`. Use
`make distcheck` to verify the extracted release with parallel builds and
the cfpkg test suites.

### `cfpkg package`

- Creates `target/package/<name>-<version>.tar` by default.
- `--output <path>` writes elsewhere; `--list` prints files only.
- POSIX ustar archive, deterministic, preserving executable modes.
- Excludes `target/`, `cfpkg.lock`, `.git/`.
- Currently limited to standalone packages without path dependencies;
  workspace manifests are rejected.

### `cfpkg install`

- Builds binaries using the `release` profile by default.
- Installs to `<root>/bin/<name>`; default root is `$HOME/.local`.
- Supports `--root <dir>`, `--profile`, `--bin`, `--target`, `--features`,
  `--no-default-features`, `--all-features`, `--cfabric`.
- Only native targets are supported; library targets cannot be installed.

## V modules

Run `cfpkg import v [directory|v.mod]` to create `cfpkg.toml` beside the
module. Use `--print` or `--dry-run` to preview and `--force` to replace an
existing manifest. The importer reads literal module fields and lists external
dependencies in comments. Install those dependencies separately.

It looks for `main.v`, `src/main.v`, `src/lib.v`, a file named after the
package, or a single non-test V source. Use `--entry path/to/file.v` relative
to the module to select a different source. A module declaration other than
`module main` selects a library. Only one source is imported.

## CPAN projects

Run `cfpkg import cpan [directory|META.json|cpanfile]` to create a `cfperl`
manifest. A directory selects `META.json` first, then `cpanfile`. Use
`--entry bin/my-tool` to select a script or `--entry lib/My/Tool.pm` for a
library. Paths are relative to the project. Local `lib/` is added to the
Perl search path for development and release builds. Use `--print` or
`--dry-run` to preview and `--force` to replace an existing manifest.

The importer reads the distribution name, version and runtime requirements
from CPAN metadata. A standalone `cpanfile` uses the directory name and
version `0.1.0`. It accepts literal statements such as `requires 'JSON', '4.0';`
and rejects other Perl code without executing it. External requirements are
recorded in comments and must be installed separately. Versions that need
conversion are preserved in comments. Short numeric versions are padded with
zeros when possible, with `0.0.0` as the fallback.

## import swiftpm

Run `cfpkg import swiftpm` in a trusted Swift package directory or pass the
directory or its `Package.swift` path. SwiftPM evaluates the manifest as
Swift code. The importer calls `swift package dump-package` for settings
and `swift package describe --type json` for the resolved source list.
Use `--print` or `--dry-run` to preview. Existing manifests are preserved.

```sh
cd examples/swift
../../cfpkg import swiftpm --print
../../cfpkg run
swift run Dice
```

The importer selects the sole executable target, ignoring tests and unrelated
targets. If there are multiple executables, use `--target NAME`. It uses the
target name for the binary and assigns version `0.1.0`. SwiftPM resolves custom
paths and exclusions. The first file becomes `[[bin]].path` and the remaining
files go in the same table's `extra-sources` array. CFabric compiles up to 256
Swift files together in the listed order. Adjust that order if a declaration
must precede its use. The sources must fit [CFabric's Swift subset](swift.md).

Target dependencies stop the import by default. To inspect or port just the
executable sources, run `cfpkg import swiftpm --sources-only --print`. This
warns and records the omitted dependencies in comments. It does not fetch,
compile or link their modules. Resources and plugins remain unsupported.
Only unconditional `.linkedFramework("Security")` style settings are accepted.

For a native macOS executable, put `frameworks = ["Security", "Network"]`
in `[package]` to pass one `-framework` argument per library at link time.
Framework linking alone does not provide Swift declarations for SDK APIs.

## Cargo import (`import cargo`)

```sh
cfpkg import cargo [--workspace] [--dry-run|--print] [--force]
                   [--best-effort] [Cargo.toml]
```

Converts Cargo manifests (including workspace roots/members) to
`cfpkg.toml` without modifying Cargo files or sources.

Supported conversions:

- package name/version, workspace inheritance for `version`
- `[[bin]]`, `[lib]`, auto-discovery of `src/lib.rs`, `src/main.rs`,
  `src/bin/*.rs`
- path, registry-style (`version`), and `git` dependencies, renames, optional
  dependencies, default-features, dependency features
- features including `dep:` and dependency feature syntax (including weak
  `dep?/feature`)
- `[workspace]` members/exclude/default-members, workspace dependencies
- `[target.<...>.dependencies]` and dev-dependencies (merged with a warning
  that target conditions are not preserved)
- profiles' `debug` settings
- build scripts (`build.rs`, custom `package.build`, `build = false`)

Build-dependencies and target-specific build-dependencies remain unsupported
and fail by default. `--best-effort` turns skippable errors into warnings and
comments out unrepresentable dependency entries where possible.

## Known limitations

- Registry dependency resolution supports online crates.io sparse-index lookup
  and `.crate` downloads (using system `curl` for HTTP(S)), but network git
  fetching is not implemented. Custom registry names do not select separate
  online index namespaces.
- External Cargo.toml support is library-focused: target-specific dependency
  tables, dev-dependencies, and workspace inheritance are ignored; external
  build scripts are disabled; proc-macro dependency crates are skipped.
- A package graph currently permits one active version per crate name.
- Whole-graph Rust compilation uses cfabric's single compilation unit:
  feature cfg flags and build-script cfg output are global to the compiler
  invocation, so same-named cfg values can be visible across crates in one
  graph. Dependency features are propagated in graph resolution and passed as
  cfabric `--cfg` flags.
- Native Rust library objects contain machine code without Rust crate metadata.
  Path dependencies are still compiled from source as part of the crate graph.
- Build scripts do not support linker directives.
- The Rust frontend supports `env!("NAME")` but not `option_env!`.
- `env!` values from all build scripts share the single compilation
  environment, like cfabric `--cfg` values.
- External process environment values read directly by `env!` are not yet
  included in fingerprints, so changing such a variable requires `cfpkg clean`
  (or another fingerprint change) to force recompilation. Build-script
  `rustc-env` values are tracked.
- Package archives do not bundle path dependencies yet.
- `cfpkg install` does not support `--workspace` or `-p` selection.

## TODO / future work

Possible next steps, roughly in priority order:

- [ ] **Path-dependency packaging/vendoring (candidate next milestone):**
  `cfpkg package` bundles transitive path dependencies (e.g. under
  `vendor/`), rewrites/validates archived manifests, supports workspace
  packaging, and verifies archives with dependencies. Extend
  `cfpkg install` accordingly.
- [ ] **Track `env!` dependencies in fingerprints:** have cfabric report
  environment variables referenced by `env!` (for example through a
  dep-info file consumed by the Rust provider) so cfpkg can include their
  values in build fingerprints and rebuild automatically on external env
  changes.
- [ ] **Real `option_env!` support:** add an `Option`-compatible compile-time
  environment expression to the Rust frontend (requires string/Option typing
  in `env!`/`option_env!` contexts).
- [ ] **Workspace/archive installation:** `cfpkg install --workspace`,
  `cfpkg install -p <member>`, and installing from extracted source archives.
- [ ] **Test ergonomics:** `cfpkg test <pattern>` filtering, `--list`, and
  `--no-run`.
- [ ] **Registry/index automation:** `cfpkg fetch`, `cfpkg update`,
  `cfpkg publish --local`, registry index metadata/checksum anchoring, network
  git fetching, and authenticated/custom registry namespaces.
- [ ] **Per-crate cfg/config scoping:** avoid leaking feature/build-script cfg
  values across crates in whole-graph single-TU builds where Cargo semantics
  differ.
- [ ] **Standalone library artifacts:** emit reusable Rust crate metadata
  if/when cfabric gains a stable Rust library artifact format.

