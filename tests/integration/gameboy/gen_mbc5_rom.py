#!/usr/bin/env python3
"""Generates a synthetic MBC5 conformance ROM (128 KB, 8 banks, 32 KB cart RAM).

Checks, from the emulated hardware side:
  1. 0x2000/0x3000 select banks 1..7 and reads at 0x4000 return each bank's
     signature byte (0xA0 + bank);
  2. bank 0 is selectable at 0x4000 (MBC5 allows it, MBC1 does not);
  3. cart RAM banks 0 and 1 are independent after the 0x0A enable.
Prints "Passed" or "Failed" over serial (blargg protocol), so the existing
CLI verdict and the differential test harness apply unchanged.
"""
import sys

def build():
    rom = bytearray(128 * 1024)
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x00, 0x02])   # nop; jp 0x200
    code = bytearray()
    labels = {}
    fixups = []

    def emit(b): code.extend(b)
    def jp(label):
        pos = len(code)
        emit([0xC2, 0, 0])      # JP NZ -- these replace out-of-range JR NZ
        fixups.append((pos + 1, label, -1))     # absolute 16-bit fixup
    def jr(cc, label):
        pos = len(code)
        emit([(0x18 if cc == 8 else 0x20 + cc * 8), 0])
        fixups.append((pos + 1, label, pos + 2))     # operand at pos+1, next at pos+2
    def send(text):
        for ch in text:
            emit([0x3E, ord(ch), 0xE0, 1, 0x3E, 0x81, 0xE0, 2])
            # wait for the transfer to complete (SC bit7 clears on hardware
            # after ~4096 cycles): ldh a,(2); and $80; jr nz,-5
            emit([0xF0, 2, 0xE6, 0x80, 0x20, 0xFA])

    emit([0x06, 1])                                  # ld b,1
    labels['loop'] = len(code)
    emit([0x78])                                     # ld a,b
    emit([0xEA, 0x00, 0x20])                         # ld [0x2000],a
    emit([0xAF])                                     # xor a
    emit([0xEA, 0x00, 0x30])                         # ld [0x3000],a
    emit([0xFA, 0x00, 0x40])                         # ld a,[0x4000]
    emit([0x4F])                                     # ld c,a
    emit([0x78])                                     # ld a,b
    emit([0xC6, 0xA0])                               # add 0xA0
    emit([0xB9])                                     # cp c
    jp('bad')
    emit([0x04])                                     # inc b
    emit([0x78])                                     # ld a,b
    emit([0xFE, 8])                                  # cp 8
    jr(0, 'loop')

    emit([0xAF])                                     # bank 0 at 0x4000
    emit([0xEA, 0x00, 0x20])                         # ld [0x2000],a
    emit([0xFA, 0x00, 0x40])
    emit([0xFE, 0xA0])
    jp('bad')

    emit([0x3E, 0x0A])                               # RAM enable
    emit([0xEA, 0x00, 0x00])
    emit([0xAF])                                     # RAM bank 0
    emit([0xEA, 0x00, 0x40])
    emit([0x3E, 0x11])
    emit([0xEA, 0x00, 0xA0])                         # [A000] = 0x11
    emit([0x3E, 0x01])                               # RAM bank 1
    emit([0xEA, 0x00, 0x40])
    emit([0x3E, 0x22])
    emit([0xEA, 0x00, 0xA0])                         # [A000] = 0x22
    emit([0xFA, 0x00, 0xA0])
    emit([0xFE, 0x22])
    jp('bad')
    emit([0xAF])                                     # back to RAM bank 0
    emit([0xEA, 0x00, 0x40])
    emit([0xFA, 0x00, 0xA0])
    emit([0xFE, 0x11])
    jp('bad')

    send("Passed\n")
    emit([0x18, 0xFE])                               # idle
    labels['end'] = len(code)
    labels['bad'] = len(code)
    send("Failed\n")
    emit([0x18, 0xFE])                               # idle

    base = 0x200
    for operand, label, nxt in fixups:
        target = base + labels[label]
        if nxt < 0:
            code[operand] = target & 0xFF
            code[operand + 1] = (target >> 8) & 0xFF
            continue
        off = target - (base + nxt)
        assert -128 <= off <= 127, (label, off)
        code[operand] = off & 0xFF

    rom[0x200:0x200 + len(code)] = code
    rom[0x0147] = 0x1B                               # MBC5 + RAM + battery
    rom[0x0149] = 0x02                               # 32 KB cart RAM
    for i, ch in enumerate(b"MBC5TEST"):
        rom[0x0134 + i] = ch
    # bank signatures
    for bank in range(8):
        rom[bank * 0x4000] = (0xA0 + bank) & 0xFF
    return bytes(rom)

if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/mbc5test.gb"
    with open(out, "wb") as f:
        f.write(build())
    print("wrote", out)
