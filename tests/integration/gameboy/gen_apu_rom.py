#!/usr/bin/env python3
"""Generates a minimal APU pitch ROM for tests/integration/gameboy/test_gameboy.py.

Two modes, both ROM-only 32 KB carts that configure one channel and then spin:

  square  channel 1, 50% duty, full volume, f = 131072/(2048-x)
  wave    channel 3, 100% level, 16 high / 16 low nibbles, f = 65536/(2048-x)

The resulting WAV's zero-crossing rate is an independent oracle for the
emulator's frequency synthesis (the differential tests only prove CFabric and
clang agree, not that either is in tune).
"""
import sys

def build(mode):
    rom = bytearray(32 * 1024)
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x50, 0x01])   # nop; jp 0x150
    code = bytearray()

    def emit(b): code.extend(b)
    def lda(v): emit([0x3E, v & 0xFF])                    # ld a,imm
    def ldh(n): emit([0xE0, n])                           # ldh (n),a
    def ldhl(v): emit([0x21, v & 0xFF, (v >> 8) & 0xFF])  # ld hl,imm16
    def jr(op, off): emit([op, off & 0xFF])

    lda(0x80); ldh(0x26)                                  # NR52: power on
    lda(0x77); ldh(0x24)                                  # NR50: max both sides
    if mode == "square":
        lda(0x11); ldh(0x25)                              # NR51: ch1 L+R
        lda(0x80); ldh(0x11)                              # duty 50%, length 0
        lda(0xF0); ldh(0x12)                              # vol 15, no envelope
        lda(0xD6); ldh(0x13)                              # x = 0x6D6 -> 439.8 Hz
        lda(0x86); ldh(0x14)                              # trigger, x high = 6
    else:
        lda(0x44); ldh(0x25)                              # NR51: ch3 L+R
        lda(0x80); ldh(0x1A)                              # NR30: DAC on
        lda(0x00); ldh(0x1B)                              # NR31: length 256
        lda(0x20); ldh(0x1C)                              # NR32: 100%
        # wave RAM: 8 bytes 0xFF then 8 bytes 0x00 = 16 high, 16 low nibbles
        ldhl(0xFF30)
        emit([0x06, 8])                                   # ld b,8
        lda(0xFF)
        emit([0x22])                                      # ld (hl+),a
        emit([0x05])                                      # dec b
        jr(0x20, -4)                                      # jr nz, -
        emit([0x06, 8])
        emit([0xAF])                                      # xor a
        emit([0x22])
        emit([0x05])
        jr(0x20, -4)
        lda(0x00); ldh(0x1D)                              # x = 0x600 -> 128 Hz
        lda(0x86); ldh(0x1E)                              # trigger, x high = 6
    jr(0x18, -2)                                          # jr -2: spin

    rom[0x150:0x150 + len(code)] = code
    rom[0x134:0x134 + 8] = b"APUPITCH"
    rom[0x147] = 0x00                                     # ROM only
    return bytes(rom)


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("square", "wave"):
        print("usage: gen_apu_rom.py square|wave out.gb", file=sys.stderr)
        raise SystemExit(2)
    with open(sys.argv[2], "wb") as f:
        f.write(build(sys.argv[1]))
