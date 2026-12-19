#!/usr/bin/env python3
"""Encode src/runtime/wren/wren_rt_{core,std}.src as C string includes."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]

TARGETS = [
    ("src/runtime/wren/wren_rt_core.src", "src/micro/wren_native_rt_core.inc", "wrn_rt_core_src"),
    ("src/runtime/wren/wren_rt_std.src", "src/micro/wren_native_rt_std.inc", "wrn_rt_std_src"),
]

def encode(src: str, var_name: str, src_rel: str) -> str:
    out = [f"/* Generated from {src_rel}. Do not edit. */\n",
           f"static const char *{var_name} =\n"]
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
    return "".join(out)

for src_rel, inc_rel, var_name in TARGETS:
    src = (root / src_rel).read_text()
    (root / inc_rel).write_text(encode(src, var_name, src_rel))
    print(f"wrote {inc_rel} ({len(src)} bytes)")
