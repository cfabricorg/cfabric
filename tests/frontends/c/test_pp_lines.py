#!/usr/bin/env python3
"""Preprocessor line accounting.

Two fast paths can skip source text: the dead-region skip inside
preprocess_text (#if 0 bodies) and the multiple-include optimisation (a
guarded header included twice).  Both must leave diagnostics at the same
source line as a normal pass would report, so the checks below compile a
probe with a deliberate error after the skipped text and compare the
reported line with the line the error actually sits on.

The fixture header / dead block deliberately contains the shapes that used
to break line accounting:

  * a block comment (it can open on one line and close on another),
  * a backslash-newline splice (two physical lines, one emitted line),
  * a declaration that leaves a parenthesis open (joined the same way).
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")

HEADER = """\
#ifndef PP_LINES_H
#define PP_LINES_H

/* A block comment that
   spans two lines. */

int declared_across(
        int two,
        int lines);

#define SPLICED(first) first + \\
    1

#define PP_LINES_VALUE SPLICED(1)

#endif
"""

PROBE_ONE = '#include "pp_lines.h"\nint x = undeclared_after;\n'
PROBE_TWO = '#include "pp_lines.h"\n#include "pp_lines.h"\nint x = undeclared_after;\n'
PROBE_USE = '#include "pp_lines.h"\nint main(void) { return PP_LINES_VALUE; }\n'
DEAD = """\
#if 0
/* A block comment that
   spans two lines. */
int declared_across(
        int two,
        int lines);
#define SPLICED(first) first + \\
    1
#endif
int x = undeclared_after;
"""


def run(cwd, source, name):
    path = os.path.join(cwd, name)
    open(path, "w").write(source)
    return subprocess.run([CF, "--emit-only", path], cwd=cwd,
                          capture_output=True, text=True)


def reported_line(cwd, source, name):
    proc = run(cwd, source, name)
    match = re.search(r"line (\d+)", proc.stderr)
    return int(match.group(1)) if match else None


def main():
    print("\n=== Preprocessor line accounting ===")
    with tempfile.TemporaryDirectory() as td:
        open(os.path.join(td, "pp_lines.h"), "w").write(HEADER)

        for label, source, expected in (
            ("single include", PROBE_ONE, 2),
            ("guarded (skipped) include", PROBE_TWO, 3),
            ("dead #if 0 region", DEAD, 10),
        ):
            got = reported_line(td, source, "probe.c")
            if got != expected:
                print("  [FAIL] %s: error reported at line %s, expected %d"
                      % (label, got, expected))
                return 1
            print("  [PASS] %s: error reported at line %d" % (label, got))

        # The header must still expand on the live pass, or the double-include
        # check above would pass for the wrong reason (both passes skipped).
        proc = run(td, PROBE_USE, "use.c")
        if proc.returncode != 0:
            print("  [FAIL] the live pass did not expand the header: %s"
                  % proc.stderr.strip())
            return 1
        print("  [PASS] the live pass expanded the header")
    return 0


if __name__ == "__main__":
    sys.exit(main())
