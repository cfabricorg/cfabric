#!/usr/bin/env python3
"""Run self-checking programs from a trusted holyc-lang source checkout."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

CF = Path(__file__).resolve().parents[3] / "cfabric"
# Keep the selection explicit. Some upstream programs run shell commands,
# use platform libraries or rely on different layout / cast conventions.
CASES = """
    01_pointer_simple 02_pointer_simple 03_malloc_array 04_ptr_ptr 05_int_ptr
    06_class_defs 07_recursive_classdef 08_break_continue 09_default_function_parameters
    10_qsort 11_assignment 14_maths 15_mem 16_types 17_varargs 18_type_casting
    19_switch 20_loops 21_goto 22_pointers 23_mallocd-arrays 25_scripting 26_f64
    27_auto 28_arrays 29_macros 36_range_loop 40_class_self_ref 41_pointer_compare 44_f32
    45_globals 47_struct_abi 48_arg_overflow 49_if_init 50_float_int_conv
    51_global_aggregate_init 52_narrow_signed_reads 53_cmp_large_imm 54_struct_copy
    55_uppercase_l_globals 56_global_struct_arg 57_struct_field_by_value 58_struct_return
    59_ptr_struct_index 60_leaf_param_arith 61_ifjit_ifaot 62_typeof 63_big_stack_frames
    66_indexed_class_fields 67_swap_forwarding 68_index_fold_past_clobber
    70_big_frame_signed_loads 73_float_truth_values 74_u64_arithmetic
    75_class_by_value_sizes 76_call_into_param_field 77_main_args_with_globals
""".split()


def run(*args):
    p = subprocess.run(args, text=True, capture_output=True, timeout=15)
    if p.returncode:
        raise SystemExit(f"{args} exited with {p.returncode}\n{p.stderr}{p.stdout}")
    return p.stdout


def main():
    tests = Path(sys.argv[1]).resolve() / "src" / "tests"
    if not (tests / "testhelper.HC").is_file():
        raise SystemExit(f"Set HOLYC_LANG_ROOT to a holyc-lang checkout. Missing {tests / 'testhelper.HC'}")
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "program"
        for case in CASES:
            src = tests / (case + ".HC")
            jit = run(CF, "-std=holyc-lang", src)
            # PrintResult can report failure even when Main returns zero.
            results = re.findall(r"PASSED: (\d+)/(\d+)", jit)
            if not results or "FAILED:" in jit or any(a != b for a, b in results):
                raise SystemExit(f"{src} failed under JIT\n{jit}")
            run(CF, "-std=holyc-lang", "--exe", "-o", exe, src)
            native = run(exe)
            if native != jit:
                raise SystemExit(f"{src} disagrees\nJIT: {jit!r}\nNative: {native!r}")
    print(f"Passed {len(CASES)} holyc-lang programs in both JIT and executable modes")


if __name__ == "__main__":
    main()
