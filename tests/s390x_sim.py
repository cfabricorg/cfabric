#!/usr/bin/env python3
"""Minimal s390x user-mode interpreter for CFabric's ELF64 images.

This is a test harness, not an emulator: it implements exactly the integer
instruction subset the s390x bitstream emitter produces, plus the Linux
syscalls used by the freestanding entry stub (read/write/exit_group).  It lets
the backend be exercised on hosts without qemu-s390x (macOS has no user-mode
QEMU build) and doubles as executable documentation of the ABI.

Usage: s390x_sim.py <elf> [args...]
Standalone CFabric z/OS images enter through the main parameter-list wrapper.
Exit status is the guest exit code; guest stdout goes to stdout.
"""
import struct
import sys

MASK64 = (1 << 64) - 1
MEMSIZE = 128 << 20
MASKMEM = MEMSIZE - 1
# IBM-1047 differs from Python's cp037 in these four ASCII mappings.
ZOS_TEXT = bytes(range(128)).decode("ascii").encode("cp037")
ZOS_TEXT = ZOS_TEXT.translate(bytes.maketrans(b"\x25\xba\xbb\xb0", b"\x15\xad\xbd\x5f")) + bytes(range(128, 256))


def s64(v):
    v &= MASK64
    return v - (1 << 64) if v & (1 << 63) else v


def sext(v, bits):
    sign = 1 << (bits - 1)
    return (((v & (2 * sign - 1)) ^ sign) - sign) & MASK64


class CPU:
    def __init__(self, image, argv):
        self.mem = bytearray(MEMSIZE)
        self.r = [0] * 16
        self.f = [0] * 16
        self.cc = 0
        self.pc = 0
        self.out = bytearray()
        self.stdin = b""
        self.load(image)
        self.zos = image[7] == 255
        sp = 0x800000
        argc = len(argv)
        self.store64(sp, argc)
        for i, a in enumerate(argv):
            arg = a.encode()
            if self.zos:
                arg = arg.translate(ZOS_TEXT)
            self.store64(sp + 8 + 8 * i, self.alloc(arg + b"\0"))
        self.store64(sp + 8 + 8 * argc, 0)
        self.r[15] = sp

    # ---- memory ---------------------------------------------------------
    def alloc(self, data):
        addr = getattr(self, "heap", 0x4000000)
        self.mem[addr:addr + len(data)] = data
        self.heap = addr + len(data) + 16
        return addr

    def load(self, data):
        if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 2:
            raise SystemExit("not a big-endian ELF64 image")
        e_entry, e_phoff, e_shoff, = struct.unpack_from(">QQQ", data, 24)
        e_phnum = struct.unpack_from(">H", data, 56)[0]
        self.pc = e_entry
        self.dynamic = None
        for i in range(e_phnum):
            off = e_phoff + i * 56
            p_type, _, p_offset, p_vaddr, _, p_filesz, p_memsz, alignment = \
                struct.unpack_from(">IIQQQQQQ", data, off)
            if p_type == 1:
                if alignment > 1 and (p_offset - p_vaddr) % alignment:
                    raise ValueError("incongruent PT_LOAD file and virtual addresses")
                if p_filesz > p_memsz or p_offset + p_filesz > len(data):
                    raise ValueError("invalid PT_LOAD size")
            if p_type == 1 and p_filesz:
                self.mem[p_vaddr:p_vaddr + p_filesz] = data[p_offset:p_offset + p_filesz]
            if p_type == 1 and p_memsz > p_filesz:
                self.mem[p_vaddr + p_filesz:p_vaddr + p_memsz] = b"\0" * (p_memsz - p_filesz)
            if p_type == 2:
                self.dynamic = (p_vaddr, p_filesz)

    def bind_imports(self, libraries):
        """Bind side-deck imports using {DLL: {name: guest address}}."""
        if self.dynamic is None:
            return
        start, size = self.dynamic
        tags, needed = {}, []
        for p in range(start, start + size, 16):
            tag, value = struct.unpack_from(">QQ", self.mem, p)
            if not tag:
                break
            if tag == 1:
                needed.append(value)
            else:
                tags[tag] = value

        def name(offset):
            pos = tags[5] + offset
            return self.mem[pos:self.mem.index(0, pos, tags[5] + tags[10])].decode("ascii")

        exports = {}
        for dll in needed:
            for symbol, address in libraries[name(dll)].items():
                exports.setdefault(symbol, address)
        if tags[9] != 24 or tags[11] != 24 or tags[8] % 24:
            raise ValueError("invalid ELF64 dynamic table")
        buckets, chains = struct.unpack_from(">QQ", self.mem, tags[4])
        if not buckets or chains * 24 != tags[4] - tags[6]:
            raise ValueError("invalid s390x DT_HASH symbol count")
        for p in range(tags[7], tags[7] + tags[8], 24):
            addr, symbol, kind, addend = struct.unpack_from(">QIIq", self.mem, p)
            if symbol >= chains:
                raise ValueError("dynamic symbol outside hash table")
            offset = self.load32(tags[6] + 24 * symbol)
            value = exports[name(offset)] + addend
            if kind == 22:  # R_390_64
                self.store64(addr, value)
            elif kind == 19:  # R_390_PC32DBL
                delta = value - addr
                if delta % 2 or not -(1 << 32) <= delta < (1 << 32):
                    raise ValueError("invalid R_390_PC32DBL displacement")
                self.store32(addr, delta // 2)
            else:
                raise ValueError(f"unsupported runtime relocation {kind}")

    def load8(self, a): return self.mem[a & MASKMEM]
    def load16(self, a):
        a &= MASKMEM
        return (self.mem[a] << 8) | self.mem[a + 1]
    def load32(self, a):
        a &= MASKMEM
        return int.from_bytes(self.mem[a:a + 4], "big")
    def load64(self, a):
        a &= MASKMEM
        return int.from_bytes(self.mem[a:a + 8], "big")
    def store8(self, a, v):
        self.mem[a & MASKMEM] = v & 0xFF
    def store16(self, a, v):
        a &= MASKMEM
        self.mem[a:a + 2] = (v & 0xFFFF).to_bytes(2, "big")
    def store32(self, a, v):
        a &= MASKMEM
        self.mem[a:a + 4] = (v & 0xFFFFFFFF).to_bytes(4, "big")
    def store64(self, a, v):
        a &= MASKMEM
        self.mem[a:a + 8] = (v & MASK64).to_bytes(8, "big")

    def run_zos(self):
        """Call the standalone main wrapper with argc, argv and empty envp."""
        sp = self.r[15]
        argv = sp + 8
        self.store64(0x1000, sp + 4)  # low word of argc
        self.store64(0x1008, 0x1020)
        self.store64(0x1010, (1 << 63) | 0x1028)
        self.store64(0x1020, argv)
        self.store64(0x1028, argv + 8 * self.load64(sp))
        self.r[1], self.r[14], self.r[15] = 0x1000, 0x2000, 0
        return self.run(return_pc=self.r[14])

    # ---- instruction fetch ----------------------------------------------
    def run(self, return_pc=None):
        steps = 0
        while True:
            if self.pc == return_pc:
                return self.r[15]  # experimental z/OS wrapper returned to caller
            steps += 1
            if steps > 20_000_000:
                raise SystemExit("s390x_sim: instruction limit")
            pc = self.pc
            op = self.load8(pc)
            if op == 0xA7:
                self.exec_a7()
            elif op == 0xB3 and self.load8(pc + 1) in (0xC1, 0xCD):
                regs = self.load8(pc + 3)
                dst, src = regs >> 4, regs & 15
                if self.load8(pc + 1) == 0xC1:
                    self.f[dst] = self.r[src]  # LDGR
                else:
                    self.r[dst] = self.f[src]  # LGDR
                self.pc += 4
            elif op == 0xB9:
                self.exec_b9()
            elif op == 0xE3:
                self.exec_e3()
            elif op == 0xEB:
                self.exec_eb()
            elif op == 0xC0:
                self.exec_c0()
            elif op == 0xC2:
                self.exec_c2()
            elif op == 0x1A:  # AR, signed 32-bit add preserving the upper word
                regs = self.load8(pc + 1)
                dst, src = regs >> 4, regs & 15
                a, b = self.r[dst], self.r[src]
                result = s64(sext(a, 32)) + s64(sext(b, 32))
                self.r[dst] = (a & 0xFFFFFFFF00000000) | (result & 0xFFFFFFFF)
                self.cc = 3 if not -(1 << 31) <= result < (1 << 31) else (
                    0 if not result else 1 if result < 0 else 2)
                self.pc += 2
            elif op == 0x07:
                m = self.load8(pc + 1) >> 4
                r = self.load8(pc + 1) & 15
                self.pc += 2
                if r and self.cond(m):
                    self.pc = self.r[r]
            elif op == 0x0D:
                b = self.load8(pc + 1)
                r1, r2 = b >> 4, b & 15
                self.pc = self.r[r2] if r2 else pc + 2
                self.r[r1] = pc + 2
            elif op == 0x0A:
                self.pc += 2
                if not self.svc():
                    return self.r[2] & 0xFF
            else:
                raise SystemExit(f"s390x_sim: unknown opcode {op:02x} at {pc:x}")

    def svc(self):
        nr = self.r[1]
        if nr == 4:
            self.out += bytes(self.mem[self.r[3]:self.r[3] + self.r[4]])
            self.r[2] = self.r[4]
            return True
        if nr == 3:
            n = self.r[4]
            data = self.stdin[:n]
            self.stdin = self.stdin[len(data):]
            self.mem[self.r[3]:self.r[3] + len(data)] = data
            self.r[2] = len(data)
            return True
        if nr in (1, 248):
            return False
        raise SystemExit(f"s390x_sim: syscall {nr} not implemented")

    # ---- conditions -------------------------------------------------------
    def cond(self, m):
        cc = self.cc
        return bool(m & (1 << (3 - cc)))

    def setcc(self, v):
        self.cc = v

    def signed_result(self, reg, value):
        self.r[reg] = value & MASK64
        if value != s64(value):
            self.cc = 3
        else:
            self.cc = 0 if value == 0 else (1 if value < 0 else 2)

    # ---- RI (A7) ----------------------------------------------------------
    def exec_a7(self):
        pc = self.pc
        b1 = self.load8(pc + 1)
        r1, op2 = b1 >> 4, b1 & 15
        imm = self.load16(pc + 2)
        simm = imm - 0x10000 if imm & 0x8000 else imm
        self.pc += 4
        if op2 == 0x09: self.r[r1] = simm & MASK64
        elif op2 == 0x0B:
            self.signed_result(r1, s64(self.r[r1]) + simm)
        elif op2 == 0x0F:
            self.setcc(0 if s64(self.r[r1]) == simm else (1 if s64(self.r[r1]) < simm else 2))
        else:
            raise SystemExit(f"s390x_sim: A7/{op2:x} not implemented")

    # ---- RRE (B9) ---------------------------------------------------------
    def exec_b9(self):
        pc = self.pc
        op2 = self.load8(pc + 1)
        r1, r2 = self.load8(pc + 3) >> 4, self.load8(pc + 3) & 15
        a, b = self.r[r1], self.r[r2]
        if op2 in (0x0D, 0x83, 0x86, 0x87) and r1 & 1:
            raise SystemExit(f"s390x_sim: invalid register pair r{r1} at {pc:x}")
        self.pc += 4
        if op2 == 0x04: self.r[r1] = b
        elif op2 == 0x02: self.signed_result(r1, s64(b))
        elif op2 == 0x08: self.signed_result(r1, s64(a) + s64(b))
        elif op2 == 0x09: self.signed_result(r1, s64(a) - s64(b))
        elif op2 in (0x0A, 0x0B):
            result = a + b if op2 == 0x0A else a - b
            carry = result > MASK64 if op2 == 0x0A else result >= 0
            self.r[r1] = result & MASK64
            self.cc = 2 * carry + bool(self.r[r1])
        elif op2 == 0x0C: self.r[r1] = (s64(a) * s64(b)) & MASK64
        elif op2 in (0x0D, 0x87):
            lo = self.r[r1 + 1]
            if op2 == 0x0D:  # DSGR: signed 64-bit dividend, truncate toward zero
                x, y = s64(lo), s64(b)
                q = abs(x) // abs(y)
                if (x < 0) != (y < 0):
                    q = -q
                rem = x - q * y
            else:            # DLGR: unsigned 128-bit dividend
                q, rem = divmod((a << 64) | lo, b)
            self.r[r1], self.r[r1 + 1] = rem & MASK64, q & MASK64
        elif op2 == 0x86:
            prod = self.r[r1 + 1] * b
            self.r[r1] = (prod >> 64) & MASK64
            self.r[r1 + 1] = prod & MASK64
        elif op2 in (0x80, 0x81, 0x82):
            self.r[r1] = (a & b) if op2 == 0x80 else (a | b) if op2 == 0x81 else (a ^ b)
            self.cc = int(self.r[r1] != 0)
        elif op2 == 0x20: self.setcc(0 if s64(a) == s64(b) else (1 if s64(a) < s64(b) else 2))
        elif op2 == 0x21: self.setcc(0 if a == b else (1 if a < b else 2))
        elif op2 == 0x14: self.r[r1] = sext(b, 32)
        elif op2 == 0x16: self.r[r1] = b & 0xFFFFFFFF
        elif op2 == 0x06: self.r[r1] = sext(b, 8)
        elif op2 == 0x84: self.r[r1] = b & 0xFF
        elif op2 == 0x07: self.r[r1] = sext(b, 16)
        elif op2 == 0x85: self.r[r1] = b & 0xFFFF
        elif op2 == 0x83:
            self.r[r1] = 64 - b.bit_length()
            self.r[r1 + 1] = b ^ (1 << (b.bit_length() - 1)) if b else 0
            self.cc = 2 if b else 0
        else:
            raise SystemExit(f"s390x_sim: B9/{op2:02x} not implemented")

    # ---- RXY (E3) ---------------------------------------------------------
    def exec_e3(self):
        pc = self.pc
        op2 = self.load8(pc + 5)
        r1, x2 = self.load8(pc + 1) >> 4, self.load8(pc + 1) & 15
        lo = self.load32(pc + 2)
        b = (lo >> 24) & 0xFF
        b2 = b >> 4
        d = ((b & 15) << 8) | ((lo >> 16) & 0xFF) | (((lo >> 8) & 0xFF) << 12)
        if d & 0x80000: d -= 0x100000
        addr = ((self.r[b2] if b2 else 0) + (self.r[x2] if x2 else 0) + d) & MASK64
        self.pc += 6
        if op2 == 0x04: self.r[r1] = self.load64(addr)
        elif op2 == 0x24: self.store64(addr, self.r[r1])
        elif op2 == 0x58: self.r[r1] = (self.r[r1] & 0xFFFFFFFF00000000) | self.load32(addr)
        elif op2 == 0x50: self.store32(addr, self.r[r1])
        elif op2 == 0x90: self.r[r1] = self.load8(addr)
        elif op2 == 0x91: self.r[r1] = self.load16(addr)
        elif op2 == 0x77: self.r[r1] = sext(self.load8(addr), 8)
        elif op2 == 0x15: self.r[r1] = sext(self.load16(addr), 16)
        elif op2 == 0x14: self.r[r1] = sext(self.load32(addr), 32)
        elif op2 == 0x16: self.r[r1] = self.load32(addr)
        elif op2 == 0x72: self.store8(addr, self.r[r1])
        elif op2 == 0x70: self.store16(addr, self.r[r1])
        elif op2 == 0x71: self.r[r1] = addr
        else:
            raise SystemExit(f"s390x_sim: E3/{op2:02x} not implemented")

    # ---- RSY (EB) ---------------------------------------------------------
    def exec_eb(self):
        pc = self.pc
        op2 = self.load8(pc + 5)
        b = self.load8(pc + 1)
        r1, r3 = b >> 4, b & 15
        lo = self.load32(pc + 2)
        b2 = (lo >> 28) & 15
        d = (((lo >> 24) & 15) << 8) | ((lo >> 16) & 0xFF) | (((lo >> 8) & 0xFF) << 12)
        sh = ((self.r[b2] if b2 else 0) + d) & 63
        self.pc += 6
        val = self.r[r3]
        if op2 in (0x14, 0x30):  # CSY / CSG
            addr = ((self.r[b2] if b2 else 0) + sext(d, 20)) & MASK64
            width = 4 if op2 == 0x14 else 8
            if addr % width:
                raise SystemExit("unaligned s390x compare and swap")
            mask = (1 << (width * 8)) - 1
            old = self.load32(addr) if width == 4 else self.load64(addr)
            self.cc = int(old != (self.r[r1] & mask))
            if self.cc:
                self.r[r1] = (self.r[r1] & ~mask) | old
            elif width == 4:
                self.store32(addr, val & mask)
            else:
                self.store64(addr, val)
        elif op2 == 0x0D: self.r[r1] = (val << sh) & MASK64
        elif op2 == 0x0C: self.r[r1] = val >> sh
        elif op2 == 0x0A: self.signed_result(r1, s64(val) >> sh)
        else:
            raise SystemExit(f"s390x_sim: EB/{op2:02x} not implemented")

    # ---- RIL (C0/C2) ------------------------------------------------------
    def exec_c0(self):
        pc = self.pc
        b1 = self.load8(pc + 1)
        r1, op2 = b1 >> 4, b1 & 15
        imm = self.load32(pc + 2)
        self.pc += 6
        if op2 == 0x01: self.r[r1] = sext(imm, 32)
        elif op2 == 0x08: self.r[r1] = (self.r[r1] & 0xFFFFFFFF) | (imm << 32)
        elif op2 == 0x09: self.r[r1] = (self.r[r1] & 0xFFFFFFFF00000000) | imm
        elif op2 == 0x00:
            d = imm - (1 << 32) if imm & 0x80000000 else imm
            self.r[r1] = (pc + 2 * d) & MASK64
        elif op2 == 0x04:
            d = imm - (1 << 32) if imm & 0x80000000 else imm
            if self.cond(r1):
                self.pc = pc + 2 * d
        elif op2 == 0x05:
            d = imm - (1 << 32) if imm & 0x80000000 else imm
            self.r[r1] = pc + 6
            self.pc = pc + 2 * d
        else:
            raise SystemExit(f"s390x_sim: C0/{op2:x} not implemented")

    def exec_c2(self):
        pc = self.pc
        b1 = self.load8(pc + 1)
        r1, op2 = b1 >> 4, b1 & 15
        imm = self.load32(pc + 2)
        simm = imm - (1 << 32) if imm & 0x80000000 else imm
        self.pc += 6
        if op2 == 0x08:
            self.signed_result(r1, s64(self.r[r1]) + simm)
        elif op2 == 0x0C:
            self.setcc(0 if s64(self.r[r1]) == simm else (1 if s64(self.r[r1]) < simm else 2))
        elif op2 == 0x0E:
            self.setcc(0 if self.r[r1] == (imm & MASK64) else (1 if self.r[r1] < imm else 2))
        else:
            raise SystemExit(f"s390x_sim: C2/{op2:x} not implemented")


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    with open(sys.argv[1], "rb") as f:
        cpu = CPU(f.read(), sys.argv[1:])
    if hasattr(sys.stdin, "buffer"):
        cpu.stdin = sys.stdin.buffer.read()
    if cpu.dynamic:
        raise SystemExit("s390x_sim: supply DLL exports through CPU.bind_imports() before running")
    rc = cpu.run_zos() if cpu.zos else cpu.run()
    sys.stdout.buffer.write(cpu.out)
    sys.stdout.flush()
    raise SystemExit(rc)


if __name__ == "__main__":
    main()
