# CFDoc

## Generate a compressed single file

From the CFabric checkout, run the following commands with your project path.

```sh
make cfdoc
python3 tools/cfdoc_pack.py --single-file build/standalone /path/to/project
```

Open `build/standalone/index.html` directly or copy it to another machine.
The packer uses Python 3's standard library and the normal CFDoc project scan.
The browser needs JavaScript and gzip support through `DecompressionStream`.

The file embeds a search index and compressed groups of modules. Signatures
and comments that match source text refer to it by offset. Reformatted text
is stored separately. Opening a module decompresses its group on demand.
**Refs** can load the remaining groups to search across files.

## Browse CFabric itself

Run `make docs` in a Git checkout and open `build/cfdoc/index.html`. Keep the
`part-*.js` files next to it. The page uses JavaScript and the browser's gzip
decoder to open one group of modules at a time, including over `file://`.
Search matches file paths and symbol names. The initial view shows the public
API in `include/cfabric.h`.

The layout uses the full viewport. Choose **Full width** to expand navigation
across the page. Select a link or press Escape to return to the split view.

The sidebar groups files by package and source directory under **Packages**
and **Modules**. **Files** lists individual paths. Expand a symbol category
to jump to a declaration. Each result shows its source path to distinguish
repeated names. **On this page** lists the current file in source order.
Use the line number beside a declaration to open the corresponding source.
The directory groups are a browsing aid. The CLI's `query modules` still
returns one row per indexed file.

The target uses Git and Python 3's standard library. It selects tracked sources
in `src`, `include`, `tools`, `examples`, `bench`, `benchmarks` and `tests`,
including nested examples. Generated build products, third-party trees and
untracked local experiments stay out. The index represents the working copy.

- `--files0` reads NUL-separated paths from standard input, relative to a
  single root package. Use it with `git ls-files -z` instead of `--deps`.
- `--outline` uses text extraction for C throughout the tree. It recognizes
  ordinary unindented function definitions and header prototypes, including
  split parameter lists. It can miss macros and complex declarators and can
  include inactive conditional branches. C fragments in `.inc` always use
  this mode. These results are marked `outline`.

### Navigating source

Expand **Source code** or follow a line number. Click or tap an underlined
identifier to preview its declaration, browse documentation, jump to the
definition line, open the file, or expand **Refs**. Press Escape to
return to the listing. Indexed imports and includes link to files. When
several declarations match a name, choose one by owner and path.

### Browsing fields and methods

Select a struct, union, enum, class or interface to see its declaration and indexed
members together. The sidebar lists fields, constructors, properties and methods.
Search for a qualified name such as `CfGpuCall.args` to jump straight to a field. Choose a group or filter by signature and comment.
The `#` link points to a member, the line number opens highlighted source,
and the file breadcrumb returns to the full file. Underlined types link to
a unique name in the same file first, then in the index. This is a navigation aid without import resolution.

CFDoc lists enum members under **Fields** in declaration order. Use
`cfdoc query members ComparisonKind` to list them from the command line.
Signatures show explicit initializers as written. CFDoc does not calculate
implicit values.

C struct and union fields retain the declaration, including array sizes,
bit widths and function pointer parameters. Comments beside a field appear
under its signature. An opaque declaration has no body to index.

Choose **Body** beside **Refs** on a function or method to read its
implementation inline. The viewer uses braces or Python indentation to
find the body. For prototypes or complex syntax, use the source link to
inspect the original file.

Open **Refs** on a type, function or individual member to see matching
lines across indexed files, including function bodies. Function results include
calls and uses as callbacks. Field and property results look for member access
such as `point.x`, `point->x` and `Point::x`, including C initializers like
`.x = 1`. Click a path
to open the source at that line. This offline search matches identifiers by
name, so unrelated names can appear and aliases can be missed. It skips the
declaration line and common comment and string forms. In a packed site,
searching loads the remaining parts on demand.

Vala and VAPI outlines include fields, properties, constructors and methods.
TypeScript constructor parameter properties appear alongside ordinary properties.
TypeScript and JavaScript outlines include ordinary fields and multiline
parameter lists up to 16 KiB. Complex expressions and computed names may
still require reading the source.

## Document another package

Build with `make cfdoc` on macOS or Linux. This also builds `cfpkg`.
With a current `cfpkg`, use `cfpkg build --bin cfdoc` in the CFabric checkout.
`make install` installs both tools. If `cfpkg` is already on PATH, use
`make install-cfdoc PREFIX="$HOME/.local"` to install only the documentation tool.
The two programs can live side by side or on PATH. Run this demo from the checkout.

```sh
project=examples/cfpkg_polyglot_demo/app
./cfdoc --deps -o build/cfdoc-demo "$project"
./cfdoc --deps --format markdown -o build/cfdoc-demo "$project"
./cfdoc --deps --format info -o build/cfdoc-demo "$project"
info -f ./build/cfdoc-demo/index.info
```

Open `build/cfdoc-demo/index.html` directly. Search for `quote`, expand a source
listing or follow a line number. The page works offline. JavaScript enables
filtering and opening a folded source listing at a specific line. The default
theme follows the system color scheme. To customize it, put CSS such as
`:root { --accent: #9060cb; }` in a file and pass `--css theme.css`.
CFDoc copies it to `custom.css` beside the page.

Short flags can be combined. For example, `cfdoc -rdO` scans recursively
with dependencies and C outlines. Use `-0` for `--files0`, `-c` for `--css`,
`-f` for `--format`, `-o` for `--output` and `-q` for `query`.
Run `cfdoc -h` for all options.

With no arguments CFDoc reads the current project and writes `doc/index.html`.
The output directory is relative to the shell's working directory. Its parent
must exist. HTML includes complete sources, including private declarations
and comments. Review it before publishing.

## Shell and terminal

```sh
./cfdoc --deps query modules "$project"
./cfdoc query classes "$project"
./cfdoc --outline query structs .
./cfdoc --outline query fields CfGpuCall .
./cfdoc --outline query members Marker .
./cfdoc --outline query enums .
./cfdoc --outline query unions .
./cfdoc query methods Spec "$project"
./cfdoc --deps query functions "$project"
./cfdoc --deps --format json "$project" > build/cfdoc-demo/symbols.json
python3 tools/cfdoc_view.py --deps "$project"
```

The optional Python curses viewer uses the JSON output. Press / to filter by
package, symbol or kind, Enter to apply, Esc to clear, arrows to move and q to quit.
Queries print JSON arrays. Each entry identifies a package, version, relative
file path, language and analysis mode. Symbol rows add a kind, name, owner,
one-based line, signature and preceding comment. Classes include interfaces.
Markdown and GNU Info summarize the API. HTML also shows the source.

## Scope

CFDoc and the LSP share metadata discovery, target language selection,
[C include paths and buffer settings](lsp.md#c-header-search-paths-and-buffer-limits)
and the isolated analysis worker. CFDoc reads saved files
once per invocation. Neither tool runs package build scripts for discovery.

By default CFDoc indexes files at each workspace package root, the `src/` and
`include/` trees, and explicit target files. Use `--recursive` for other
directories such as tests and examples. Use `--deps` to include dependency
packages, even those inside the checkout. Combine both flags for a full scan.
Nested manifests are handled separately. Discovery
skips symlinks, hidden entries, build, target, vendor, third_party and node_modules
directories. Explicit targets may use other extensions. Use UTF-8 text files
up to 8 MiB each. C struct, union and enum names come from a text outline, including
ordinary typedefs. Macro-generated names and complex declarators can be missed.

- **compiler** covers C function definitions when the C frontend is enabled.
  Signatures and comments are extracted from nearby text. Macros and split
  declarations may fall back to the body line.
- **outline** marks C text outlines and simple line-based declarations in Python, TypeScript,
  JavaScript, Vala, Rust and V. Nested scopes, strings, multi-line declarations and
  multiple methods on one line can give incomplete or incorrect results.
- **source** covers files without indexed declarations, including other languages.
- **failed** keeps the C source visible when isolated analysis fails.

Run `make test-cfdoc test-lsp` to check both consumers.

## Perl documentation

Run `cfdoc -f markdown .` to extract POD from Perl scripts and modules.
HTML lists headings under **Sections**. In `cfdoc -f json .`, each section
has kind `section`, the heading as its name and the body in `comment`.
The outline recognizes `=head1` through `=head4`, list items, verbatim
lines and common inline formatting. It skips format-specific blocks such
as `=begin cfabric`. Named `sub` declarations appear in `query functions`
with the contiguous block of `#` comments immediately above each one.

The default scan follows static `use` and `require` imports transitively.
It looks for named modules under the package's `lib/`, the package root
and the importing file's directory. Quoted relative `.pm` paths resolve
beside the importer. This line-based scan does not run Perl, evaluate
dynamic paths or search system libraries. Use `--recursive` for other
source directories or `--files0` for an explicit list.

### Manual pages

Run `cfdoc -f man -o doc .` to write roff manuals for the Perl files
that contain POD. Scripts use section 1 and the manifest target name
when available. Modules use section 3 and their path under `lib/`,
so `lib/Demo/One.pm` produces `doc/Demo::One.3`. CFDoc prints each output
path and reports an error if no file contains POD. Preview a page with
`man ./doc/cfgrep.1` or `mandoc doc/cfgrep.1` for a target named `cfgrep`.

HTML and man output preserve option lists, inline emphasis and verbatim
examples. In the HTML navigation tree, files inside a folder show their
basename. The tooltip and the Files list retain the full relative path.
