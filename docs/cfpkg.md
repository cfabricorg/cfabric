# cfpkg — cfabric package and build tool

`cfpkg` is a zero-dependency C99 build tool for cfabric packages. It provides a
Cargo-style manifest, path/registry/local-git dependencies (including online
sparse-index lookup, checksum-verified `.crate` downloads, and offline cache
extraction), workspaces, lockfiles, deterministic fingerprint caching, build
scripts, targets/profiles, a Cargo manifest importer, dependency inspection,
source archives, and binary installation.

Build it standalone:

```sh
make cfpkg
./cfpkg --version
```

`cfpkg` looks for `cfabric` via `--cfabric <path>`, `$CFABRIC`, a sibling of the
`cfpkg` executable, or `PATH`.

## Checked-in examples

Two real workspaces live under `examples/`:

- `examples/cfpkg-demo/` — a multi-crate checksum/codec workspace (CRC32,
  Adler32, FNV-1a, Base64, LZ77) using fixed byte buffers because the cfabric
  Rust frontend has no `std`/alloc or runtime I/O yet. It exercises
  `default-members`, custom `[lib]` names, renamed optional dependencies,
  feature propagation, build scripts/caching, tests, `tree`, and `metadata`.
  See [`examples/cfpkg-demo/README.md`](../examples/cfpkg-demo/README.md).
- `examples/cargo-import-demo/` — a Cargo workspace with `default-members`,
  workspace inheritance, build scripts, optional/renamed dependencies, and
  features, intended for `cfpkg import-cargo --workspace`. Only Cargo files are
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

`cfpkg new` creates `cfabric.toml` and `src/main.rs`. Options:

- `--lib` — create a library package with `src/lib.rs`
- `--bin` — create a binary package (default)
- `--name <name>` — override the package name derived from the directory
- `--workspace` — create a virtual workspace with `members = ["crates/*"]`

`cfpkg init [path]` accepts the same `--lib`, `--bin`, `--name`, and
`--workspace` options in an existing or new directory. Existing source files
are preserved.

### Package manifest (`cfabric.toml`)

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

## Commands

| Command | Purpose |
| :--- | :--- |
| `cfpkg new [options] <path>` | Create a binary/library package or workspace |
| `cfpkg init [options] [path]` | Initialize a package/workspace in an existing directory |
| `cfpkg build [options]` | Build package binaries (library-only members are checked) |
| `cfpkg run [options] [-- args...]` | Build and run a binary |
| `cfpkg check [options]` | Type-check targets without emitting artifacts |
| `cfpkg test [options]` | Run `#[test]` functions across targets |
| `cfpkg clean` | Remove the workspace/package `target/` directory |
| `cfpkg tree [options]` | Print the resolved dependency tree |
| `cfpkg metadata [options]` | Print Cargo-style JSON metadata |
| `cfpkg add <dep> --path <dir>` | Add/update a path dependency |
| `cfpkg remove <dep>` | Remove a dependency |
| `cfpkg package [options]` | Create a deterministic `.tar` source archive |
| `cfpkg install [options]` | Build and install package binaries |
| `cfpkg import-cargo [options]` | Convert Cargo manifests to `cfabric.toml` |
| `cfpkg help <command>` | Show command help |

Common build options:

- `--profile <name>` / `--release`
- `--target <name>` (default `host`)
- `--bin <name>` — select one binary target
- `--lib` — select the library target
- `-p, --package <name>` — select a workspace member
- `--workspace` — select all workspace members
- `--features <list>` / `--no-default-features` / `--all-features`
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
     `Cargo.toml`/`cfabric.toml` package metadata)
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
- External registry/git packages may have `cfabric.toml` or Cargo-only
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
- `cfpkg build` builds binary members and checks library-only members.
- `cfpkg run` requires a single binary or an explicit `-p`/`--bin`.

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
- active dependency features and build-script cfg output

On a cache hit `cfpkg` prints `Fresh <package> v<version> (<profile>)` and does
not rerun compilation or build scripts. Package tree checksums include all
files except root `target/`, root `cfpkg.lock`, and `.git`.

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
- `cfpkg add <name> --path <dir> [--dev] [--optional] [--no-default-features]
  [--features a,b] [--package <real>]`
  - preserves unrelated manifest lines and comments
  - validates the dependency package name and resulting manifest
- `cfpkg remove <name> [--dev]`
  - refuses to remove a dependency still referenced by a feature

## Packaging and installation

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

## Cargo import (`import-cargo`)

```sh
cfpkg import-cargo [--workspace] [--dry-run|--print] [--force]
                   [--best-effort] [Cargo.toml]
```

Converts Cargo manifests (including workspace roots/members) to
`cfabric.toml` without modifying Cargo files or sources.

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
- Library targets have no standalone artifact; they are type-checked/tested and
  consumed by dependent binaries.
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
- [ ] **Standalone library artifacts:** emit consumer-ready library outputs
  if/when cfabric gains a stable Rust library artifact format.

