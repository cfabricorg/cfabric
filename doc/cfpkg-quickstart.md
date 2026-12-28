# Package tool (`cfpkg`)

Build CFabric itself with the standalone C99 package tool and a host compiler.

```sh
cc -std=c99 -O2 tools/cfpkg/*.c src/lsp/json.c -o cfpkg
./cfpkg build -j
./cfpkg run -- --version
```

The [native C guide](../docs/cfpkg-native.md) covers generated files, tasks,
cross-compilation and installation. The rebuilt tools are in
`target/host/dev/bin`. Use that directory for CFabric package commands.

```sh
export PATH="$PWD/target/host/dev/bin:$PATH"
./cfpkg new demo && cd demo
../cfpkg new --lang python py_demo
../cfpkg run
../cfpkg test
../cfpkg tree
../cfpkg import cargo --workspace ../some-cargo-workspace
../cfpkg import pyproject --dry-run pyproject.toml
../cfpkg import requirements
../cfpkg import v --print ../some-v-project/v.mod
../cfpkg import cpan --print ../some-perl-project/META.json
```

It supports Cargo-style manifests, path/registry/local-git dependencies
(including online checksum-verified `.crate` downloads and offline cache
extraction, renames, optional dependencies, and features), multi-target
packages, profiles and custom targets, workspaces with `default-members`,
deterministic lockfiles and fingerprint caching, build scripts with rerun
directives, Cargo manifest import, JSON metadata, source packing, binary
installation, and automatic rebuilding with `cfpkg build --watch`.

See [`cfpkg.md`](../docs/cfpkg.md) for the full guide, manifest reference, known
limitations, and the TODO/future-work list (including path-dependency
packaging/vendoring and registry automation). Checked-in examples live in
[`examples/cfpkg-demo`](../examples/cfpkg-demo),
[`examples/cfpkg-python-demo`](../examples/cfpkg-python-demo), and
[`examples/cargo-import-demo`](../examples/cargo-import-demo).
