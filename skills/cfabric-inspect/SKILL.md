---
name: cfabric-inspect
description: Explore a cfabric.toml project with CFDoc and cfpkg, generate API documentation or inspect unsaved C and TypeScript diagnostics using CFabric LSP.
---

Use installed binaries or build them in the CFabric checkout with `make cfdoc cfabric`.
Run the following from the package root with the tools on PATH.

- Map packages, target paths and local dependencies with `cfpkg metadata --format-version 1`.
- Start with `cfdoc query modules`. Narrow the JSON with `cfdoc query functions`,
  `cfdoc query classes` or `cfdoc query methods NAME`. Use `cfdoc --format json`
  for all symbols. Paths are relative to each package manifest. Lines start at one.
- Check `analysis` before drawing conclusions. Only C function definitions marked
  `compiler` come from compiler analysis. Verify `outline` hits in source.
  A `failed` or `source` module can contain declarations absent from the index.
- Generate offline HTML with `cfdoc -o OUTPUT`. It includes source text.
  Add `--deps` only when external local packages are in scope.
- For unsaved text, start `cfabric lsp` using an LSP client. Initialize with
  the package root URI, send `initialized`, then `textDocument/didOpen` with
  full text. Read diagnostics and request `textDocument/documentSymbol` for C.
  Definition and reference queries use zero-based UTF-16 positions and cover
  the analyzed C translation unit. Use `cfabric/project` for refreshed metadata.
