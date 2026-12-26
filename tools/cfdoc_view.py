#!/usr/bin/env python3
"""Browse CFDoc symbols in a terminal using only Python's standard library."""
import argparse
import curses
import json
from pathlib import Path
import subprocess


def browse(screen, rows):
    pos, query, editing = 0, "", False
    while True:
        height, width = screen.getmaxyx()
        screen.erase()

        def line(y, text, style=0):
            if 0 <= y < height and width > 1:
                try:
                    screen.addnstr(y, 0, " ".join(text.split()), width - 1, style)
                except curses.error:
                    pass  # A wide glyph may wrap during a resize.

        hits = [r for r in rows if query.casefold() in r["label"].casefold()]
        pos = max(0, min(pos, len(hits) - 1))
        line(0, f"CFDoc · {len(hits)} symbols   /{query}{'_' if editing else ''}", curses.A_BOLD)
        size = max(1, height - 6)
        start = pos // size * size
        for i, row in enumerate(hits[start:start + size]):
            line(i + 1, row["label"], curses.A_REVERSE if start + i == pos else 0)
        if hits:
            item = hits[pos]
            line(height - 4, item["signature"], curses.A_BOLD)
            line(height - 3, item["comment"])
            line(height - 2, f"{item['path']}:{item['line']} · {item['analysis']}")
        line(height - 1, "Enter apply · Esc clear" if editing else "↑ ↓ move · / filter · q quit")
        key = screen.get_wch()
        if key == "\x1b":
            query, editing = "", False
        elif editing:
            if key in ("\n", "\r", curses.KEY_ENTER):
                editing = False
            elif key in ("\x7f", "\b", curses.KEY_BACKSPACE):
                query = query[:-1]
            elif isinstance(key, str) and key.isprintable():
                query += key
            pos = 0
        elif key == "/":
            editing = True
        elif key == "q":
            return
        elif key in (curses.KEY_UP, "k"):
            pos -= 1
        elif key in (curses.KEY_DOWN, "j"):
            pos += 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--deps", action="store_true")
    parser.add_argument("project", nargs="?", default=".")
    args = parser.parse_args()
    binary = Path(__file__).resolve().parents[1] / "cfdoc"
    command = [binary if binary.is_file() else "cfdoc", "--format", "json"]
    if args.deps:
        command.append("--deps")
    result = subprocess.run(command + [Path(args.project).resolve()], stdout=subprocess.PIPE)
    if result.returncode:
        raise SystemExit(result.returncode)
    symbols = json.loads(result.stdout)
    for symbol in symbols:
        owner = symbol["owner"] + "." if symbol["owner"] else ""
        symbol["label"] = f"{symbol['package']} / {owner}{symbol['name']} · {symbol['kind']}"
    curses.wrapper(browse, symbols)
