The lexer, comment hints, preprocessor, parser and AST in this directory
come from [aholyc](https://github.com/trufae/aholyc/tree/0fc488c3668090bb49a79e6d111c293a348fb8be)
by trufae, released into the public domain. See [COPYING](COPYING).
The prelude and compile-time API also use aholyc's definitions.

CFabric prefixes the shared types and entry points, owns the allocation
and diagnostic hooks, and supplies its own IR lowering. The upstream
driver, build flag processing and code generators are omitted.

[holyc-lang v0.0.17-beta](https://github.com/Jamesbarford/holyc-lang/tree/150c0e4d4059d6433c833c528728f84608ff3d03)
is the compatibility reference for the [extended dialect](../../../docs/holyc.md#holyc-lang-extensions).
The optional `make test-holyc-lang` target reads the reference programs from
a separate checkout.

Keep the [shared prelude](prelude.hc) usable under `-std=holyc`. Place
holyc-lang library additions in [extensions.hc](extensions.hc). The frontend
uses the same `Aholyc.extensions` setting for preprocessing, parsing and
compile-time execution. Extension keywords belong in `hc_extension_word`
and syntax without a distinct keyword uses `hc_require_extension`. Code
generation consumes the resulting typed tree in either mode.
