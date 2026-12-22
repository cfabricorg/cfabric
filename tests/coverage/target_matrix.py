#!/usr/bin/env python3
"""Coverage matrix: every tests/programs/*.c on every 32-bit target.

Two modes:

  compile (default) - compile the program with the matching CFabric backend
      and classify the result as OK or FAIL with the first diagnostic line.
      Cheap, and it makes the per-target gaps visible without guessing.

  run (--run) - prepend tests/baremetal/mini_libc.c (the freestanding runtime:
      printf via the frontend's fixed-arity expansion, string/memory helpers,
      a bump allocator), boot the image under the target's QEMU and compare
      stdout with a native clang build of the same program.

    python3 tests/coverage/target_matrix.py --run
    python3 tests/coverage/target_matrix.py --run mips32 or1k
    python3 tests/coverage/target_matrix.py --run --jobs 8

Exit status is 0 in compile mode (a target is expected to reject programs it
does not support yet) and 1 in run mode if any executed program mismatched.
"""
import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")
PROG_DIR = os.path.join(ROOT, "tests", "programs")
RUNTIME = os.path.join(ROOT, "tests", "baremetal", "mini_libc.c")

# name -> (extra CLI argv, qemu argv)
TARGETS = {
    "arm32":  (["--arch=arm32"],
               ["qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15", "-m", "128M",
                "-nographic", "-semihosting"]),
    "t32":    (["--arch=arm32", "--density"],
               ["qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15", "-m", "128M",
                "-nographic", "-semihosting"]),
    "mips32": (["--arch=mips32"],
               ["qemu-system-mips", "-M", "malta", "-display", "none",
                "-serial", "null", "-serial", "null", "-serial", "stdio"]),
    # Little-endian MIPS I: the PS1 CPU flavour, exercised on malta.
    "mipsel": (["--target=mipsel-bare"],
               ["qemu-system-mipsel", "-M", "malta", "-display", "none",
                "-serial", "null", "-serial", "null", "-serial", "stdio"]),
    # -cpu any: the default or1200 model has no double-precision FPU
    # (ORFPX64A32), so every lf.*.d raises an illegal instruction. The
    # "any" model implements the full OR1K FPU.
    "or1k":   (["--arch=or1k"],
               ["qemu-system-or1k", "-M", "or1k-sim", "-cpu", "any", "-nographic"]),
    "ppc32":  (["--arch=ppc32"],
               ["qemu-system-ppc", "-M", "bamboo", "-nographic"]),
    "rv32":   (["--arch=rv32"],
               ["qemu-system-riscv32", "-M", "virt", "-bios", "none", "-m", "128M",
                "-nographic"]),
}

COMPILE_TIMEOUT = 30
RUN_TIMEOUT = 6
# The OpenRISC machine under QEMU is much slower than the others; a short
# timeout truncates the output of a program that would otherwise finish.
RUN_TIMEOUTS = {"or1k": 30}


def first_line(text):
    for line in (text or "").splitlines():
        if line.strip():
            return line.strip()
    return ""


def host_reference(path, td):
    """Build (once per program) the native reference and its stdout."""
    name = os.path.basename(path)
    ref = os.path.join(td, "ref_" + name)
    if os.path.exists(ref):
        return ref
    # The 32-bit targets define plain char as unsigned (cf_char_is_unsigned);
    # match that so char-sensitive programs compare like with like.  sizeof(long)
    # and pointer-width differences cannot be matched on a 64-bit host.
    r = subprocess.run(["clang", "-O1", "-std=c99", "-funsigned-char", path, "-lm", "-o", ref],
                       cwd=ROOT, capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        return None
    return ref


def run_host(path, td):
    ref = host_reference(path, td)
    if not ref:
        return None
    try:
        r = subprocess.run([ref], cwd=ROOT, capture_output=True, text=True,
                           timeout=RUN_TIMEOUT)
        return r.stdout
    except subprocess.TimeoutExpired:
        return None


def qemu_run(target, elf):
    qemu = TARGETS[target][1]
    if not shutil.which(qemu[0]):
        return None
    try:
        r = subprocess.run(qemu + ["-kernel", elf], capture_output=True, text=True,
                           timeout=RUN_TIMEOUTS.get(target, RUN_TIMEOUT))
        return r.stdout
    except subprocess.TimeoutExpired as exc:
        got = exc.stdout or ""
        if isinstance(got, bytes):
            got = got.decode("latin-1")
        return got


def compile_program(target, path, td):
    extra = TARGETS[target][0]
    name = os.path.basename(path)
    src = path
    if RUN_MODE:
        with open(RUNTIME) as f:
            runtime = f.read()
        with open(path) as f:
            program = f.read()
        src = os.path.join(td, "unit_%s_%s" % (target, name))
        with open(src, "w") as f:
            f.write(runtime + "\n" + program)
    out = os.path.join(td, "%s_%s.elf" % (target, name))
    cmd = [CF, "--bare-metal"] + extra + ["-I", PROG_DIR, "-o", out, src]
    try:
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                           timeout=COMPILE_TIMEOUT)
    except subprocess.TimeoutExpired:
        return (target, name, "FAIL", "compile timeout")
    if r.returncode == 0 and os.path.exists(out):
        return (target, name, "OK", out)
    return (target, name, "FAIL", first_line(r.stderr) or "exit %d" % r.returncode)


def main(argv):
    global RUN_MODE
    jobs = 8
    RUN_MODE = False
    targets = []
    it = iter(argv)
    for a in it:
        if a == "--jobs":
            jobs = int(next(it))
        elif a.startswith("--jobs="):
            jobs = int(a.split("=", 1)[1])
        elif a == "--run":
            RUN_MODE = True
        elif a in TARGETS:
            targets.append(a)
        else:
            print("unknown argument %r" % a)
            return 2
    if not targets:
        targets = list(TARGETS)
    for t in targets:
        if RUN_MODE and not shutil.which(TARGETS[t][1][0]):
            print("skip %s: %s not installed" % (t, TARGETS[t][1][0]))
    targets = [t for t in targets if not RUN_MODE or shutil.which(TARGETS[t][1][0])]
    if not os.path.exists(CF):
        print("cfabric binary not found; run `make` first")
        return 1

    programs = sorted(glob.glob(os.path.join(PROG_DIR, "*.c")))
    td = tempfile.mkdtemp()
    work = [(t, p, td) for t in targets for p in programs]
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda w: compile_program(*w), work))

    table = {t: {} for t in targets}
    for target, name, status, info in results:
        table[target][name] = [status, info]

    if RUN_MODE:
        def one(item):
            target, name, info = item
            if table[target][name][0] != "OK":
                return (target, name, "FAIL", table[target][name][1])
            want = run_host(os.path.join(PROG_DIR, name), td)
            if want is None:
                return (target, name, "SKIP", "host reference did not run")
            got = qemu_run(target, info)
            if got is None:
                return (target, name, "SKIP", "qemu unavailable")
            if got == want:
                return (target, name, "PASS", "")
            return (target, name, "DIFF", "output differs from the host reference")
        items = [(t, n, table[t][n][1]) for t in targets for n in table[t]
                 if table[t][n][0] == "OK"]
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            for target, name, status, msg in pool.map(one, items):
                table[target][name] = [status, msg]

    print("\n=== %s coverage (%d programs) ===" % ("run" if RUN_MODE else "compile", len(programs)))
    print("%-8s" % "target" + "".join("%-8s" % t for t in targets))
    for t in targets:
        row = table[t]
        ok = sum(1 for st, _ in row.values() if st in ("OK", "PASS"))
        print("%-8s" % t + "%-8s" % ("%d/%d" % (ok, len(programs))))

    failures = 0
    for t in targets:
        row = table[t]
        bad = [(n, m) for n, (st, m) in sorted(row.items()) if st not in ("OK", "PASS")]
        failures += sum(1 for st, _ in row.values() if st == "DIFF")
        print("\n--- %s: %d/%d, %d not passing ---" %
              (t, len(programs) - len(bad), len(programs), len(bad)))
        groups = {}
        for n, m in bad:
            groups.setdefault(m, []).append(n)
        for msg, names in sorted(groups.items(), key=lambda kv: -len(kv[1])):
            print("  %2d  %s" % (len(names), msg))
            print("      " + ", ".join(names[:6]) + (" ..." if len(names) > 6 else ""))
    return 1 if (RUN_MODE and failures) else 0


RUN_MODE = False

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
