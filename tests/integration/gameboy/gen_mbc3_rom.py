#!/usr/bin/env python3
"""Generates a synthetic MBC3+RTC conformance ROM (128 KB, 8 banks, 32 KB RAM).

Checks, from the emulated hardware side:
  1. 0x2000 selects banks 1..7 and 0x4000 returns each bank's signature;
  2. writing bank 0 maps bank 1 (MBC3 never maps bank 0 at 0x4000);
  3. cart RAM banks 0/1 are independent after the 0x0A enable;
  4. the RTC latches: reads return the last latched copy, and a fresh latch
     after ~1.7 s of emulated time shows the seconds counter advanced;
  5. the halt bit freezes the clock, and clearing it resumes;
Prints "Passed"/"Failed" over serial (blargg protocol), so the existing CLI
verdict and differential harness apply unchanged.
"""
import sys

def build():
    rom = bytearray(128 * 1024)
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x00, 0x02])   # nop; jp 0x200
    code = bytearray()
    labels = {}
    fixups = []
    uniq = [0]

    def emit(b): code.extend(b)
    def here(): return len(code)
    def label(name): labels[name] = len(code)
    def lda(v): emit([0x3E, v & 0xFF])
    def ldh(n): emit([0xE0, n & 0xFF])
    def ldh_a(n): emit([0xF0, n & 0xFF])
    def ld_nn(n): emit([0xEA, n & 0xFF, (n >> 8) & 0xFF])
    def ld_a_nn(n): emit([0xFA, n & 0xFF, (n >> 8) & 0xFF])
    def ld_b(v): emit([0x06, v & 0xFF])
    def ld_bc(v): emit([0x01, v & 0xFF, (v >> 8) & 0xFF])
    def ld_de(v): emit([0x11, v & 0xFF, (v >> 8) & 0xFF])

    def jr(cc, name):
        pos = len(code)
        emit([(0x18 if cc == 8 else 0x20 + cc * 8), 0])
        fixups.append((pos + 1, name, pos + 2))

    def jp(name):
        pos = len(code)
        emit([0xC3, 0, 0])
        fixups.append((pos + 1, name, -1))

    def jpcc(cc, name):           # cc 0 -> NZ, 8 -> Z (adds 0xC2/0xCA)
        pos = len(code)
        emit([0xC2 + cc, 0, 0])
        fixups.append((pos + 1, name, -1))

    def send(text):
        for ch in text:
            lda(ord(ch)); ldh(0x01)
            lda(0x81); ldh(0x02)
            label("scwait%d" % uniq[0])
            ldh_a(0x02); emit([0xE6, 0x80])
            jr(0, "scwait%d" % uniq[0])
            uniq[0] += 1

    def delay(outer):
        # DE outer loop, BC 0xFFFF inner: ~0.437 s per outer unit.
        n = uniq[0]; uniq[0] += 1
        ld_de(outer)
        label("dout%d" % n)
        ld_bc(0xFFFF)
        label("din%d" % n)
        emit([0x0B])                      # dec bc
        emit([0x78])                      # ld a,b
        emit([0xB1])                      # or c
        jr(0, "din%d" % n)
        emit([0x1B])                      # dec de
        emit([0x7A])                      # ld a,d
        emit([0xB3])                      # or e
        jr(0, "dout%d" % n)

    def latch():
        lda(0x00); ld_nn(0x6000)
        lda(0x01); ld_nn(0x6000)

    def fail():
        jp("bad")

    # --- ROM banks 1..7 ---
    ld_b(1)
    label("bankloop")
    emit([0x78])                          # ld a,b
    ld_nn(0x2000)
    ld_a_nn(0x4000)
    emit([0x4F])                          # ld c,a
    emit([0x78])                          # ld a,b
    emit([0xC6, 0xA0])                    # add 0xA0
    emit([0xB9])                          # cp c
    jpcc(0, "bad")
    emit([0x04])                          # inc b
    emit([0x78])
    emit([0xFE, 8])
    jr(0, "bankloop")

    # --- bank 0 maps to bank 1 ---
    emit([0xAF])                          # xor a
    ld_nn(0x2000)
    ld_a_nn(0x4000)
    emit([0xFE, 0xA1])
    jpcc(0, "bad")

    # --- cart RAM banks ---
    lda(0x0A); ld_nn(0x0000)              # RAM enable
    emit([0xAF]); ld_nn(0x4000)           # RAM bank 0
    lda(0x11); ld_nn(0xA000)
    lda(0x01); ld_nn(0x4000)              # RAM bank 1
    lda(0x22); ld_nn(0xA000)
    ld_a_nn(0xA000); emit([0xFE, 0x22])
    jpcc(0, "bad")
    emit([0xAF]); ld_nn(0x4000)
    ld_a_nn(0xA000); emit([0xFE, 0x11])
    jpcc(0, "bad")

    # --- RTC: initial latched value is 0 ---
    lda(0x08); ld_nn(0x4000)              # RTC seconds
    latch()
    ld_a_nn(0xA000)
    emit([0xFE, 0x00])
    jpcc(0, "bad")
    ldh(0x80)                             # s0 = 0

    delay(4)                              # ~1.7 s

    ld_a_nn(0xA000)                       # still latched: must be 0
    emit([0xFE, 0x00])
    jpcc(0, "bad")

    latch()
    ld_a_nn(0xA000)                       # s1
    emit([0xFE, 0x00])
    jpcc(8, "bad")                        # must have advanced
    ldh(0x82)

    # --- halt freezes the clock ---
    lda(0x0C); ld_nn(0x4000)
    lda(0x40); ld_nn(0xA000)              # DH: halt
    lda(0x08); ld_nn(0x4000)              # back to seconds
    latch()
    ld_a_nn(0xA000)                       # h0
    ldh(0x83)
    delay(1)                              # ~0.44 s halted
    latch()
    ld_a_nn(0xA000)                       # h1
    ldh(0x84)
    ldh_a(0x83); emit([0x47])             # b = h0
    ldh_a(0x84); emit([0xB8])             # cp b
    jpcc(0, "bad")                        # must be equal

    # --- clearing halt resumes ---
    lda(0x0C); ld_nn(0x4000)
    emit([0xAF]); ld_nn(0xA000)           # clear halt
    lda(0x08); ld_nn(0x4000)
    delay(3)                              # ~1.3 s running
    latch()
    ld_a_nn(0xA000)                       # h2
    ldh(0x85)
    ldh_a(0x84); emit([0x47])             # b = h1
    ldh_a(0x85); emit([0xB8])             # cp b
    jpcc(8, "bad")                        # must differ

    send("Passed\n")
    emit([0x18, 0xFE])
    label("bad")
    send("Failed\n")
    emit([0x18, 0xFE])

    base = 0x200
    for operand, name, nxt in fixups:
        target = base + labels[name]
        if nxt < 0:
            code[operand] = target & 0xFF
            code[operand + 1] = (target >> 8) & 0xFF
            continue
        off = target - (base + nxt)
        assert -128 <= off <= 127, (name, off)
        code[operand] = off & 0xFF

    rom[0x200:0x200 + len(code)] = code
    rom[0x147] = 0x10                     # MBC3+TIMER+RAM+BATTERY
    rom[0x148] = 0x02                     # 128 KB
    rom[0x149] = 0x03                     # 32 KB cart RAM
    rom[0x134:0x134 + 8] = b"MBC3TEST"
    for bank in range(8):
        rom[bank * 0x4000] = (0xA0 + bank) & 0xFF
    return bytes(rom)

if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/mbc3test.gb"
    with open(out, "wb") as f:
        f.write(build())
    print("wrote", out)
