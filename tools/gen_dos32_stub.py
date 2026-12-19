#!/usr/bin/env python3
"""Assemble the relocatable DOS startup fragments used by the image writers."""
import pathlib
import struct
import subprocess
import tempfile

ARCH = pathlib.Path(__file__).resolve().parents[1] / "src" / "arch"


def generate(name, fragments, symbols=()):
    # Ask NASM for the offsets in the same pass that assembles the code.
    # Only the named slices are embedded. The symbol table stays here.
    src = ARCH / (name + ".asm")
    names = [*fragments, *symbols]
    with tempfile.TemporaryDirectory() as td:
        asm = pathlib.Path(td) / "startup.asm"
        binary = asm.with_suffix(".bin")
        asm.write_text(src.read_text() + "\ndw " + ", ".join(names) + "\n")
        subprocess.run(["nasm", "-f", "bin", "-o", binary, asm], check=True)
        data = binary.read_bytes()
    size = len(data) - 2 * len(names)
    offsets = dict(zip(names, struct.unpack_from(f"<{len(names)}H", data, size)))
    lines = [f"/* Generated from {src.name} by tools/gen_dos32_stub.py. */"]
    for key in symbols:
        lines.append(f"#define DOS_{key.upper()} 0x{offsets[key]:x}u")
    ends = [offsets[n] for n in fragments[1:]] + [size]
    for key, end in zip(fragments, ends):
        chunk = data[offsets[key]:end]
        assert chunk, key
        lines.append(f"static const uint8_t {name}_{key}[] = {{")
        for i in range(0, len(chunk), 12):
            lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk[i:i + 12]) + ",")
        lines.append("};")
    if name == "dos32_stub":
        assert offsets["puts"] + 5 <= offsets["info"], "startup overlaps boot info"
    src.with_suffix(".inc").write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    generate("dos16", ["argv", "puts"])
    generate("dos32_stub", ["core", "preload", "video", "enter", "real_exit",
                            "restore", "terminate", "zero_fill", "puts", "putchar"],
             ["info", "filename", "stack_size", "layout", "return_far"])
