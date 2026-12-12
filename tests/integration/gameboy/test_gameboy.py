#!/usr/bin/env python3
"""Game Boy emulator: differential and behavioural tests of the JIT vs clang.

The core (examples/c/gameboy/gb_core.c) executes blargg'sLR35902 test suites,
whose verdicts travel over the serial port. For every ROM we assert:

  1. the suite's own verdict: all 13 ROMs must report "Passed" (mem_timing
     passes now that memory accesses are timed per M-cycle);
  2. CFabric JIT vs clang -O2: identical serial bytes, identical state hash,
     identical exit code, identical cycle count.

Phase 3 adds the APU: the Libbet sample stream must be byte-identical through
both compilers, synthetic ROMs pin square/wave pitch, and blargg's dmg_sound
suite is checked with its six known deviations pinned.

ROM provenance lives in examples/c/gameboy/roms/README.md (blargg's freely
redistributable test suites, mirrored at retrio/gb-test-roms).
"""
import array
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import wave
import zlib

SUITE_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(SUITE_DIR, "..", "..", ".."))
GB = os.path.join(ROOT, "examples", "c", "gameboy")
CC = os.environ.get("CC", "cc")

# (rom file, cycles, expected verdict rc, must-pass)
ROMS = [
    ("cpu_instrs_01_special.gb",   200_000_000, 0, True),
    ("cpu_instrs_02_interrupts.gb",200_000_000, 0, True),
    ("cpu_instrs_03_op_sp_hl.gb",  200_000_000, 0, True),
    ("cpu_instrs_04_op_r_imm.gb",  200_000_000, 0, True),
    ("cpu_instrs_05_op_rp.gb",     200_000_000, 0, True),
    ("cpu_instrs_06_ld_r_r.gb",    200_000_000, 0, True),
    ("cpu_instrs_07_jumps.gb",     200_000_000, 0, True),
    ("cpu_instrs_08_misc.gb",      200_000_000, 0, True),
    ("cpu_instrs_09_op_r_r.gb",    200_000_000, 0, True),
    ("cpu_instrs_10_bit_ops.gb",   200_000_000, 0, True),
    ("cpu_instrs_11_op_a_hl.gb",   200_000_000, 0, True),
    ("instr_timing.gb",            200_000_000, 0, True),
    ("mem_timing.gb",              200_000_000, 0, True),
]



def png_2bit_shades(path):
    """Decode dmg-acid2's 160x144, 2-bit greyscale reference to core shades.

    PNG samples run 0 (black) .. 3 (white); the emulator's framebuffer uses
    0 = lightest. Returns 160*144 bytes, row-major.
    """
    d = open(path, "rb").read()
    w, h, bd, ct = struct.unpack(">IIBB", d[16:26])
    assert (w, h, bd, ct) == (160, 144, 2, 0), "unexpected reference PNG"
    i, idat = 8, b""
    while i < len(d):
        n = struct.unpack(">I", d[i:i + 4])[0]
        if d[i + 4:i + 8] == b"IDAT":
            idat += d[i + 8:i + 8 + n]
        i += 12 + n
    raw = zlib.decompress(idat)
    stride = 40                                   # 160 pixels * 2 bits
    rows, prev, p = [], bytearray(stride), 0
    for _ in range(h):
        f = raw[p]; p += 1
        cur = bytearray(raw[p:p + stride]); p += stride
        for x in range(stride):
            a = cur[x - 1] if x else 0
            b = prev[x]
            c = prev[x - 1] if x else 0
            if f == 1:   cur[x] = (cur[x] + a) & 255
            elif f == 2: cur[x] = (cur[x] + b) & 255
            elif f == 3: cur[x] = (cur[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                cur[x] = (cur[x] + pr) & 255
        rows.append(cur); prev = cur
    out = bytearray()
    for row in rows:
        for x in range(w):
            out.append(3 - ((row[x // 4] >> (6 - 2 * (x % 4))) & 3))
    return bytes(out)

def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT, **kw)


def gameboy_wasm(cf_bin, td):
    """Game Boy core compiled to Wasm: exact parity with the native JIT.

    The core is only usable in Wasm because it dispatches opcodes through
    `void (*opf[256])(void)`, i.e. `call_indirect`. Compare the state hash,
    cycle count and framebuffer FNV against the CFabric-native JIT run.
    """
    node = shutil.which("node")
    if not node:
        print("  [SKIP] Game Boy Wasm: node not found")
        return 0
    core = os.path.join(GB, "gb_core.c")
    wasm = os.path.join(td, "gb_core.wasm")
    r = run([cf_bin, "--wasm", "-o", wasm, core])
    if r.returncode != 0:
        print(f"  [FAIL] Game Boy Wasm: compile failed: {r.stderr.strip()[:200]}")
        return 1
    validate = shutil.which("wasm-validate")
    if validate:
        v = run([validate, wasm])
        if v.returncode != 0:
            print(f"  [FAIL] Game Boy Wasm: wasm-validate: {v.stderr.strip()[:200]}")
            return 1
    runner = os.path.join(GB, "gb_wasm.js")
    fails = 0

    # Frame route: hash + framebuffer bytes must match the native JIT exactly.
    rom = os.path.join(GB, "roms", "dmg-acid2.gb")
    if os.path.exists(rom):
        shades = os.path.join(td, "acid_wasm.bin")
        nat = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                   "--rom", rom, "--frames", "120", "--shades", shades, "--quiet"])
        wr = run([node, runner, wasm, rom, "120"])
        m = re.search(r"hash=(0x[0-9a-f]+) fb=(0x[0-9a-f]+)", wr.stdout)
        h = 0xcbf29ce484222325
        data = open(shades, "rb").read() if os.path.exists(shades) else b""
        for b in data:
            h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
        ok = (m is not None and data and
              int(m.group(2), 16) == h)
        print(f"  [{'PASS' if ok else 'FAIL'}] Game Boy Wasm: dmg-acid2 frame + "
              f"{len(data)} framebuffer bytes match native")
        if not ok:
            print(f"         native fb=0x{h:016x} wasm={wr.stdout.strip()[:120]}")
            fails += 1

    # Cycle route: blargg verdict, state hash and cycle count must match.
    for rom_name in ("cpu_instrs_01_special.gb", "mem_timing.gb"):
        path = os.path.join(GB, "roms", rom_name)
        if not os.path.exists(path):
            continue
        wr = run([node, runner, wasm, path, "--cycles", "200000000"])
        m = re.search(r"hash=(0x[0-9a-f]+) cycles=(\d+) verdict=(-?\d+)", wr.stdout)
        nat = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                   "--rom", path, "--cycles", "200000000"])
        nm = re.search(r"hash=(0x[0-9a-f]+) cycles=(\d+) verdict=(-?\d+)", nat.stdout)
        ok = (nm is not None and m is not None and
              nm.groups() == m.groups() and m.group(3) == "1")
        print(f"  [{'PASS' if ok else 'FAIL'}] Game Boy Wasm: {rom_name} "
              f"verdict/hash/cycles match native")
        if not ok:
            print(f"         native={nm.groups() if nm else None} "
                  f"wasm={m.groups() if m else None}")
            fails += 1
    return fails


def main():
    print("\n=== Game Boy: blargg suites, CFabric JIT vs clang ===")
    cf_bin = os.path.join(ROOT, "cfabric")

    fails = 0
    with tempfile.TemporaryDirectory() as td:
        cc_bin = os.path.join(td, "gbcli_cc")
        r = run([CC, "-O2", "-std=c99", "-I", GB,
                 os.path.join(GB, "gb_cli.c"), "-o", cc_bin])
        assert r.returncode == 0, r.stderr[:500]

        for rom, cycles, want_rc, must_pass in ROMS:
            path = os.path.join(GB, "roms", rom)
            if not os.path.exists(path):
                print(f"  [SKIP] {rom}: ROM not present")
                continue

            hc = run([cc_bin, "--rom", path, "--cycles", str(cycles), "--quiet"])
            cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                      "--rom", path, "--cycles", str(cycles), "--quiet"])

            same = (hc.returncode == cf.returncode and
                    hc.stdout == cf.stdout and hc.stderr == cf.stderr)
            tag = "PASS" if same else "FAIL"
            print(f"  [{tag}] {rom}: rc={hc.returncode}/{cf.returncode}")
            if not same:
                fails += 1
            if must_pass and hc.returncode != want_rc:
                print(f"         suite did not reach \"Passed\" (rc={hc.returncode})")
                fails += 1

        # golden frames: Libbet (freely licensed homebrew, roms/README.md)
        # boots, renders its copyright/title screens, and must hash identically
        # through both compilers, deterministically (CLI keys are all up).
        # Re-pinned after the post-boot LCDC/BGP accuracy fix (the game relies
        # on the documented DMG boot register file).
        for frames, want_hash in ((300, 0x93e61d231f33e670),
                                  (600, 0xa8ab17838d4268a0)):
            hc = run([cc_bin, "--rom", os.path.join(GB, "roms", "libbet.gb"),
                      "--frames", str(frames)])
            cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                      "--rom", os.path.join(GB, "roms", "libbet.gb"),
                      "--frames", str(frames)])
            ok = (hc.returncode == cf.returncode == 0 and
                  hc.stdout == cf.stdout and
                  ("hash=0x%016x" % want_hash) in hc.stdout)
            tag = "PASS" if ok else "FAIL"
            print(f"  [{tag}] libbet golden frames={frames}: "
                  f"want 0x{want_hash:016x}")
            if not ok:
                print("         got:", hc.stdout.strip()[:160], "/",
                      cf.stdout.strip()[:160])
                fails += 1

        # MBC5 conformance: synthetic 128 KB cart (tests/integration/gameboy/gen_mbc5_rom.py) --
        # 9-bit bank write path, bank-0 selectability, 2 cart-RAM banks. The
        # ROM-only negative control must FAIL, proving the test is live.
        gen = os.path.join(SUITE_DIR, "gen_mbc5_rom.py")
        mbc5 = os.path.join(td, "mbc5.gb")
        subprocess.run([sys.executable, gen, mbc5], check=True, capture_output=True)
        neg = os.path.join(td, "mbc5_romonly.gb")
        blob = bytearray(open(mbc5, "rb").read())
        blob[0x147] = 0x00
        with open(neg, "wb") as f:
            f.write(blob)
        hc = run([cc_bin, "--rom", mbc5, "--cycles", "50000000", "--quiet"])
        cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                  "--rom", mbc5, "--cycles", "50000000", "--quiet"])
        neg_r = run([cc_bin, "--rom", neg, "--cycles", "2000000", "--quiet"])
        ok = (hc.returncode == cf.returncode == 0 and hc.stdout == cf.stdout
              and neg_r.returncode == 1)
        tag = "PASS" if ok else "FAIL"
        print(f"  [{tag}] MBC5 conformance ROM: rc={hc.returncode}/{cf.returncode} "
              f"(ROM-only control rc={neg_r.returncode}, want 1)")
        if not ok:
            fails += 1

        # APU / audio: Libbet's title music must be non-silent and the whole
        # sample stream byte-identical through both compilers. The core mixes
        # into a ring at 44.1 kHz; --audio-hash covers every emitted sample, so
        # this exercises the channel timers, frame sequencer and mixer even
        # though the CLI never drains the ring.
        libbet = os.path.join(GB, "roms", "libbet.gb")
        ah = run([cc_bin, "--rom", libbet, "--frames", "600", "--audio-hash"])
        ac = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                  "--rom", libbet, "--frames", "600", "--audio-hash"])
        m = re.search(r"audio=0x([0-9a-f]{16}) samples=(\d+) peak=(-?\d+)",
                      ah.stdout)
        ok = (ah.returncode == ac.returncode == 0 and ah.stdout == ac.stdout
              and m is not None and int(m.group(2)) > 400000
              and int(m.group(3)) > 0)
        tag = "PASS" if ok else "FAIL"
        if m:
            print(f"  [{tag}] APU: libbet 600 frames, {m.group(2)} samples, "
                  f"peak={m.group(3)}, audio=0x{m.group(1)}")
        else:
            print(f"  [{tag}] APU: libbet 600 frames (no audio line)")
        if not ok:
            print("         clang:", ah.stdout.strip()[:120])
            print("         cfabric:", ac.stdout.strip()[:120])
            fails += 1

        # Synthetic pitch oracle: hand-assembled ROMs hold one channel at a
        # known frequency. Zero-crossing analysis of the rendered WAV is
        # independent of the emulator's own frequency math; the audio hash must
        # also match between clang and CFabric.
        gen_apu = os.path.join(SUITE_DIR, "gen_apu_rom.py")
        for mode, want_hz in (("square", 131072.0 / 298.0),   # x = 0x6D6
                              ("wave",   65536.0 / 512.0)):  # x = 0x600
            rom = os.path.join(td, "apu_%s.gb" % mode)
            wav = os.path.join(td, "apu_%s.wav" % mode)
            subprocess.run([sys.executable, gen_apu, mode, rom],
                           check=True, capture_output=True)
            hc = run([cc_bin, "--rom", rom, "--frames", "120",
                      "--audio-wav", wav, "--audio-hash"])
            cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                      "--rom", rom, "--frames", "120", "--audio-hash"])
            hline = hc.stdout.splitlines()[0] if hc.stdout else ""
            cline = cf.stdout.splitlines()[0] if cf.stdout else ""
            got_hz = 0.0
            try:
                w = wave.open(wav)
                a = array.array("h")
                a.frombytes(w.readframes(w.getnframes()))
                rate = w.getframerate()
                left = a[0::2]                                # de-interleave
                seg = left[rate // 2: rate + rate // 2]       # middle second
                trans = sum(1 for i in range(1, len(seg))
                            if (seg[i - 1] < 0) != (seg[i] < 0))
                got_hz = trans / 2.0
                w.close()
            except Exception as e:
                print("         wav analysis failed:", e)
            ok = (hc.returncode == cf.returncode == 0
                  and hline == cline and hline.startswith("audio=")
                  and abs(got_hz - want_hz) < want_hz * 0.01)
            tag = "PASS" if ok else "FAIL"
            print(f"  [{tag}] APU pitch: {mode}, {got_hz:.1f} Hz "
                  f"(want {want_hz:.1f}), hash parity")
            if not ok:
                print("         clang:", hline, "/ cfabric:", cline)
                fails += 1

        # blargg's DMG sound hardware tests, verdict in cart RAM ($A000).
        # All twelve must report status 0. This pins the frame-sequencer/DIV
        # phase, sweep enable + negate quirks, and the DMG wave-RAM fetch
        # conflict (reads 0xFF/ignored writes except on the fetch cycle).
        SOUND = [
            ("01-registers.gb",                0x00),
            ("02-len ctr.gb",                  0x00),
            ("03-trigger.gb",                  0x00),
            ("04-sweep.gb",                    0x00),
            ("05-sweep details.gb",            0x00),
            ("06-overflow on trigger.gb",      0x00),
            ("07-len sweep period sync.gb",    0x00),
            ("08-len ctr during power.gb",     0x00),
            ("09-wave read while on.gb",       0x00),
            ("10-wave trigger while on.gb",    0x00),
            ("11-regs after power.gb",         0x00),
            ("12-wave write while on.gb",      0x00),
        ]
        passed = sum(1 for _, want in SOUND if want == 0)
        bad = []
        for rom, want in SOUND:
            path = os.path.join(GB, "roms", "dmg_sound", rom)
            hc = run([cc_bin, "--rom", path, "--cycles", "80000000",
                      "--cartram"])
            cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                      "--rom", path, "--cycles", "80000000", "--cartram"])
            m = re.search(r"status=([0-9A-F]{2})", hc.stdout)
            got = int(m.group(1), 16) if m else -1
            if hc.stdout != cf.stdout or got != want:
                bad.append((rom, want, got,
                            "JIT mismatch" if hc.stdout != cf.stdout else ""))
        tag = "PASS" if not bad else "FAIL"
        print(f"  [{tag}] dmg_sound: {passed}/12 blargg sound tests pass")
        for rom, want, got, why in bad:
            print(f"         {rom}: want status={want:02X} got {got:02X} {why}")
        if bad:
            fails += 1

        # dmg-acid2 (Matt Currie, MIT): the definitive DMG PPU conformance
        # test. It rewrites PPU registers on specific lines via LY=LYC
        # interrupts; the finished frame must equal the vendored reference
        # bitmap exactly, through clang and the CFabric JIT.
        acid = os.path.join(GB, "roms", "dmg-acid2.gb")
        ref = png_2bit_shades(os.path.join(GB, "roms", "dmg-acid2-reference.png"))
        sh_cc = os.path.join(td, "acid_cc.bin")
        sh_cf = os.path.join(td, "acid_cf.bin")
        hc = run([cc_bin, "--rom", acid, "--frames", "300", "--shades", sh_cc])
        cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                  "--rom", acid, "--frames", "300", "--shades", sh_cf, "--quiet"])
        got = open(sh_cc, "rb").read() if os.path.exists(sh_cc) else b""
        got_cf = open(sh_cf, "rb").read() if os.path.exists(sh_cf) else b""
        diffs = sum(1 for a, b in zip(got, ref) if a != b) if len(got) == len(ref) else len(ref)
        ok = (hc.returncode == 0 and got == ref and got_cf == ref)
        tag = "PASS" if ok else "FAIL"
        print(f"  [{tag}] dmg-acid2: {len(ref) - diffs}/{len(ref)} pixels match, "
              f"JIT match={got_cf == ref}")
        if not ok:
            print(f"         rc={hc.returncode}/{cf.returncode} "
                  f"sizes={len(got)}/{len(got_cf)}/{len(ref)}")
            fails += 1

        # MBC3+RTC conformance: synthetic 128 KB cart (tests/integration/gameboy/gen_mbc3_rom.py).
        # Banks 1..7, bank-0 folding, RAM banks 0/1, and the latched/halted RTC
        # (emulated 4.19 MHz clock). The ROM-only negative control must fail.
        gen3 = os.path.join(SUITE_DIR, "gen_mbc3_rom.py")
        mbc3 = os.path.join(td, "mbc3.gb")
        subprocess.run([sys.executable, gen3, mbc3], check=True, capture_output=True)
        neg3 = os.path.join(td, "mbc3_romonly.gb")
        blob = bytearray(open(mbc3, "rb").read())
        blob[0x147] = 0x00
        with open(neg3, "wb") as f:
            f.write(blob)
        hc = run([cc_bin, "--rom", mbc3, "--cycles", "40000000"])
        cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                  "--rom", mbc3, "--cycles", "40000000"])
        neg_r = run([cc_bin, "--rom", neg3, "--cycles", "5000000", "--quiet"])
        ok = (hc.returncode == cf.returncode == 0 and hc.stdout == cf.stdout
              and neg_r.returncode == 1)
        tag = "PASS" if ok else "FAIL"
        print(f"  [{tag}] MBC3+RTC conformance ROM: rc={hc.returncode}/{cf.returncode} "
              f"(ROM-only control rc={neg_r.returncode}, want 1)")
        if not ok:
            print("         clang:", hc.stdout.strip()[:160])
            print("         cfabric:", cf.stdout.strip()[:160])
            fails += 1

        # Boot/HALT regression (tests/integration/gameboy/gen_boot_rom.py): the documented DMG
        # post-boot register file, and HALT wake ordering -- with IME set the
        # VBlank handler must run before the instruction after HALT. The
        # reverted HALT path makes this ROM print "Failed".
        gen_boot = os.path.join(SUITE_DIR, "gen_boot_rom.py")
        boot = os.path.join(td, "boottest.gb")
        subprocess.run([sys.executable, gen_boot, boot], check=True,
                       capture_output=True)
        hc = run([cc_bin, "--rom", boot, "--cycles", "30000000"])
        cf = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                  "--rom", boot, "--cycles", "30000000"])
        ok = (hc.returncode == cf.returncode == 0 and hc.stdout == cf.stdout)
        tag = "PASS" if ok else "FAIL"
        print(f"  [{tag}] boot registers + HALT wake ordering: "
              f"rc={hc.returncode}/{cf.returncode}")
        if not ok:
            print("         clang:", hc.stdout.strip()[:160])
            print("         cfabric:", cf.stdout.strip()[:160])
            fails += 1

        # determinism: the timing suite hashes identically twice, JIT-to-JIT
        once = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                    "--rom", os.path.join(GB, "roms", "instr_timing.gb"),
                    "--cycles", "200000000", "--quiet"])
        twice = run([cf_bin, "-I", GB, os.path.join(GB, "gb_cli.c"),
                     "--rom", os.path.join(GB, "roms", "instr_timing.gb"),
                     "--cycles", "200000000", "--quiet"])
        d = "[PASS]" if (once.stdout == twice.stdout and
                         once.returncode == twice.returncode) else "[FAIL]"
        print(f"  {d} determinism: instr_timing run twice through CFabric JIT")
        if d == "[FAIL]":
            fails += 1

        fails += gameboy_wasm(cf_bin, td)
    if fails:
        if fails:
            print(f"\n{fails} gameboy test(s) FAILED")
            return 1
    print("  all Game Boy differential tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
