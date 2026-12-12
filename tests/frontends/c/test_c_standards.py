#!/usr/bin/env python3
"""Tests for -std=c11, -std=c17, and -std=c23 support in CFabric."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")


def run_c(code: str, std_flag: str) -> int:
    with tempfile.NamedTemporaryFile(suffix=".c", mode="w", delete=False) as f:
        f.write(code)
        path = f.name
    try:
        res = subprocess.run(
            [CFABRIC, std_flag, path],
            capture_output=True,
            text=True,
            timeout=15,
        )
        if res.returncode != 0:
            raise AssertionError(
                f"cfabric {std_flag} failed (rc={res.returncode}):\n"
                f"stdout: {res.stdout}\nstderr: {res.stderr}"
            )
        return 0
    finally:
        os.unlink(path)


def main():
    # 1. __STDC_VERSION__ for c99, c11, c17, c23
    run_c(
        """
        _Static_assert(__STDC_VERSION__ == 199901L, "c99");
        int main(void) { return 0; }
        """,
        "-std=c99",
    )
    print("  [PASS] -std=c99 __STDC_VERSION__ == 199901L")

    run_c(
        """
        #include <stdnoreturn.h>
        _Static_assert(__STDC_VERSION__ == 201112L, "c11");
        noreturn void abort_now(void) { while (1) {} }
        int main(void) {
            int x = 42;
            int r = _Generic(x, int: 1, double: 2, default: 3);
            if (r != 1) return 1;
            double d = 3.14;
            int r2 = _Generic(d, int: 1, double: 2, default: 3);
            if (r2 != 2) return 2;
            return 0;
        }
        """,
        "-std=c11",
    )
    print("  [PASS] -std=c11 (__STDC_VERSION__, _Generic, _Noreturn, <stdnoreturn.h>)")

    run_c(
        """
        _Static_assert(__STDC_VERSION__ == 201710L, "c17");
        int main(void) { return 0; }
        """,
        "-std=c17",
    )
    print("  [PASS] -std=c17 __STDC_VERSION__ == 201710L")

    run_c(
        """
        #define HAS_C23 1
        #ifdef NO_SUCH_MACRO
        #error "should not be taken"
        #elifdef HAS_C23
        static_assert(__STDC_VERSION__ == 202311L);
        #else
        #error "elifdef failed"
        #endif

        #define LOG(fmt, ...) (0 __VA_OPT__(+ 1))

        int main(void) {
            bool b = true;
            if (!b || false) return 1;
            void *p = nullptr;
            if (p != 0) return 2;
            constexpr int million = 1'000'000;
            int bin = 0b1010'0101;
            if (million != 1000000 || bin != 0xA5) return 3;
            _BitInt(16) bi = 1234;
            if (bi != 1234) return 4;
            if (LOG("x") != 0 || LOG("x", 1) != 1) return 5;
            return 0;
        }
        """,
        "-std=c23",
    )
    print("  [PASS] -std=c23 (bool, nullptr, constexpr, _BitInt, 1'000, #elifdef, __VA_OPT__)")


if __name__ == "__main__":
    main()
