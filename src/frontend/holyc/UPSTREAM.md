The lexer, comment hints, preprocessor, parser and AST in this directory
come from [aholyc](https://github.com/trufae/aholyc/tree/0fc488c3668090bb49a79e6d111c293a348fb8be)
by trufae, released into the public domain. See [COPYING](COPYING).
The prelude and compile-time API also use aholyc's definitions.

CFabric prefixes the shared types and entry points, owns the allocation
and diagnostic hooks, and supplies its own IR lowering. The upstream
driver, build flag processing and code generators are omitted.
