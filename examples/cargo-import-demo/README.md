# Cargo import demo

A small real Cargo workspace used to test `cfpkg import-cargo --workspace`.
It contains a workspace root with `default-members`, workspace package
version/dependencies, a build-script crate, features, a renamed optional
dependency, and a second binary excluded from the default selection. The source
workspace also builds and tests with Cargo (`cargo test --workspace`).

Only `Cargo.toml` files and sources are checked in. `cfpkg import-cargo`
generates `cfabric.toml` files, so run the conversion in a disposable copy:

```sh
tmp=$(mktemp -d)
cp -R . "$tmp/demo"
cd "$tmp/demo"

/absolute/path/to/cfpkg import-cargo --workspace
/absolute/path/to/cfpkg run
/absolute/path/to/cfpkg run --no-default-features
/absolute/path/to/cfpkg test
/absolute/path/to/cfpkg build --workspace
/absolute/path/to/cfpkg run -p tools
```

The importer warns about fields it intentionally ignores (`workspace.resolver`
and `package.edition`); those warnings are expected.

Expected default output after conversion:

```text
crc32: 3421780262
adjusted: 160525
build-script: yes
build-tag: import-demo
```
