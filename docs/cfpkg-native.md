# Native C builds with cfpkg

Use `toolchain = "cc"` to compile a C project with the system compiler.
The build graph runs directly in cfpkg. The default CFabric provider and the
adapters for Make, CMake, Meson and configure remain available.

## Build CFabric from a checkout

On macOS or Linux, start with a C99 compiler, an archiver, a POSIX shell and
sed. Run these commands at the repository root.

```sh
cc -std=c99 -O2 tools/cfpkg/*.c src/lsp/json.c -o cfpkg
./cfpkg build -j --compile-commands
./cfpkg run -- --version
./cfpkg tasks
./cfpkg task docs
./cfpkg test -j4
```

The [root manifest](../cfabric.toml) and [compiler settings](../tools/cfpkg/compiler.toml)
build `cfabric`, `cfpkg`, `cfdoc`, and static and shared versions of libcfabric.
Binaries go in `target/host/dev/bin` and libraries in `target/host/dev/lib`.
The docs task writes `target/host/dev/docs/index.html`. The test task needs
Python 3 and runs the cfpkg suites. The Makefile still provides the full
compiler test matrix, benchmarks, demos and specialized build variants.

## Choose CFabric frontends

Both `make` and `cfpkg build` build the full compiler by default. The
[features in cfabric.toml](../cfabric.toml) control which frontend source
files and compile-time switches the native builder uses. For example, these
commands build C and TypeScript with checked C and the legacy micro-languages
disabled.

```sh
make FRONTENDS="c ts" CHECKED_C=0 LEGACY_MICRO=0
./cfpkg build -j -nf c,ts
```

Use `-nf` to replace the defaults, or `--no-features` to subtract from them.

```sh
./cfpkg build -nf lua --bin cfabric
./cfpkg build -nf c,checked-c,legacy-micro -j4
./cfpkg build --no-features rust,python
./cfpkg build -nf c,ts --watch -j4
```

The current feature set in `cfabric.toml` is `c`, `ada`, `chapel`, `fab`,
`vala`, `v`, `ts`, `lua`, `ruby`, `tforth`, `lisp`, `swift`, `rust`, `python`,
`holyc`, `cfperl`, `cpp`, `qasm`, `checked-c`, and `legacy-micro`. Ada,
Chapel, Fab, Typed Forth, Lisp, Swift, C++, `checked-c`, and `legacy-micro`
automatically select C. `legacy-micro` includes the hosted micro-runtime
languages. Explicitly disabling a required feature is an error, and with `-nf`
enable `checked-c` and `legacy-micro` individually if desired. Run
`cfpkg features` to inspect the live feature table, descriptions, and
requirements.

## Declare targets

```toml
[package]
name = "demo"
version = "1.0.0"
language = "c"
toolchain = "cc"

[build]
includes = ["include"]
flags = ["-std=c99", "-Wall"]

[lib]
name = "math"
type = ["static", "shared"]
sources = ["src/**/*.c"]
exclude = ["src/main.c"]

[[bin]]
name = "demo"
path = "src/main.c"
links = ["math"]

[file."src/main.c"]
flags = ["-Wextra"]

[profile.release]
flags = ["-O3", "-DNDEBUG"]

[profile.asan]
flags = ["-g", "-fsanitize=address"]
ldflags = ["-fsanitize=address"]
```

- `sources` accepts package-relative paths, shell globs and recursive `**/`.
  Spell generated sources out explicitly because globbing precedes generation.
  With no sources or groups, the target uses `path`, defaulting to
  `src/main.c` or `src/lib.c`. Set `path` to identify the entry point for metadata.
- Share source lists using `[group.core]` with `sources` and `exclude`, then
  add `groups = ["core"]` to each consumer. Identical compile commands share
  objects. Use `[[lib]]` for several libraries. The default type is static.
- `links` names local libraries. Executables prefer a static archive and fall
  back to a shared library in the sibling lib directory. `libs` names system
  libraries, such as `["m"]`. Put linker options in `ldflags`.
- `[package]`, `[build]` and individual targets accept
  `pkg-config = ["zlib >= 1.2"]`. The cc provider queries the external
  `pkg-config` executable, overridable with `PKG_CONFIG`. It passes the
  resulting flags as compiler and linker arguments. CFabric's own provider
  uses its built-in reader instead.
- Native cc builds work within one project. Use local targets and source
  groups for this graph. Workspace selection and package path dependencies
  belong to the CFabric provider.

## Select native features

Use `[features]` to name optional parts of a package. An array lists other
features to enable. A table can also supply build options.

```toml
[features]
default = ["terminal"]
trace = []
full = ["terminal", "trace"]

[features.terminal]
defines = ["USE_CURSES"]
libs = ["ncurses"]

[group.term]
feature = "terminal"
sources = ["src/term.c"]

[bin]
sources = ["src/main.c"]
groups = ["term"]
```

```sh
cfpkg build -f trace
cfpkg run -nf trace
cfpkg test --all-features --no-features terminal
```

Use `-f` for `--features` and `-n` for `--no-default-features`.
You can combine them as `-nf trace` or write `-n -f trace`.

The first command builds both features. The second builds only tracing.
The third skips the terminal source and library even though `full` includes
`terminal`. Both list options accept repeated, comma-separated or quoted
space-separated names. Explicitly enabling and disabling the same name is
an error. Unknown names also fail the build.

Each enabled feature defines a C macro such as `CFPKG_FEATURE_TERMINAL=1`.
Names use ASCII letters, digits, underscores and interior or trailing hyphens.
Macro names use uppercase and replace hyphens with underscores. All
declared names must yield distinct macros.

Feature tables accept `enables` for nested features and `flags`, `includes`,
`defines`, `ldflags`, `libs` and `pkg-config` for all targets and probes.
Options apply once in manifest order after `[build]`. A source group with
`feature` contributes its sources and exclusions only while enabled.

A feature table can use `requires = ["core"]` for dependencies that cannot
be explicitly disabled, and `macro = "WITH_TERMINAL"` to define a switch as
1 when enabled or 0 when disabled. In a source group,
`[group.core.feature-sources]` maps feature names to arrays of source paths
or globs. At least one listed feature must be active. Disabled entries also
exclude matching files from broader globs in the same target.

## Build and inspect

| Command | Effect |
| --- | --- |
| `cfpkg build --watch` | [Rebuild on edits](cfpkg.md#watch-mode), keeping the selected options. |
| `cfpkg build -j8` | Run up to eight jobs. Bare `-j` uses the CPU count. |
| `cfpkg build --bin demo` | Build only demo and its prerequisites. |
| `cfpkg build --lib` | Build the library targets. |
| `cfpkg check` | Compile objects and skip final linking. |
| `cfpkg run --bin demo -- one two` | Build and run with two arguments. |
| `cfpkg build --release` | Select `[profile.release]`. Use `--profile asan` for a custom profile. |
| `cfpkg build --dry-run` | Print pending commands without creating outputs. Package flag discovery still runs. |
| `cfpkg build --explain` | Report missing files, changed inputs or commands, and rebuilt prerequisites. |
| `cfpkg build --compile-commands` | Write the selected compile actions to `compile_commands.json` in the project root. |
| `cfpkg clean` | Remove the selected `target/<target>/<profile>` directory. Generated files elsewhere remain. |

The scheduler checks the selected graph for missing inputs and cycles before
launching jobs. A failed job prevents new launches. Already running jobs finish.
The cache tracks arguments, executable identity and file metadata including
nanosecond modification times. Compiler `-MMD` files track user headers.
Use `clean` after changing implicit compiler inputs such as a system SDK.

## Generate files and run tasks

```toml
[[rule]]
name = "version-header"
inputs = ["VERSION"]
tracks = ["tools/version.sh"]
outputs = ["target/generated/version.h"]
command = "sh tools/version.sh {input} > {output}"

[file."src/main.c"]
generated = ["target/generated/version.h"]

[task.test]
depends = ["build"]
command = "{out}/bin/demo --self-test"

[task.verify]
depends = ["test", "version-header"]
```

Add `target/generated` to `build.includes` if the source includes
`"version.h"`. Set `build.generated` for prerequisites of every object.
Inputs matching another rule's output create edges automatically.
Use `tracks` for extra files that affect a command without appearing in
`{inputs}`. A rule must produce every declared output.

Manifest commands execute under `/bin/sh -ec` from the package root. Build
only trusted projects. The placeholders `{input}`, `{output}`, `{inputs}` and
`{outputs}` expand to shell-quoted paths. `{out}` is the current profile
directory. Tasks without outputs run once per invocation when selected.
Use `cfpkg tasks` to list them, `cfpkg task verify` to run a task and
`cfpkg test` as shorthand for the test task. Dependencies can name tasks,
rules, binaries, `build`, `lib`, `static:math` or `shared:math`.

## Configure the compiler

Place `include = ["settings.toml"]` before the first table to load a
fragment. Paths are relative to the project root. Tables merge recursively
and arrays append in file order. Duplicate scalar keys, nested includes
and package declarations in fragments are rejected.

```toml
[vars]
TRACE = "0"

[build]
defines = ["TRACE=${TRACE}"]

[platform.linux]
libs = ["dl"]
shared-ldflags = ["-Wl,-Bsymbolic"]

[arch.x86_64]
flags = ["-msse2"]

[toolchain.linux-arm64]
cc = "aarch64-linux-gnu-gcc"
ar = "aarch64-linux-gnu-ar"
os = "linux"
arch = "aarch64"

[probe.HAVE_COS]
headers = ["math.h"]
function = "cos"
libs = ["m"]
```

Try `TRACE=1 cfpkg build --target linux-arm64` with that toolchain installed.
Environment values override declared string defaults and are available to
shell recipes. Rebuild generated outputs explicitly if a recipe relies on
environment values outside its declared inputs. Use `CC`, `AR`, `CPPFLAGS`,
`CFLAGS` and `LDFLAGS` for command-line overrides. Compile settings accumulate
from build, platform, architecture, toolchain, profile and target, with file
flags last. Supply matching link flags when the compiler driver needs them.

Probes compile and link a temporary program without executing it. Each
probe defines its name as 1 on success or 0 on failure. Omit `function`
to check headers or libraries alone. Dry runs skip probes.

## Version shared libraries

Set the ABI major in a library target. Keep it stable for compatible
updates and bump it when existing clients need to relink.

```toml
[lib]
name = "example"
path = "src/lib.c"
type = ["shared", "static"]
version = "3.2.1"
soversion = 2
```

On Linux the real file is `libexample.so.3.2.1`. Its SONAME is
`libexample.so.2`, so binaries linked through `libexample.so` keep loading
compatible releases. On macOS the real file is `libexample.3.2.1.dylib`,
with install name `@rpath/libexample.2.dylib`, current version 3.2.1 and
compatibility version 2. Both the build and install trees use relative
symlinks from the unversioned name to the ABI name to the real file.

With only `soversion`, the file version comes from the numeric part of
`package.version`. With only `version`, its major component sets the ABI.
Omit both keys to keep an unversioned shared library. Static archives retain
their ordinary `.a` names. Uninstall verifies link targets as well as file
contents before removing anything.

## Install and uninstall

```toml
[install]
prefix = "/usr/local"
bins = ["demo"]
libs = ["math"]
headers = ["include/*.h"]
pkg-config = true
description = "Demo math library"
```

```sh
cfpkg install --release --prefix /usr --destdir stage
cfpkg uninstall --prefix /usr --destdir stage
```

The command-line settings override `PREFIX` and `DESTDIR`. Without explicit
lists, all declared binaries and library formats are installed. Headers use
their basename in `include/`. The optional `lib/pkgconfig/<package>.pc`
contains the final prefix without the staging root. Uninstall checks the
receipt in `share/cfpkg/` and refuses to remove modified files.
