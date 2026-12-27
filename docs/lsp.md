# CFabric language server (experimental)

Build with `make` and start the stdio server with:

```sh
cfabric lsp
```

Use `./cfabric lsp` from the build directory, or install with `make install`.
The server reads
LSP JSON-RPC messages from stdin and writes framed responses to stdout.
It does not accept a network connection.

## Example project

Create a directory with `main.c`:

```c
static int square(int x) {
    return x * x;
}

int main(void) {
    return square(3) - 9;
}
```

and `cfpkg.toml`:

```toml
[package]
name = "lsp-demo"
version = "0.1.0"
language = "c"
kind = "bin"
toolchain = "cfabric"

[[bin]]
name = "lsp-demo"
path = "main.c"
```

Open the directory as the editor workspace. Change `return x * x;` to
`return missing;` without saving: the diagnostic comes from CFabric's
C frontend. Fix it and the diagnostic disappears. The editor's document
symbol list contains `square` and `main`.

The server finds the installed `cfpkg` beside `cfabric` or on PATH.
It reads `cfpkg metadata --format-version 1` from the workspace root,
so target entry points use the manifest's language rather than guessing
from their filenames. The metadata includes the package graph, local path
dependencies and targets. Clients can request refreshed metadata with
`cfabric/project` (no parameters; returns the metadata object or null).
Saving an open `cfpkg.toml` or `cfabric.toml` also refreshes this metadata. For loose files
without a manifest, the editor's language ID selects the frontend.

The server never calls `cfpkg build`, `run` or `check`, a build script,
or a package's configured external toolchain. Analysis enables the compiler's
`--safe` read/tool/loading policy in its child process, allowing includes
under the workspace and document directory. It does not emit or execute code.

## C header search paths and buffer limits

The server uses the nearest enclosing package in the project metadata.
For `toolchain = "cc"`, it searches the directories listed in
`[build].includes` in `cfpkg.toml` before any profile include paths.
It then reads `-I` and `--grow-buffers` from `[profile.dev]` and
`[profile.lsp]`, in that order. This also applies to files outside the
package's build targets.

```toml
[build]
includes = ["include"]

[profile.dev]
flags = ["-Isrc/ir"]

[profile.lsp]
flags = ["--grow-buffers"]
```

Use `--grow-buffers` when large headers or macro expansions exceed the
preprocessor's static capacity. Putting it in `[profile.lsp]` enables heap
growth for C analysis in the LSP and CFDoc without passing the flag to
`cc` in a normal build. If `[profile.dev]` already includes the flag,
no extra profile is needed. Other packages keep their own buffer settings.

Paths are relative to the package directory. Both `-Idir` and separate
`"-I", "dir"` arguments work. For Make projects, list the include paths
in the profile flags. The server does not read Makefile variables.

## Vim

Install [vim-lsp](https://github.com/prabirshrestha/vim-lsp) and put this
in your `vimrc`. Make sure `cfabric` and `cfpkg` are on PATH.

```vim
if executable('cfabric')
  augroup cfabric_lsp
    autocmd!
    autocmd User lsp_setup call lsp#register_server({
          \ 'name': 'cfabric',
          \ 'cmd': {server_info->['cfabric', 'lsp']},
          \ 'allowlist': ['c', 'typescript'],
          \ 'root_uri': {server_info->lsp#utils#path_to_uri(getcwd())},
          \ })
  augroup END
endif
```

Use `:LspDocumentSymbol` for the outline and `:LspDocumentDiagnostics`
for diagnostics. Start Vim in the directory containing `cfpkg.toml`.

## Neovim 0.11+

No language-server plugin is needed. Add to `init.lua`:

```lua
vim.lsp.config('cfabric', {
  cmd = { 'cfabric', 'lsp' },
  filetypes = { 'c', 'typescript' },
  root_markers = { 'cfpkg.toml', 'cfabric.toml', '.git' },
})
vim.lsp.enable('cfabric')
```

Run `:lua vim.lsp.buf.document_symbol()` and `:lua vim.diagnostic.open_float()`.
Use only one competing language server for those file types if you want to
avoid duplicate diagnostics.

## Visual Studio Code

VS Code needs a small language client extension to launch a custom server.
The following minimal example uses the standard `vscode-languageclient`
package; it is not required by CFabric itself. In a separate directory,
create `package.json`:

```json
{
  "name": "cfabric-lsp-local",
  "displayName": "CFabric LSP (local)",
  "version": "0.0.1",
  "publisher": "local",
  "engines": { "vscode": "^1.82.0" },
  "activationEvents": ["onLanguage:c", "onLanguage:typescript"],
  "main": "./extension.js",
  "dependencies": { "vscode-languageclient": "^9.0.1" }
}
```

and `extension.js`:

```js
const { LanguageClient, TransportKind } = require('vscode-languageclient/node');
let client;

exports.activate = function () {
  client = new LanguageClient('cfabric', 'CFabric', {
    command: 'cfabric',
    args: ['lsp'],
    transport: TransportKind.stdio
  }, {
    documentSelector: [
      { scheme: 'file', language: 'c' },
      { scheme: 'file', language: 'typescript' }
    ]
  });
  return client.start();
};

exports.deactivate = function () {
  return client?.stop();
};
```

From that extension directory, run `npm install` and
`code --extensionDevelopmentPath="$PWD" /path/to/lsp-demo`.
The Problems and Outline panels display diagnostics and C functions. Configure
the launch command with an absolute path if GUI-launched VS Code does not
inherit your shell's PATH.

## Scope of this first implementation

- C uses the normal lexer, preprocessor and semantic/IR synthesis, but
  stops before machine-code emission, linking or running initializers.
  TypeScript uses its existing syntax-only parser (no import resolution or
  semantic type checking).
- Full-document synchronization uses the text sent by the editor. Analysis
  is synchronous, in a fresh bounded-duration worker, so compiler errors
  cannot terminate the server. No symbol tables or analysis state are
  allocated by normal compilation.
- C function outline uses the frontend's actual defined functions. Where
  the preprocessor preserves the source bytes, the identifier range is exact
  (UTF-16); otherwise the fallback is the opening brace line. Diagnostics currently report
  the first compiler error at line granularity; C header error locations
  have the same limitations as the CLI.
- The server uses the package graph for discovery. Apart from `-I` and
  `--grow-buffers`, it ignores profile and target flags. Build-script
  output, unsaved included files and cross-TU analysis are not yet integrated.
- Go to definition and find references work for resolved C function bodies,
  direct calls and function addresses in the analyzed translation unit,
  including definitions in included headers. Use `:LspDefinition` /
  `:LspReferences` or the standard Neovim/VS Code LSP actions. The index
  records compiler core IDs, not matching names in unrelated files. It
  omits changed macro expansions and joined source lines rather than
  guessing positions; diagnostics or an index limit invalidate the index.
- References are not workspace-wide: prototypes, locals, cross-TU and
  cross-language linkage are not indexed. Semantic rename, hover,
  signature help, completion, other frontends, incremental analysis,
  multi-root workspaces and precise diagnostic columns are not advertised.
- POSIX hosts (Linux and macOS); no new runtime dependency.

Run `make test-lsp` for the protocol and compiler integration test.

## AI agents and MCP adapters

For saved files an agent can start with [CFDoc queries](cfdoc.md) and
the [cfabric-inspect skill](../skills/cfabric-inspect/SKILL.md). An MCP
adapter can expose a module list and a symbol lookup by invoking `cfdoc`
with an argument array and parsing stdout as JSON. Use a fixed workspace
and pass a class name as a single argument to `query methods`.

For live buffers the adapter acts as an LSP client. The server speaks LSP
over stdio. An MCP host needs an adapter to translate its tool calls.

1. Spawn `cfabric lsp` in the workspace. Frame each UTF-8 JSON-RPC message
   with `Content-Length: N\r\n\r\n`, where N counts payload bytes.
2. Send `initialize` with `rootUri` set to the absolute workspace file URI.
   Wait for capabilities and notify `initialized`. Request `cfabric/project`
   with empty parameters for the refreshed package graph.
3. Notify `textDocument/didOpen` with URI, languageId, version and full text
   inside `textDocument`. Send full replacements on `didChange`. Route
   `publishDiagnostics` notifications separately from replies matched by ID.
4. For an open C file, request `textDocument/documentSymbol` with
   `{"textDocument":{"uri":"file:///workspace/main.c"}}` using its actual URI.
   For `definition` or `references`, add a zero-based UTF-16 position and
   supply `context.includeDeclaration` for references. Report the translation
   unit scope to callers. CFDoc line numbers start at one.
5. Notify `textDocument/didClose`, request `shutdown`, wait for the reply,
   then notify `exit`.

[The integration test](../tests/integration/test_lsp.py) is an executable
example of message framing, overlays, diagnostics and C reference requests.
