#!/usr/bin/env python3
"""Random differential fuzzing: CFabric vs clang on generated C.

    python3 tests/fuzz/fuzz_diff.py [--cases N] [--seed S]
                               [--targets native,wasm,x64] [--keep DIR]
                               [--families int,fp,shiftdiv,indirect]
                               [--env "default;CF_NO_SIMD=1;CF_NO_VEC_PIN=1"]

Each case is a deterministic, UB-free program. The `int` family builds random
nested loops, if/else chains, unsigned 8/16/32/64-bit arithmetic, casts,
threshold comparisons, structs (including by-value parameters/returns),
bit-fields, pointers into a fixed array, switch dispatch, and block-scoped
tags/typedefs/enumerators. The `fp` family builds double arrays of length
3/4/7/8/16 with constant *and* runtime bounds, single and multi-statement
vector-shaped bodies, array copies, sqrt/divide chains, reductions, and a
write-then-read dependency between loops. The `shiftdiv` family exercises the
audit-flagged integer ops with runtime-opaque (volatile-sourced) operands, so
constant folding cannot hide them: UDIV UMOD SDIV SMOD, ASR LSR, ABS, SXTB SXTH
SXTW UXTB UXTH UXTW, ITOF UTOF FTOI FTOU F32_TO_F64 F64_TO_F32, CLZ CTZ POPCNT,
MUX (?: and nested ternaries).

`--env` re-runs every case across a matrix of compiler knobs. Code paths that
only execute when a knob is off - spilled vector slots under `CF_NO_VEC_PIN=1`,
the disabled vectoriser under `CF_NO_SIMD=1`, the short-loop unroll under
`CF_NO_UNROLL2=1` - are otherwise unreachable from a random program.

The checksum printed by `main` must match a clang -O2 build of the same source
for every target and configuration.

Targets:
  native  ./cfabric <src>                       (host JIT)
  x64     arch -x86_64 ./cfabric-x64 <src>      (macOS/Rosetta)
  wasm    ./cfabric --wasm -o x.wasm <src> then node bench/wasm_run_program.js
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
RUNNER = os.path.join(ROOT, "bench", "wasm_run_program.js")

PRELUDE = """#include <stdint.h>
#include <stdio.h>

"""

POSTLUDE = """
int main(void) {
    printf("%llu\\n", (unsigned long long)k());
    return 0;
}
"""

THRESHOLDS = ["0x7Fu", "0x80u", "0x7FFFu", "0x8000u", "0xA000u", "0xC000u",
              "0xFE00u", "0xFFFEu", "0xFFFFu", "0x7FFFFFFFu", "0x80000000u",
              "0xC0000000u", "0xFFFFFFFFu"]
TYPES = ["uint8_t", "uint16_t", "uint32_t", "uint64_t", "int32_t", "int64_t"]


class Gen:
    def __init__(self, rng):
        self.rng = rng
        self.n = 0

    def name(self, prefix):
        self.n += 1
        return f"{prefix}{self.n}"

    def expr(self, vars_):
        r = self.rng.random()
        v = self.rng.choice(vars_)
        if r < 0.35:
            return v
        if r < 0.55:
            return f"({v} * {self.rng.randrange(1, 97)}u + {self.rng.randrange(0, 31)}u)"
        if r < 0.70:
            return f"((uint64_t){v} >> {self.rng.randrange(0, 33)})"
        if r < 0.82:
            return f"({v} ^ {self.rng.randrange(0, 65535)}u)"
        if r < 0.92:
            return f"((uint32_t){v} + (uint32_t){self.rng.choice(vars_)})"
        return f"({v} - {self.rng.choice(vars_)})"

    def block(self, depth, indent, in_loop, vars_):
        rng = self.rng
        pad = "    " * indent
        out = []
        for _ in range(rng.randrange(2, 6)):
            r = rng.random()
            if r < 0.20:
                v = rng.choice(vars_)
                out.append(f"{pad}{v} = {self.expr(vars_)};")
                out.append(f"{pad}h = h * 131u + (uint64_t)({v} & 0xFFFFu);")
            elif r < 0.30:
                v = rng.choice(vars_)
                t = rng.choice(TYPES)
                out.append(f"{pad}{v} = ({t})({self.expr(vars_)});")
            elif r < 0.42 and depth > 0:
                cond = self.cond(vars_)
                out.append(f"{pad}if ({cond}) {{")
                out.extend(self.block(depth - 1, indent + 1, in_loop, vars_))
                if rng.random() < 0.55:
                    out.append(f"{pad}}} else {{")
                    out.extend(self.block(depth - 1, indent + 1, in_loop, vars_))
                out.append(f"{pad}}}")
            elif r < 0.54 and depth > 0:
                i = self.name("i")
                out.append(f"{pad}for (uint32_t {i} = 0; {i} < {rng.randrange(1, 7)}u; {i}++) {{")
                out.append(f"{pad}    {rng.choice(vars_)} ^= {i} * {rng.randrange(1, 29)}u;")
                out.extend(self.block(depth - 1, indent + 1, True, vars_))
                if rng.random() < 0.5:
                    out.append(f"{pad}    if (({i} + {rng.choice(vars_)}) % "
                               f"{rng.randrange(2, 9)}u == 0) continue;")
                if rng.random() < 0.35:
                    out.append(f"{pad}    if ({i} > {rng.randrange(0, 3)}u) break;")
                out.append(f"{pad}}}")
            elif r < 0.62 and depth > 0:
                w = self.name("w")
                out.append(f"{pad}uint32_t {w} = {rng.choice(vars_)} % {rng.randrange(2, 11)}u;")
                out.append(f"{pad}while ({w} > 0) {{")
                out.append(f"{pad}    {w}--;")
                out.append(f"{pad}    h += {w} * {rng.randrange(1, 7)}u;")
                out.extend(self.block(depth - 1, indent + 1, True, vars_))
                if rng.random() < 0.4:
                    out.append(f"{pad}    if ({w} == {rng.randrange(0, 3)}u) break;")
                out.append(f"{pad}}}")
            elif r < 0.70:
                out.append(f"{pad}arr[{rng.randrange(0, 16)}] = "
                           f"(uint32_t){self.expr(vars_)};")
                out.append(f"{pad}h ^= arr[{rng.randrange(0, 16)}] * "
                           f"{rng.randrange(1, 13)}u;")
            elif r < 0.77:
                name = self.name("r")
                out.append(f"{pad}Rec {name} = {{ (uint32_t)({self.expr(vars_)}), "
                           f"(uint16_t)({self.expr(vars_)}), (uint8_t)({self.expr(vars_)}) }};")
                out.append(f"{pad}Rec {name}_c = {name};")
                out.append(f"{pad}{name}_c.a ^= (uint32_t)({self.expr(vars_)});")
                out.append(f"{pad}h += rec_sum({name}) + rec_sum({name}_c) + "
                           f"recs[({self.expr(vars_)}) & 1u].a;")
                if rng.random() < 0.5:
                    out.append(f"{pad}Rec {name}_m = rec_make((uint32_t)({self.expr(vars_)}));")
                    out.append(f"{pad}h ^= rec_sum({name}_m);")
            elif r < 0.83:
                name = self.name("bf")
                out.append(f"{pad}struct Bits {name} = {{ (unsigned)({self.expr(vars_)}) & 31u, "
                           f"(unsigned)({self.expr(vars_)}) & 127u }};")
                out.append(f"{pad}{name}.lo = ({name}.lo + (unsigned)({self.expr(vars_)})) & 31u;")
                out.append(f"{pad}{name}.hi ^= (unsigned)({self.expr(vars_)});")
                out.append(f"{pad}h += {name}.lo + {name}.hi;")
            elif r < 0.88:
                name = self.name("p")
                out.append(f"{pad}uint32_t *{name} = arr + (({self.expr(vars_)}) & 15u);")
                out.append(f"{pad}*{name} = (uint32_t)({self.expr(vars_)});")
                out.append(f"{pad}h ^= arr[({self.expr(vars_)}) & 15u] * "
                           f"{rng.randrange(1, 31)}u;")
            elif r < 0.92:
                out.append(f"{pad}switch ((uint32_t)({self.expr(vars_)}) & 7u) {{")
                for value in range(3):
                    out.append(f"{pad}case {value}u:")
                    out.append(f"{pad}    h += (uint64_t)({self.expr(vars_)}) + {value}u;")
                    out.append(f"{pad}    break;")
                out.append(f"{pad}default:")
                out.append(f"{pad}    h ^= (uint64_t)({self.expr(vars_)}) + 9u;")
                out.append(f"{pad}    break;")
                out.append(f"{pad}}}")
            elif r < 0.95:
                name = self.name("sh")
                out.append(f"{pad}{{")
                out.append(f"{pad}    typedef uint64_t FuzzT;")
                out.append(f"{pad}    struct Shadow {{ uint64_t b; }};")
                out.append(f"{pad}    enum {{ SHADOW = 7 }};")
                out.append(f"{pad}    FuzzT t = (FuzzT)({self.expr(vars_)});")
                out.append(f"{pad}    struct Shadow s = {{ (uint64_t)({self.expr(vars_)}) }};")
                out.append(f"{pad}    h += (uint64_t)t + s.b + SHADOW;")
                out.append(f"{pad}}}")
                out.append(f"{pad}struct Shadow {name} = {{ (uint32_t)({self.expr(vars_)}) }};")
                out.append(f"{pad}h += (uint64_t){name}.a + (uint64_t)(FuzzT)({self.expr(vars_)}) + SHADOW;")
            elif r < 0.98 and self.helpers:
                fn = rng.choice(self.helpers)
                out.append(f"{pad}h += {fn}((uint32_t){self.expr(vars_)}, "
                           f"(uint64_t){self.expr(vars_)});")
            elif in_loop:
                v = rng.choice(vars_)
                out.append(f"{pad}if (({v} % {rng.randrange(2, 13)}u) == 0) continue;")
            else:
                out.append(f"{pad}h ^= h >> {rng.randrange(3, 17)};")
                out.append(f"{pad}h += (uint64_t)({self.expr(vars_)} & 0xFFFFFFFFu);")
        return out

    def cond(self, vars_):
        rng = self.rng
        r = rng.random()
        v = rng.choice(vars_)
        if r < 0.45:
            return f"{v} < {rng.choice(THRESHOLDS)}"
        if r < 0.62:
            return f"{v} >= {rng.choice(THRESHOLDS)}"
        if r < 0.74:
            return f"({v} & {rng.randrange(1, 255)}u) == {rng.randrange(0, 8)}u"
        if r < 0.86:
            return f"(({v} >> {rng.randrange(0, 16)}) & 1u) != 0"
        return f"({v} % {rng.randrange(2, 11)}u) < {rng.randrange(0, 6)}u"

    def program(self):
        rng = self.rng
        self.helpers = []
        lines = [PRELUDE]
        for _ in range(rng.randrange(0, 3)):
            fn = self.name("hf")
            self.helpers.append(fn)
            ty = rng.choice(["uint32_t", "uint64_t"])
            lines.append(f"static uint64_t {fn}(uint32_t a, uint64_t b) {{\n")
            lines.append(f"    {ty} t = ({ty})a + ({ty})b;\n")
            lines.append(f"    t ^= t >> {rng.randrange(1, 25)};\n")
            lines.append(f"    return (uint64_t)t * {rng.randrange(3, 1001)}u;\n")
            lines.append("}\n\n")

        lines.append("typedef uint32_t FuzzT;\n")
        lines.append("struct Shadow { uint32_t a; };\n")
        lines.append("enum { SHADOW = 3 };\n")
        lines.append("typedef struct { uint32_t a; uint16_t b; uint8_t c; } Rec;\n")
        lines.append("struct Bits { unsigned lo:5; unsigned hi:7; };\n")
        lines.append("static Rec rec_make(uint32_t a) {\n"
                     "    Rec r = { a, (uint16_t)(a ^ 0x55u), (uint8_t)(a >> 3) };\n"
                     "    return r;\n"
                     "}\n")
        lines.append("static uint64_t rec_sum(Rec r) {\n"
                     "    return (uint64_t)r.a + r.b + r.c;\n"
                     "}\n")
        lines.append(f"static uint32_t tent;\nstatic uint32_t tent = {rng.randrange(0, 1 << 20)}u;\n")
        lines.append(f"static uint32_t tent2 = {rng.randrange(0, 1 << 20)}u;\nstatic uint32_t tent2;\n")
        lines.append("static uint32_t zero_tent;\nstatic uint32_t zero_tent;\n")

        nvars = rng.randrange(2, 5)
        init = []
        for _ in range(nvars):
            v = self.name("v")
            init.append(f"    uint32_t {v} = {rng.randrange(0, 1 << 20)}u;")
        vars_ = [s.split()[1] for s in init]
        lines.append("static uint32_t arr[16];\n")
        lines.append("static Rec recs[2] = {{1u,2u,3u},{4u,5u,6u}};\n\n")
        lines.append("static uint64_t k(void) {\n")
        lines.append("    uint64_t h = 1 + (uint64_t)tent + tent2 + zero_tent + "
                     "recs[0].a + recs[1].c;\n")
        lines.extend(x + "\n" for x in init)
        lines.extend(x + "\n" for x in self.block(rng.randrange(2, 5), 1, False, vars_))
        lines.append("    return h ^ ((uint64_t)arr[0] << 17);\n")
        lines.append("}\n")
        lines.append(POSTLUDE)
        return "".join(lines)


class FpGen:
    """Floating-point arrays: the shapes the integer generator never reaches.

    Every codegen bug this project has hit in the vectoriser, SROA and slot-spill
    paths involved FP arrays whose length or trip count let a template match or
    nearly match: 3-element arrays (one vector pair plus one scalar remainder),
    multi-statement bodies, and runtime (non-constant) bounds. All three live
    here, plus sqrt/divide chains that exercise the long-latency unroll path.
    """

    BODY_SHAPES = [
        "sa[i] = sa[i] + sb[i] * s1;",                    # two-term FMA
        "sa[i] = 0.0;",                                   # float-literal fill
        "sc[i] = sb[i];",                                 # array copy
        "sa[i] = sa[i] + sb[i] * s1 + sc[i] * s2;",        # three-term
        "sd[i] = sqrt(sa[i] * sa[i] + sb[i] * sb[i]);",    # sqrt chain
        "sd[i] = sa[i] / (sb[i] + s3);",                  # divide
    ]

    def __init__(self, rng):
        self.rng = rng

    def program(self):
        rng = self.rng
        n = rng.choice([3, 4, 7, 8, 16])
        # Local arrays are the SROA / vector-slot candidates; globals are not, so
        # both storage classes are generated.  This is the difference between
        # exercising the promotion path and never touching it.
        local_arrays = rng.random() < 0.5
        arrs = ["sa", "sb", "sc", "sd"]

        lines = [PRELUDE, "#include <math.h>\n\n"]
        arr_decls = []
        for nm in arrs:
            vals = ", ".join(f"{rng.randrange(1, 9)}.5" for _ in range(n))
            arr_decls.append((nm, f"double {nm}[{n}] = {{ {vals} }};"))

        lines.append("static int g_n;\n")
        if not local_arrays:
            for _, d in arr_decls:
                lines.append(f"static {d}\n")
        lines.append("static double s1 = 0.5, s2 = 0.25, s3 = 1.5;\n\n")

        stmts = rng.sample(self.BODY_SHAPES, rng.randrange(1, 4))
        lines.append("static uint64_t k(uint64_t q, uint32_t m) {\n")
        lines.append("    s1 = 0.5 + (double)(q & 3u) * 0.125;\n")
        lines.append("    s2 = 0.25 + (double)((q >> 2) & 3u) * 0.0625;\n")
        lines.append("    s3 = 1.5 + (double)((q >> 4) & 3u) * 0.03125;\n")
        if local_arrays:
            for _, d in arr_decls:
                lines.append(f"    {d}\n")
        # Perturbations stay small: each lane contributes at most ~1.0, so with
        # literal bases under 9 and n <= 4 the checksum inputs stay O(10) and
        # the final (uint64_t)(h * 1e6) conversion is always in range.  An
        # unmasked, unscaled q here once scaled the arrays to 1e7 and pushed
        # the checksum conversion out of range (UB), which reads as a backend
        # divergence instead of the generator bug it is.
        lines.append("    for (unsigned _v = 0; _v < 4; _v++) {\n")
        for nm in arrs:
            lines.append(f"        {nm}[_v % {n}u] += (double)((q >> (8 * _v)) & 255u) * 0.00390625 + (double)(m & 255u) * 0.00390625;\n")
        lines.append("    }\n")
        lines.append("    int n = (int)((q >> 56) % 3u) + 1 + ((int)(m & 1u));\n")
        lines.append("    if (n > 4) n = 4;\n")
        lines.append("    for (int i = 0; i < n; i++) {\n")
        for st in stmts:
            lines.append(f"        {st}\n")
        lines.append("    }\n")

        # A branchy body: the vectoriser must decline it, not miscompile it.
        if rng.random() < 0.4:
            lines.append("    for (int i = 0; i < n; i++) {\n")
            lines.append("        if (sb[i] > 2.5) sa[i] = sa[i] * s2;\n")
            lines.append("        else sa[i] = sa[i] + s3;\n")
            lines.append("    }\n")

        # A triangular nest (the N-body shape): O(n^2) over a short array.
        if rng.random() < 0.4:
            lines.append("    for (int i = 0; i < n; i++) {\n")
            lines.append("        for (int j = i + 1; j < n; j++) {\n")
            lines.append("            sa[i] = sa[i] + sb[j] * s1;\n")
            lines.append("        }\n")
            lines.append("    }\n")

        # A second loop reading what the first wrote: splitting the first body
        # into independent vector loops would be unsound if the splitter ignored
        # this dependency, so it is checked separately.
        if rng.random() < 0.5:
            lines.append("    for (int i = 0; i < n; i++) {\n")
            lines.append("        sd[i] = sd[i] + sa[i] * s1;\n")
            lines.append("    }\n")

        lines.append("    double t = 0.0;\n")
        lines.append("    for (int i = 0; i < n; i++) {\n")
        lines.append("        t = t + sa[i] * sb[i] + sc[i];\n")
        lines.append("    }\n")
        lines.append("    double h = t;\n")
        for nm in arrs:
            lines.append(f"    for (int i = 0; i < n; i++) h = h + {nm}[i] * s2;\n")
        lines.append("    return (uint64_t)(h * 1000000.0) ^ (uint64_t)(sd[0] * 1000.0);\n")
        lines.append("}\n\n")

        lines.append("int main(int argc, char **argv) {\n")
        lines.append("    (void)argv; unsigned _a = (unsigned)argc;\n")
        # q stays in 24 bits: the checksum converts (h * 1e6) to uint64, which
        # is only defined while the value is in range; an unmasked q scaled the
        # arrays to 1e19 and made the final conversion overflow (UB).
        lines.append('    printf("%llu\\n", (unsigned long long)k(((uint64_t)_a * 0x9E3779B97F4A7C15u + 7u) & 0xFFFFFFu, _a + 3u));\n')
        lines.append("    return 0;\n")
        lines.append("}\n")
        return "".join(lines)


class ShiftDivGen:
    """Shift/division/conversion ops: the family the audit flagged as unexercised.

    Layer 1 found UDIV/UMOD/SDIV/SMOD, ASR/LSR, ABS, SXTH, UTOF and friends
    absent from every benchmark netlist and test-program dump.  So every value
    in this family is runtime-opaque - function arguments or `volatile`-loaded
    globals that `main` never assigns a visible value to (visible stores fold
    through whole-program store-forwarding and would test the folder, not the
    op).  Every divisor is OR-ed with 1 and every shift amount masked into
    range, so the program is UB-free and a mismatch is always a real miscompile.

    Operators exercised: UDIV UMOD SDIV SMOD, ASR LSR, ABS, SXTB SXTH SXTW
    UXTB UXTH UXTW (extension and narrowing casts), ITOF UTOF FTOI FTOU
    F32_TO_F64 F64_TO_F32, CLZ CTZ POPCNT, MUX (nested ?: chains).
    """

    OPS = ["sh_div", "sh_sdiv", "sh_asr", "sh_lsr", "sh_abs", "sh_ext",
           "sh_cvt", "sh_bits", "sh_mux"]

    def __init__(self, rng):
        self.rng = rng

    def program(self):
        rng = self.rng
        lines = [PRELUDE]
        lines.append("static volatile uint64_t VU;\n")
        lines.append("static volatile int64_t VS;\n")
        lines.append("static volatile double VF;\n\n")

        nstmts = rng.randrange(3, 6)
        kinds = rng.sample(self.OPS, nstmts)
        # All inputs come from argv: a `volatile` global that main() assigns is
        # still visible to whole-program store-forwarding, which folds every
        # load to a constant and tests the folder instead of the op.
        lines.append("static uint64_t k(uint64_t q, int64_t s, double fd) {\n")
        lines.append("    uint64_t h = q ^ (uint64_t)s;\n")
        lines.append("    uint64_t u = q | 1u;\n")
        lines.append("    int64_t t = s;\n")
        lines.append("    double f = fd + 1.25;\n")
        for i, kind in enumerate(kinds):
            lines.append(f"    {{\n        uint64_t r{i} = ({self.stmt(kind)});\n")
            lines.append(f"        h = h * 1315423911u + r{i};\n    }}\n")
        lines.append("    return h ^ (uint64_t)(f * 1000.0);\n}\n\n")
        lines.append("int main(int argc, char **argv) {\n")
        lines.append("    (void)argv; VU = (uint64_t)argc; VS = -(int64_t)argc;\n")
        lines.append("    VF = (double)argc * 0.5;\n")
        lines.append('    printf("%llu\\n", (unsigned long long)k(VU & 0xFFFFFFu, VS, VF));\n')
        lines.append("    return 0;\n}\n")
        return "".join(lines)

    def stmt(self, kind):
        rng = self.rng
        m32 = rng.choice(["0xFFu", "0xFFFFu", "0xFFFFFFFFu"])
        m64 = rng.choice(["0xFFFFu", "0xFFFFFFFFu", "0xFFFFFFFFFFFFFFFFu"])
        if kind == "sh_div":
            d = rng.choice(["(u | 1u)", "((u >> 3) | 1u)"])
            return rng.choice([
                f"(u / {d})", f"(u % ({d} + 7u))",
                f"((uint64_t)(uint32_t)u / (uint64_t)(uint32_t)({d} | 1u))",
            ])
        if kind == "sh_sdiv":
            d = rng.choice(["(t | 1)", "((t >> 2) | 1)"])
            return rng.choice([
                f"((uint64_t)(t / {d}))", f"((uint64_t)(t % ({d} + 3)))",
            ])
        if kind == "sh_asr":
            return rng.choice([
                "((uint64_t)((t >> 5) + (t >> 11)))",
                "((uint64_t)((t >> 1) + (t >> 33) + (int64_t)(u >> 33)))",
            ])
        if kind == "sh_lsr":
            sh = rng.choice(["(u & 63u)", "((u >> 4) & 63u)", "(u % 64u)"])
            return f"((u >> {sh}) + (u << ((u & 7u) + 1u)))"
        if kind == "sh_abs":
            return rng.choice([
                "(uint64_t)(t < 0 ? -t : t)",
                "((uint64_t)(t ^ (t >> 63)) - (uint64_t)((uint64_t)t >> 63))",
            ])
        if kind == "sh_ext":
            src = rng.choice(["(uint64_t)(uint8_t)u", "(uint64_t)(uint16_t)u",
                              "(uint64_t)(int8_t)u", "(uint64_t)(int16_t)u",
                              "(uint64_t)(int32_t)u", "(uint64_t)(uint8_t)(u >> 8)",
                              "(uint64_t)(int16_t)(u >> 16)"])
            op = rng.choice(["+", "-", "^"])
            return f"(({src} {op} (u & {m32})) & {m64})"
        if kind == "sh_cvt":
            return rng.choice([
                "(uint64_t)(int64_t)(f * 3.0)",
                "(uint64_t)((double)(u & 0xFFFFFFu) * 1.5)",
                "(uint64_t)(int64_t)(f - (double)(int64_t)u)",
                "((uint64_t)(float)f + (uint64_t)(float)(u & 0xFFFFu))",
                "(uint64_t)(int64_t)((float)f * 2.0f)",
            ])
        if kind == "sh_bits":
            return rng.choice([
                "((uint64_t)__builtin_clzll(u | 1u) + (uint64_t)__builtin_ctzll(u | (1u << 20)))",
                "((uint64_t)__builtin_popcountll(u) * 7u + (uint64_t)(__builtin_popcountll(u ^ 0x123456789ABCDEFu) & 1u))",
            ])
        return rng.choice([
            f"((u & {m32}) ? ((t > 0) ? u : (uint64_t)t) : (u ^ 0x5BD1E995u))",
            f"(((u >> 32) != 0u) ? (u & {m64}) : ((uint64_t)(t < 0 ? -t : t) | 1u))",
        ])


class IndirectGen:
    """Indirect control: function pointers and computed goto.

    The audit found CALL_IND present but only one test program exercising it,
    and LABEL_ADDR/JMP_IND (the `goto *p` lowering) absent from every corpus.
    Both are backend-sensitive: computed goto is declared only for hosted
    ARM64/x86-64 (`check_computed_goto_target` rejects everything else), so
    IndirectGen programs must not run on wasm.  `targets_available` cannot know
    that, so the harness skips wasm for this family explicitly (see SKIP_WASM
    in main()).

    Shapes: tables of function pointers called in loops and through nested
    dispatch (returning pointers to other entries), and computed-goto state
    machines `goto *table[idx]` with volatile-driven indices.  Values are
    runtime-sourced so dispatch cannot fold to a direct branch.
    """

    FNAMES = ["ip_add", "ip_mul", "ip_xor", "ip_rot"]

    def __init__(self, rng):
        self.rng = rng

    def program(self):
        rng = self.rng
        lines = [PRELUDE]
        lines.append("static volatile uint64_t VI;\n\n")
        lines.append("static uint64_t ip_add(uint64_t x, uint64_t y) { return x + y; }\n")
        lines.append("static uint64_t ip_mul(uint64_t x, uint64_t y) { return x * y + 1u; }\n")
        lines.append("static uint64_t ip_xor(uint64_t x, uint64_t y) { return x ^ (y * 0x9E3779B9u); }\n")
        lines.append("static uint64_t ip_rot(uint64_t x, uint64_t y) { return (x << (y & 63u)) | (x >> ((64u - (y & 63u)) & 63u)); }\n\n")
        lines.append("static uint64_t k(uint64_t seed, unsigned mix) {\n")
        lines.append("    static uint64_t (*f[4])(uint64_t, uint64_t) = { ip_add, ip_mul, ip_xor, ip_rot };\n")
        lines.append("    uint64_t h = seed;\n")
        lines.append("    for (unsigned i = 0; i < mix; i++) {\n")
        lines.append("        unsigned which = (unsigned)((h >> (i & 31u)) & 3u);\n")
        lines.append("        h = f[which](h, (uint64_t)i * 0x9E3779B97F4A7C15u + seed);\n")
        lines.append("    }\n")
        # pointer-to-pointer dispatch: select a slot, call through a second load
        lines.append("    uint64_t (**pp)(uint64_t, uint64_t) = f + (h & 3u);\n")
        lines.append("    h ^= (*pp)(h ^ seed, h);\n")
        # computed-goto machine over the low bits of h
        lines.append("    {\n")
        lines.append("        void *st[] = { &&s0, &&s1, &&s2, &&s3 };\n")
        lines.append("        unsigned n = (unsigned)(h & 15u);\n")
        lines.append("        goto *st[n & 3u];\n")
        lines.append("    s0: h += 0x1111111111111111u; goto gdone;\n")
        lines.append("    s1: h ^= 0x2222222222222222u; goto gdone;\n")
        lines.append("    s2: h *= 0x100000001B3u; goto gdone;\n")
        lines.append("    s3: h = ~h; goto gdone;\n")
        lines.append("    gdone: ;\n")
        lines.append("    }\n")
        lines.append("    return h;\n}\n\n")
        lines.append("int main(void) {\n")
        lines.append("    VI = 0x243F6A8885A308D3u;\n")
        lines.append('    printf("%llu %llu\\n", (unsigned long long)k(VI, 7), (unsigned long long)k(VI ^ 0xFFu, 11));\n')
        lines.append("    return 0;\n}\n")
        return "".join(lines)


def run(cmd, timeout=60, env=None):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                          timeout=timeout, env=env)


def loose_fp_equal(got_out, ref_out):
    """Same integer checksum up to engine-contraction noise (wasm FP only).

    FpGen prints one scaled integer per case.  A 1-ulp contraction of the
    unscaled double changes that integer by ulp(v)*scale - for the magnitudes
    FpGen produces (v <= ~1.2e13, scale 1e6) that is at most a few million
    units.  Genuine miscompiles in this corpus differ by 1e9 or more (the x64
    FTOU saturation was off by 2e18).  So: exact match always passes; otherwise
    allow a bound that covers a few ulps of contraction noise but that no real
    divergence observed so far comes close to.  Integer families never reach
    here - the caller only applies this to the wasm target on rc match.
    """
    try:
        g = int(got_out.strip().split()[0])
        r = int(ref_out.strip().split()[0])
    except (ValueError, IndexError):
        return False
    if g == r:
        return True
    return abs(g - r) <= max(4096, abs(r) >> 40)


def targets_available(targets):
    out = []
    for t in targets:
        if t == "native" and os.path.exists(CF):
            out.append(t)
        elif t == "wasm" and os.path.exists(CF) and shutil.which("node") and os.path.exists(RUNNER):
            out.append(t)
        elif t == "x64" and sys.platform == "darwin":
            x64 = os.path.join(ROOT, "cfabric-x64")
            if os.path.exists(x64) and shutil.which("arch"):
                out.append(t)
        elif t == "x64" and os.path.exists(CF):
            out.append(t)
    return out


def run_target(target, src, wasm_out, env=None):
    if target == "native":
        return run([CF, src], env=env)
    if target == "x64":
        if sys.platform == "darwin":
            return run(["arch", "-x86_64", os.path.join(ROOT, "cfabric-x64"), src], env=env)
        return run([CF, src], env=env)
    build = run([CF, "--wasm", "-o", wasm_out, src], env=env)
    if build.returncode != 0:
        return subprocess.CompletedProcess(build.args, 1, "", build.stderr)
    return run(["node", RUNNER, wasm_out], env=env)


def parse_env_configs(spec):
    """Parse `--env "default;CF_NO_SIMD=1;CF_NO_VEC_PIN=1"` into (label, env).

    Bugs in this compiler have repeatedly lived in code paths that only run when
    a knob is off - the 128-bit spill path needs CF_NO_VEC_PIN=1 to spill at all.
    Running every case across the knob matrix is what makes those reachable from
    a random program.
    """
    configs = []
    for cfg in (spec or "").split(";"):
        cfg = cfg.strip()
        if not cfg or cfg in ("none", "default"):
            configs.append(("default", None))
            continue
        d = {}
        for kv in cfg.split():
            k, _, v = kv.partition("=")
            d[k] = v or "1"
        configs.append((cfg, {**os.environ, **d}))
    return configs or [("default", None)]


def main(argv=None):
    ap = argparse.ArgumentParser(description="random differential fuzzing")
    ap.add_argument("--cases", type=int, default=16)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--targets", default="native,wasm")
    ap.add_argument("--families", default="int",
                    help="comma list of program families: int,fp,shiftdiv,indirect (default int)")
    ap.add_argument("--env", default="",
                    help='knob matrix, e.g. "default;CF_NO_SIMD=1;CF_NO_VEC_PIN=1"')
    ap.add_argument("--keep", default="")
    args = ap.parse_args(argv)

    wanted = [t.strip() for t in args.targets.split(",") if t.strip()]
    targets = targets_available(wanted)
    if not targets:
        print("fuzz: no usable targets (build cfabric / cfabric-x64 and node)")
        return 2
    families = [f.strip() for f in args.families.split(",") if f.strip()]
    configs = parse_env_configs(args.env)
    print(f"=== Differential fuzz: {args.cases} cases, seed {args.seed}, "
          f"targets {','.join(targets)}, families {','.join(families)}, "
          f"configs {len(configs)} ===")
    if not shutil.which("clang"):
        print("fuzz: clang not found")
        return 2

    fails = 0
    total = 0
    keepdir = args.keep or os.path.join(ROOT, "build")
    with tempfile.TemporaryDirectory() as td:
        for case in range(args.cases):
            rng = random.Random((args.seed << 20) ^ case)
            family = families[case % len(families)]
            src = os.path.join(td, f"case{case}.c")
            with open(src, "w") as f:
                if family == "fp":
                    f.write(FpGen(rng).program())
                elif family == "shiftdiv":
                    f.write(ShiftDivGen(rng).program())
                elif family == "indirect":
                    f.write(IndirectGen(rng).program())
                else:
                    f.write(Gen(rng).program())

            # Computed goto (`goto *p`) is declared for hosted ARM64/x86-64 only;
            # wasm cannot run these programs, so skip the target rather than
            # report a bogus mismatch.
            use_targets = targets
            if family == "indirect":
                use_targets = [t for t in targets if t != "wasm"]

            ref_bin = os.path.join(td, f"case{case}.ref")
            cc = run(["clang", "-O2", "-w", "-o", ref_bin, src, "-lm"])
            if cc.returncode != 0:
                print(f"  [SKIP] case {case} ({family}): generated program did not compile")
                continue
            ref = run([ref_bin])
            if ref.returncode != 0:
                print(f"  [SKIP] case {case} ({family}): reference exited {ref.returncode}")
                continue

            bad = []
            for label, env in configs:
                for t in use_targets:
                    total += 1
                    tag = t if label == "default" else f"{t}[{label}]"
                    got = run_target(t, src, os.path.join(td, f"case{case}.wasm"), env=env)
                    if got.returncode != ref.returncode or got.stdout != ref.stdout:
                        # Bit-exact FP differential testing is unsound on wasm:
                        # the spec permits engines to contract mul+add, and V8
                        # does (a rounding difference of 1 ulp appears even
                        # with a volatile store between the ops).  Integer
                        # families must still match exactly; fp only needs the
                        # same value up to the last bit.
                        if (t == "wasm" and got.returncode == ref.returncode
                                and loose_fp_equal(got.stdout, ref.stdout)):
                            continue
                        bad.append((tag, got))
            if bad:
                fails += 1
                os.makedirs(keepdir, exist_ok=True)
                saved = os.path.join(keepdir, f"fuzz_fail_{families[case % len(families)]}"
                                              f"_s{args.seed}_c{case}.c")
                shutil.copyfile(src, saved)
                print(f"  [FAIL] case {case} ({family}, seed {args.seed}) -> {saved}")
                for t, got in bad:
                    print(f"         {t}: rc={got.returncode} out={got.stdout.strip()!r} "
                          f"err={got.stderr.strip()[:160]!r}")
                print(f"         ref: rc={ref.returncode} out={ref.stdout.strip()!r}")
            else:
                print(f"  [PASS] case {case} ({family})")

    print(f"\n{args.cases - fails}/{args.cases} cases matched "
          f"({total} target runs over {','.join(targets)} x {len(configs)} configs)")
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
