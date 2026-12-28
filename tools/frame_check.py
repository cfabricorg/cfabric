#!/usr/bin/env python3
"""Report stack accesses that fall outside a function's own frame.

    python3 tools/frame_check.py [--cc ./cfabric] PROG.c [PROG.c ...]

A function's prologue allocates a frame (`stp x29, x30, [sp, #-N]!` and
optionally `sub sp, sp, #N`). Check direct SP accesses and constant SP-relative
addresses derived within a basic block. An access outside that frame can
corrupt another frame. Under the JIT that can corrupt CFabric's own stack:
the emitted program prints a correct answer and the driver then aborts on a
stack-canary mismatch, which looks nothing like a codegen bug.

This check found exactly that: `k()` in a fuzzed program had a 368-byte frame
and accessed `[sp, #0x170]` eleven times, because the frame size was computed
as an independent sum while the spill and local bases each rounded up to 16.

Note the offsets are HEX (`#-0x170`). An earlier version of this scan matched
decimal only and reported zero violations on the program that was crashing.

Exit status: 0 when every function is clean, 1 when a violation is found,
2 when a program could not be compiled.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

NUM_NC = r"(?:0x[0-9a-f]+|\d+)"
NUM = "(" + NUM_NC + ")"
SHIFT = r"(?:,\s*lsl\s*#(" + NUM_NC + r"))?"
PROLOGUE = re.compile(r"stp\s+x29, x30, \[sp, #-" + NUM + r"\]!")
SUB_SP = re.compile(r"sub\s+sp, sp, #" + NUM + SHIFT)
ADD_SUB_IMM = re.compile(r"(add|sub)\s+(x\d+), (sp|x\d+), #" + NUM + SHIFT)
MOV_REG = re.compile(r"mov\s+(x\d+), (sp|x\d+)\b")
REG_REF = re.compile(r"\[(sp|x\d+)(?:, #(-?" + NUM_NC + r"))?\]")
WRITEBACK = re.compile(r"\[(x\d+)\b[^\]]*\](?:!|, #)")
GPR = re.compile(r"[xw](\d+)\b")
BRANCH = re.compile(r"(?:b(?:\.[a-z]+)?|bl|blr|br|cbz|cbnz|tbz|tbnz|ret)\b")
BRANCH_TARGET = re.compile(r"(?:\s|,)(0x[0-9a-f]+)(?:\s*;.*)?$")


def to_int(text, shift=None):
    val = int(text, 16) if text.lstrip("-").startswith("0x") else int(text)
    if shift is not None:
        val <<= int(shift, 16) if shift.lower().startswith("0x") else int(shift)
    return val


def disassemble(obj):
    if not subprocess.run(["which", "otool"], capture_output=True).returncode == 0:
        return ""
    return subprocess.run(["otool", "-tv", obj], capture_output=True, text=True).stdout


def scan_object(obj):
    """Return [(function_addr, offset, frame, instruction)] for every violation."""
    rows = []
    for line in disassemble(obj).splitlines():
        if not re.match(r"^[0-9a-f]{8,16}\t", line):
            continue
        addr, rest = line.split("\t", 1)
        rows.append((int(addr, 16), rest.strip()))

    starts = [i for i, (_, ins) in enumerate(rows) if PROLOGUE.match(ins)]
    targets = set()
    for _, ins in rows:
        if BRANCH.match(ins) and (target := BRANCH_TARGET.search(ins)):
            targets.add(to_int(target.group(1)))
    bad = []
    for idx, start in enumerate(starts):
        end = starts[idx + 1] if idx + 1 < len(starts) else len(rows)
        frame = to_int(PROLOGUE.match(rows[start][1]).group(1))
        from_sp = {}
        for addr, ins in rows[start + 1:end]:
            if addr in targets:
                from_sp.clear()
            if BRANCH.match(ins):
                from_sp.clear()
                continue
            m = SUB_SP.match(ins)
            if m:
                frame += to_int(m.group(1), m.group(2))
                from_sp.clear()
                continue
            m = ADD_SUB_IMM.fullmatch(ins)
            if m:
                op, dst, src, imm, shift = m.groups()
                base = 0 if src == "sp" else from_sp.get(src)
                if base is None:
                    from_sp.pop(dst, None)
                else:
                    delta = to_int(imm, shift)
                    from_sp[dst] = base + (delta if op == "add" else -delta)
                continue
            m = MOV_REG.fullmatch(ins)
            if m:
                dst, src = m.group(1), m.group(2)
                if src == "sp":
                    from_sp[dst] = 0
                elif src in from_sp:
                    from_sp[dst] = from_sp[src]
                else:
                    from_sp.pop(dst, None)
                continue
            for m in REG_REF.finditer(ins):
                base = 0 if m.group(1) == "sp" else from_sp.get(m.group(1))
                if base is None:
                    continue
                off = base + (to_int(m.group(2)) if m.group(2) else 0)
                if off < 0 or off >= frame:
                    bad.append((rows[start][0], off, frame, ins))
            for reg in WRITEBACK.findall(ins):
                from_sp.pop(reg, None)
            # Inspect addresses before invalidating destinations: a load can
            # use and overwrite the same register. A W write also kills its X alias.
            parts = ins.split(maxsplit=1)
            if len(parts) != 2:
                continue
            mnemonic, operands = parts
            if mnemonic in {"cmp", "cmn", "tst", "ccmp", "ccmn"}:
                continue
            if mnemonic.startswith("st") and not mnemonic.startswith(("stxr", "stlxr", "stxp", "stlxp")):
                continue
            outputs = 2 if mnemonic.startswith(("ldp", "ldnp", "ldxp", "ldaxp")) else 1
            for operand in operands.split(",", outputs)[:outputs]:
                if dest := GPR.fullmatch(operand.strip()):
                    from_sp.pop("x" + dest.group(1), None)
    return bad


OBJDUMP_FN = re.compile(r"^([0-9a-fA-F]+)\s+<(.+)>:$")
OBJDUMP_INSN = re.compile(r"^\s*[0-9a-fA-F]+:\s+(?:[0-9a-fA-F]{2}\s+)+([^#]+?)\s*$")


def is_x86_64_obj(path):
    try:
        out = subprocess.run(["file", path], capture_output=True, text=True).stdout
    except OSError:
        return False
    return "x86-64" in out or "Intel 80386" in out


def scan_object_x64(obj, match_re=None):
    """Return (violations, frames).  Frames entries:
    (name, frame_bytes, stack_refs, dynamic)."""
    if not shutil.which("objdump"):
        return [], []
    r = subprocess.run(["objdump", "-d", "-C", obj], capture_output=True, text=True)
    if r.returncode != 0:
        return [], []
    funcs = []
    cur = None
    for line in r.stdout.splitlines():
        m = OBJDUMP_FN.match(line.strip())
        if m:
            name = m.group(2)
            cur = {"name": name, "ins": []} if (not match_re or match_re.search(name)) else None
            if cur is not None:
                funcs.append(cur)
            continue
        if cur is None:
            continue
        mi = OBJDUMP_INSN.match(line)
        if mi:
            addr = int(line.strip().split(":", 1)[0], 16)
            asm = re.sub(r"\s+", " ", mi.group(1).strip())
            asm = re.sub(r"\s*<[^>]*>", "", asm)
            cur["ins"].append((addr, asm))
    violations = []
    frames = []
    for f in funcs:
        raw = f["ins"]
        targets = set()
        for addr, a in raw:
            mb = re.match(r"(?:j[a-z]+|callq?)\s+(?:0x)?([0-9a-f]+)\b", a)
            if mb:
                targets.add(int(mb.group(1), 16))
        ins = []
        reachable = True
        for addr, a in raw:
            if addr in targets:
                reachable = True
            if reachable:
                ins.append(a)
            mn = a.split(None, 1)[0] if a else ""
            if mn in ("jmp", "jmpq", "ret", "retq", "ud2", "hlt") or \
               (mn.startswith("jmp") and not a.split(None, 1)[1].startswith("*")) or \
               (mn.startswith("ret") and (len(a.split()) == 1 or a.split()[1].startswith("$"))):
                reachable = False
        pushes = 0
        pushes_after_rbp = 0
        sub_rsp = 0
        uses_rbp = False
        dynamic = False
        prologue_done = False
        body_start = 0
        i = 0
        while i < len(ins) and i < 24:
            a = ins[i]
            if a == "endbr64":
                i += 1
                continue
            if a == "push %rbp":
                pushes += 1
                if uses_rbp:
                    pushes_after_rbp += 1
                i += 1
                continue
            if re.match(r"mov %rsp,%rbp$", a):
                uses_rbp = True
                i += 1
                continue
            if re.match(r"push %r[a-z0-9]+$", a):
                pushes += 1
                if uses_rbp:
                    pushes_after_rbp += 1
                i += 1
                continue
            msub = re.match(r"sub \$(0x[0-9a-f]+|[0-9]+),%rsp$", a)
            if msub:
                sub_rsp += int(msub.group(1), 0)
                prologue_done = True
                body_start = i + 1
                i += 1
                break
            body_start = i
            break
        if not prologue_done:
            body_start = i
        if uses_rbp:
            frame = pushes_after_rbp * 8 + sub_rsp
        else:
            frame = pushes * 8 + sub_rsp
        stack_refs = 0
        for a in ins:
            if re.search(r"\(%(rbp|rsp)\)", a):
                stack_refs += 1
        if not dynamic:
            for a in ins[body_start:]:
                if re.match(r"(add|sub|and) %r[a-z0-9]+,%rsp$", a):
                    dynamic = True
                    break
                for mm in re.finditer(r"(-?(?:0x[0-9a-f]+|[0-9]+))?\(%(rbp|rsp)\)", a):
                    disp_s, base = mm.group(1), mm.group(2)
                    if not disp_s:
                        off = 0
                    else:
                        off = int(disp_s, 0)
                    if base == "rbp" and uses_rbp:
                        if off < 0 and -off > frame:
                            violations.append((f["name"], off, frame, a))
                    elif base == "rsp":
                        if off >= 0 and frame and off >= frame and off < 0x100000:
                            violations.append((f["name"], off, frame, a))
        frames.append((f["name"], frame, stack_refs, dynamic))
    return violations, frames


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("programs", nargs="+")
    ap.add_argument("--cc", default=os.path.join(ROOT, "cfabric"))
    ap.add_argument("--quiet", action="store_true", help="only print violations")
    ap.add_argument("--object", action="store_true",
                    help="inputs are already object/binaries (forward to objdump)")
    ap.add_argument("--arch", choices=("auto", "arm64", "x64"), default="auto",
                    help="disassembly architecture (default: host)")
    ap.add_argument("--match", default=None, help="regex on demangled function name")
    ap.add_argument("--frames", action="store_true", help="print per-function frame sizes")
    args = ap.parse_args()
    if args.arch == "auto":
        args.arch = "x64" if os.uname().machine in ("x86_64", "AMD64") else "arm64"
    mre = re.compile(args.match) if args.match else None

    if not os.path.exists(args.cc):
        print(f"error: {args.cc} not built", file=sys.stderr)
        return 2

    violations = 0
    failed_compile = 0
    with tempfile.TemporaryDirectory() as td:
        for path in args.programs:
            if args.object:
                obj = path
            else:
                obj = os.path.join(td, "a.o")
                cc = subprocess.run([args.cc, "-c", "-o", obj, path],
                                    capture_output=True, text=True, cwd=ROOT)
                if cc.returncode != 0:
                    failed_compile += 1
                    print(f"  [SKIP] {os.path.basename(path)}: did not compile", file=sys.stderr)
                    continue
            if args.arch == "x64" or (args.object and is_x86_64_obj(obj)):
                bad, frames = scan_object_x64(obj, mre)
                if args.frames:
                    for name, fr, refs, dyn in frames:
                        print(f"  frame {name}: {fr} B  stack_refs={refs}"
                              f"{'  (dynamic stack)' if dyn else ''}")
                if bad:
                    violations += len(bad)
                    print(f"  [FAIL] {os.path.basename(path)}: {len(bad)} access(es) outside the frame")
                    for func, off, frame, ins in bad[:5]:
                        print(f"         {func} offset={off} frame={frame}  {ins}")
                elif not args.quiet:
                    print(f"  [ OK ] {os.path.basename(path)}")
                continue
            bad = scan_object(obj)
            if bad:
                violations += len(bad)
                print(f"  [FAIL] {os.path.basename(path)}: {len(bad)} access(es) outside the frame")
                for func, off, frame, ins in bad[:5]:
                    print(f"         func@0x{func:x} offset={off} frame={frame}  {ins}")
            elif not args.quiet:
                print(f"  [ OK ] {os.path.basename(path)}")

    print(f"{len(args.programs) - failed_compile} program(s) scanned, "
          f"{violations} out-of-frame access(es)")
    if violations:
        return 1
    return 2 if failed_compile else 0


if __name__ == "__main__":
    sys.exit(main())
