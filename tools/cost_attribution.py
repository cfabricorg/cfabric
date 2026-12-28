#!/usr/bin/env python3
"""Where does the heat model think time goes, per benchmark.

    python3 tools/cost_attribution.py BM*.c [...]

Parses `cfabric --netlist --heatmap` output, which already prints heat= and
cost= (heat x cf_op_latency()) per node, and aggregates cost by op family.
Use it to check a heat-map-driven hypothesis before acting on it: if the
model's largest bucket is not where your profile says the time is, the model
- not the code - needs the fix.

Op families follow cf_op_latency()'s own buckets (fpdiv=14, div=10, call=6,
mem=4, mul/fma=3, alu/br/mov=1, const/label/arg=0, spills +8).  Unknown ops
print as other:<NAME> so a silent schema drift shows up instead of vanishing.
"""
import collections
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
if not os.path.exists(CF):
    # Running from another directory: fall back to a cfabric on PATH.
    from shutil import which
    CF = which("cfabric") or CF

FAM = {'ADD': 'alu', 'SUB': 'alu', 'AND': 'alu', 'OR': 'alu', 'XOR': 'alu',
 'SHL': 'alu', 'ASR': 'alu', 'LSR': 'alu', 'ADD_IMM': 'alu', 'SUB_IMM': 'alu',
 'SHL_IMM': 'alu', 'ASR_IMM': 'alu', 'LSR_IMM': 'alu', 'AND_IMM': 'alu',
 'CMP': 'alu', 'CMP_IMM': 'alu', 'MUX': 'alu', 'MUX_CMP_IMM': 'alu',
 'MUX_TST1': 'alu', 'NEG': 'alu', 'BITNOT': 'alu', 'LNOT': 'alu',
 'ABS': 'alu', 'POPCNT': 'alu', 'CLZ': 'alu', 'CTZ': 'alu',
 'SXTB': 'alu', 'SXTH': 'alu', 'SXTW': 'alu',
 'UXTB': 'alu', 'UXTH': 'alu', 'UXTW': 'alu',
 'MUL': 'mul', 'SMULH': 'mul',
 'SDIV': 'div', 'UDIV': 'div', 'SMOD': 'div', 'UMOD': 'div',
 'FADD': 'fp', 'FSUB': 'fp', 'FMUL': 'fp', 'FNEG': 'fp', 'FABS': 'fp',
 'FCMP': 'fp', 'FFLOOR': 'fp', 'FMIN': 'fp', 'FMAX': 'fp',
 'ITOF': 'fp', 'UTOF': 'fp', 'FTOI': 'fp', 'FTOU': 'fp',
 'F32_TO_F64': 'fp', 'F64_TO_F32': 'fp',
 'FDIV': 'fpdiv', 'FSQRT': 'fpdiv',
 'DSP_MADD': 'fma', 'DSP_MSUB': 'fma', 'DSP_FMADD': 'fma',
 'DSP_FMSUB': 'fma', 'DSP_ADD_SHL': 'fma', 'DSP_ADD_ASR': 'fma',
 'VADD': 'fma', 'VSUB': 'fma', 'VMUL': 'fma', 'VFMA': 'fma',
 'VHSUM': 'fma', 'VMIN': 'fma', 'VMAX': 'fma', 'VBIT': 'fma',
 'VCMPEQZ': 'fma', 'VSPLAT': 'fma',
 'VPADAL': 'fma', 'VPACK2': 'fma', 'VFCMP_LE': 'fma', 'VANY': 'fma',
 'FFLOP_RD': 'mov', 'FFLOP_WR': 'mov', 'COPY': 'mov',
 'STACK_ADDR': 'mov', 'GLOB_ADDR': 'mov', 'STR_ADDR': 'mov',
 'CORE_ADDR': 'mov', 'ARG': 'mov', 'VA_BASE': 'mov', 'TLS_ADDR': 'mov',
 'CONST': 'zero', 'LABEL': 'zero', 'NOP': 'zero', 'LABEL_ADDR': 'zero',
 'MEM_LD': 'mem', 'MEM_ST': 'mem', 'VLOAD': 'mem', 'VSTORE': 'mem',
 'MEM_BLOCK': 'mem', 'ALLOCA': 'mem',
 'ATOMIC_LD': 'mem', 'ATOMIC_ST': 'mem', 'ATOMIC_ADD': 'mem',
 'ATOMIC_RMW': 'mem', 'ATOMIC_CAS': 'mem',
 'PEEK8': 'mem', 'PEEK32': 'mem', 'PEEK64': 'mem',
 'POKE8': 'mem', 'POKE32': 'mem', 'POKE64': 'mem',
 'CORE_CALL': 'call', 'EXTERN_CALL': 'call', 'CALL_IND': 'call',
 'JMP': 'br', 'BRZ': 'br', 'BRNZ': 'br', 'BR_CMP': 'br',
 'BR_CMP_IMM': 'br', 'BR_FCMP': 'br', 'JMP_IND': 'br',
 'SWITCH_TBL': 'br', 'RET': 'br', 'CORE_TAIL': 'br',
 'COMPILER_BARRIER': 'zero', 'BREAKPOINT': 'zero',
 }


def main():
    if len(sys.argv) < 2:
        print("usage: cost_attribution.py BM.c [...]", file=sys.stderr)
        return 2
    if not os.path.exists(CF):
        print("error: cfabric not built", file=sys.stderr)
        return 2
    for src in sys.argv[1:]:
        r = subprocess.run([CF, "--netlist", "--heatmap", "--emit-only", src],
                           capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            # Rust sources reference runtime helpers that --emit-only leaves
            # unresolved; emit a throwaway object instead so the netlist is
            # still produced (object output does not need to resolve them).
            with tempfile.TemporaryDirectory() as td:
                r = subprocess.run([CF, "--netlist", "--heatmap", "-c",
                                    "-o", os.path.join(td, "a.o"), src],
                                   capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            print(f"{src}: netlist failed", file=sys.stderr)
            continue
        fam = collections.Counter()
        for ln in r.stderr.splitlines():
            m = re.match(r"^\s*w\d+\s+([A-Z_0-9]+)\b.*heat=(\d+) cost=(\d+)", ln)
            if m:
                fam[FAM.get(m.group(1), "other:" + m.group(1))] += int(m.group(3))
        total = sum(fam.values()) or 1
        print(os.path.basename(src))
        for k, v in fam.most_common(8):
            print(f"  {k:<6} {100.0 * v / total:5.1f}%")
    return 0


if __name__ == "__main__":
    sys.exit(main())
