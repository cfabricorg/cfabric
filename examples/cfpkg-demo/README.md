# cfpkg workspace demo

A small but real Rust workspace built without `std` or external crates. It
computes CRC32, Adler32, FNV-1a, Base64, and LZ77 match sums over fixed byte
buffers, and exercises the cfpkg workspace/build workflow.

## Layout

- `crates/checksum` (`[lib] name = "sums"`) — real checksum implementations
  gated by features, plus a `build.rs` that emits cfg/env/warning and rerun
  directives.
- `crates/codec` — Base64 encoding and an optional LZ77 matcher.
- `crates/app` — default binary; depends on `checksum` through an optional
  renamed dependency (`digest`), wires features, and uses `testkit` as a
  dev-dependency.
- `crates/tools` — second binary that depends on `checksum` without renaming
  and imports it through the custom library name `sums`.
- `crates/testkit` — test-only helper library.

Because the cfabric Rust frontend does not provide `std`/alloc or runtime I/O,
the binaries operate on embedded byte buffers and print results; they do not
read files or command-line arguments.

## Manual smoke sequence

Run from this directory using a fresh build tree:

```sh
../../cfpkg build                    # builds default member app, runs build.rs
../../cfpkg run                      # cached run: Fresh, no warning replay
../../cfpkg run --no-default-features
../../cfpkg run --features extended  # CRC32 + Adler32 + FNV-1a
../../cfpkg run --features compress  # Base64 + LZ77
../../cfpkg run -p tools             # unrenamed dep via crate name sums
../../cfpkg test                     # dev-dependency testkit is used
../../cfpkg test --workspace --all-features
../../cfpkg build --workspace        # builds tools, checks library members
../../cfpkg tree --workspace
../../cfpkg metadata | python3 -m json.tool
../../cfpkg clean
```

`CFPKG_DEMO_REBUILD` is watched by the checksum build script:

```sh
CFPKG_DEMO_REBUILD=one ../../cfpkg run   # build script reruns, warning appears
CFPKG_DEMO_REBUILD=one ../../cfpkg run   # script warning not replayed
```

`cfpkg add` and `cfpkg remove` edit package manifests, so try them on a
disposable copy of the member package:

```sh
repo=$PWD
tmp=$(mktemp -d)
cp -R . "$tmp/demo"
cd "$tmp/demo/crates/app"
"$repo/../../cfpkg" add encoding --path ../codec --package codec --optional
"$repo/../../cfpkg" remove encoding
```

Expected default output:

```text
payload-len: 9
crc32: 3421780262
build-tag: cfpkg-demo
build-script: yes
base64-len: 12
base64-prefix: 77 84 73 122
```
