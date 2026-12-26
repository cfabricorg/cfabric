# cfpkg fmt review

**Final verdict for the reviewed changes** ✅ Approved at `776c2641`

All three findings from the initial review are resolved. No further high-confidence findings surfaced during independent verification.

| Finding | Resolution |
| --- | --- |
| Literal preservation | `673d1a7a` and `776c2641` protect raw strings and scan nested interpolation locally. |
| Partial writes on invalid configuration | `23edd8fe` and `b8e77476` resolve language settings and validate presets before formatting. |
| C control-flow layout | `937d8b24` separates line breaks and switch indentation from token rendering. |

The tests and usage examples are in `47909ff8`, `eebeadf9` and `776c2641`. Independent checks covered 293 language/style combinations, all three radare2 fixtures, compilation and second-pass stability of 52 formatted C outputs, and seven additional interpolation cases. The native formatter deliberately preserves the remainder of an input when a slash makes interpolation ambiguous or nesting reaches 32 levels.

## Initial review notes

Reviewed the formatter at `424200be`. Three reproducible issues affected source preservation, project-wide validation and control-flow layout.

**Original verdict** ⚠️ Needs Changes

### 🔴 Preserve literal contents in nested and raw strings

The shared quote scanner treated the start of an inner string as the end of the outer one. TypeScript template interpolation, Swift interpolation and a Rust raw string ending in a backslash all caused the formatter to rewrite a literal containing `a,b=c`.

### 🟠 Validate every language section before writing any file

With `[fmt.ts]` and `style = "compact"`, the formatter rewrote `a.c` before rejecting the setting when it reached `b.ts`. C settings and other language settings were interpreted at different stages.

### 🟡 Distinguish switch bodies and do-while continuations

With indented cases, the labels and their statements shared one indentation level. An independent `while` loop immediately after an `if` block printed on its closing brace as if it were the end of a `do` loop.
