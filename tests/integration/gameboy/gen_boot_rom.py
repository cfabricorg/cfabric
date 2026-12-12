#!/usr/bin/env python3
"""Generates a synthetic boot/HALT regression ROM (ROM-only, 32 KB).

Two behaviours that broke real homebrew, checked from the ROM side:

  1. the documented DMG post-boot register file at PC=0x0100:
     LCDC=0x91, BGP=0xFC, OBP0/1=0xFF, SC=0x7E and STAT bit 7 set;
  2. HALT wake ordering with IME=1: the VBlank handler must run *before* the
     instruction after HALT, because that instruction reads the flag the
     handler sets.

Prints "Passed"/"Failed" over the serial port, so gb_cli's verdict and the
differential harness apply unchanged.
"""
import sys

def build():
    rom = bytearray(32 * 1024)
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x50, 0x01])       # nop; jp 0x150
    # VBlank handler: set C000=1 and return from interrupt. It deliberately
    # avoids touching A, so the main-line read after HALT is still observable.
    rom[0x40:0x46] = bytes([0x21, 0x00, 0xC0, 0x36, 0x01, 0xD9])

    code = bytearray()
    labels = {}
    fixups = []

    def emit(b): code.extend(b)
    def label(n): labels[n] = len(code)
    def lda(v): emit([0x3E, v & 0xFF])
    def ldh(n): emit([0xE0, n & 0xFF])
    def ldh_a(n): emit([0xF0, n & 0xFF])
    def ld_nn(n): emit([0xEA, n & 0xFF, (n >> 8) & 0xFF])
    def jp(name):
        pos = len(code); emit([0xC3, 0, 0]); fixups.append((pos + 1, name, -1))
    def jpcc(cc, name):                                       # 0 -> NZ, 8 -> Z
        pos = len(code); emit([0xC2 + cc, 0, 0]); fixups.append((pos + 1, name, -1))
    def jp_cc(op, name):                                      # explicit opcode
        pos = len(code); emit([op, 0, 0]); fixups.append((pos + 1, name, -1))

    def send(text):
        for ch in text:
            lda(ord(ch)); ldh(0x01)
            lda(0x81); ldh(0x02)
            ldh_a(0x02); emit([0xE6, 0x80])
            emit([0x20, 0xFA])                   # jr nz, back to ldh a,(SC)

    # --- post-boot registers ---
    ldh_a(0x40); emit([0xFE, 0x91]); jpcc(0, "bad")          # LCDC
    ldh_a(0x47); emit([0xFE, 0xFC]); jpcc(0, "bad")          # BGP
    ldh_a(0x48); emit([0xFE, 0xFF]); jpcc(0, "bad")          # OBP0
    ldh_a(0x49); emit([0xFE, 0xFF]); jpcc(0, "bad")          # OBP1
    ldh_a(0x02); emit([0xFE, 0x7E]); jpcc(0, "bad")          # SC
    ldh_a(0x41); emit([0xE6, 0x80]); jpcc(8, "bad")          # STAT bit 7

    # --- HALT wake ordering ---
    # Get just past a VBlank so the next one is a full frame away and fires
    # while the CPU is idling in HALT (not during the HALT instruction).
    label("w1"); ldh_a(0x44); emit([0xFE, 0x90]); jp_cc(0xDA, "w1")   # jp c, w1
    label("w2"); ldh_a(0x44); emit([0xFE, 0x90]); jp_cc(0xD2, "w2")   # jp nc, w2
    emit([0xAF]); ld_nn(0xC000)                              # flag = 0
    lda(0x01); ldh(0xFF)                                     # IE = VBlank
    emit([0xAF]); ldh(0x0F)                                  # IF = 0 (no pending)
    emit([0xFB])                                             # ei
    emit([0x76])                                             # halt
    # Under the old ordering this read ran before the handler set the flag.
    emit([0xFA, 0x00, 0xC0])                                 # ld a,(C000)
    emit([0xFE, 0x01]); jpcc(0, "bad")
    send("Passed\n")
    emit([0x18, 0xFE])
    label("bad")
    send("Failed\n")
    emit([0x18, 0xFE])

    base = 0x150
    for operand, name, nxt in fixups:
        target = base + labels[name]
        code[operand] = target & 0xFF
        code[operand + 1] = (target >> 8) & 0xFF
    rom[0x150:0x150 + len(code)] = code

    rom[0x147] = 0x00                                        # ROM only
    rom[0x134:0x13C] = b"BOOTTEST"
    return bytes(rom)

if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/boottest.gb"
    with open(out, "wb") as f:
        f.write(build())
    print("wrote", out)
