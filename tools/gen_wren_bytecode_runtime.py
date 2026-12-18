#!/usr/bin/env python3
"""Encode src/micro/wren_native_bytecode_runtime.src as a C string include."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
src = (root / "src/micro/wren_native_bytecode_runtime.src").read_text()
out = ["/* Generated from src/micro/wren_native_bytecode_runtime.src. Do not edit. */\n",
       "static const char *wrn_bc_runtime_src =\n"]
for line in src.splitlines(keepends=True):
    b = []
    for ch in line:
        o = ord(ch)
        if ch == "\\": b.append("\\\\")
        elif ch == '"': b.append('\\"')
        elif ch == "\n": b.append("\\n")
        elif ch == "\r": b.append("\\r")
        elif ch == "\t": b.append("\\t")
        elif 32 <= o < 127: b.append(ch)
        else: b.append("\\%03o" % o)
    out.append('"' + "".join(b) + '"\n')
out.append(";\n")
(root / "src/micro/wren_native_bytecode_runtime.inc").write_text("".join(out))
