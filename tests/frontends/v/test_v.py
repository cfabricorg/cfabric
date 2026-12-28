#!/usr/bin/env python3
"""Exercise the native V frontend through the CLI and the hosted linker."""

import argparse
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"
EXAMPLES = ROOT / "examples/v"
HELLO = EXAMPLES / "hello.v"

# Paths are relative to vlib/v/tests in the reference V checkout.
UPSTREAM = {
    "appended_local_address_escape_test.v": "",
    "fixed_array_mut_arg_escape_test.v": "",
    "structs/array_compound_operator_reference_receiver_test.v": "",
    "sumtypes/sumtype_array_accessors_test.v": "",
    "sumtypes/sumtype_index_projection_reference_test.c.v": "",
    "results_active_member_test.v": "",
    "assign/complex_assign_test.v": "",
    "assign/compound_assign_operators_test.v": "",
    "builtin_maps/map_guard_error_test.v": "",
    "error_sentinel_test.v": "",
    "return_if_expr_with_custom_error_test.v": "",
    "return_match_expr_with_custom_error_test.v": "",
    "return_or_block_with_custom_error_test.v": "",
    "fns/indexed_function_pointer_call_test.v": "",
    "fns/multi_return_mixed_args_test.v": "",
    "multi_return_test.v": "",
    "options/option_selector_interface_ptr_test.v": "",
    "generics/generic_fn_type_value_explicit_call_issue_28945_test.v": "",
    "pointers/translated_pointer_borrow_test.v": "",
    "translated_memory_access_test.v": "",
    "translated_test.v": "",
    "translated_fixed_array_pointer_compare_ordering_test.c.v": "",
    "string_literal_str_field_test.v": "",
    "structs/struct_address_of_field_comparison_test.v": "",
    "interfaces/nested_empty_interface_str_test.v": "",
    "infix_negated_right_operand_test.v": "",
    "comptime/comptime_anonymous_return/main_test.v": "",
    "alias_cast_to_fixed_array_test.v": (
        "Option(none)\nOption(none)\nOption(Bytes([1, 2, 3]))\nOption(Strs(['a', 'b', 'c']))\n"
    ),
    "aliases/alias_array_fixed_sumtype_test.v": "",
    "aliases/alias_array_fixed_test.v": "",
    "aliases/alias_array_no_cast_init_test.v": "Labels([[0, 0], [0, 0]])\n",
    "aliases/alias_const_array_fixed_test.v": "",
    "aliases/alias_map_keys_test.v": "['foo1', 'foo2', 'foo3']\n",
    "aliases/alias_map_pointer_iteration_test.v": "",
    "aliases/alias_set_elem_to_alias_of_fixed_array_test.v": "",
    "aliases/fixed_array_alias_mut_method_test.v": "",
    "aliases/generic_alias_unsafe_and_iteration_methods_test.v": "",
    "aliases/numeric_alias_empty_init_test.v": "",
    "aliases/reference_fixed_array_pointer_alias_test.v": "",
    "aliases/return_fixed_array_of_struct_test.v": "",
    "aliases/unaliased_typ_checking_test.v": (
        "a is string opt? false\nb is string opt? true\nc is array\nd is string opt? false\ne is float\nf is map\n"
    ),
    "amodule/another_internal_module_test.v": "",
    "amodule/internal_module_test.v": "",
    "array_fixed_none_init_test.v": "",
    "array_init_noscan_test.v": "",
    "array_literal_string_named_like_alias_test.v": "",
    "array_scalar_push_collision_test.v": "",
    "assert_alias_array_test.v": "",
    "block_local_named_like_imported_const_test.v": "",
    "builtin_arrays/array_equality_test.v": "Literals(['hello', 'World'])\n",
    "builtin_arrays/array_cast_test.v": "",
    "builtin_arrays/array_fixed_empty_struct_test.v": "",
    "builtin_arrays/array_of_ptrs_test.v": "",
    "builtin_arrays/array_to_string_test.v": "",
    "builtin_arrays/fixed_array_conditional_copy_test.v": "",
    "builtin_arrays/fixed_array_with_map_test.v": "",
    "builtin_arrays/generic_direct_array_access_compound_assign_test.v": "",
    "builtin_maps/map_builtin_call_test.v": "",
    "builtin_maps/map_complex_array_test.v": "2\n",
    "builtin_maps/map_equality_mutating_operator_test.v": "",
    "builtin_maps/map_fixed_array_keys_test.v": "",
    "builtin_maps/map_high_order_assign_test.v": "{'hello': {'hi': 1}}\n",
    "builtin_maps/map_iteration_value_address_test.v": "",
    "builtin_maps/map_key_alias_test.v": "",
    "builtin_maps/map_mut_pointer_call_test.v": "",
    "builtin_maps/map_reference_enum_comparison_test.v": "",
    "builtin_maps/map_selector_assign_test.v": "1\n",
    "builtin_maps/map_value_field_postfix_test.v": "",
    "builtin_strings_and_interpolation/string_interpolation_test.v": "",
    "builtin_strings_and_interpolation/string_interpolation_floats_test.v": "",
    "builtin_strings_and_interpolation/string_interpolation_plus_format_test.v": "",
    "builtin_strings_and_interpolation/string_interpolation_function_test.v": (
        "fn () (string, bool)\nfn (string) string\nInfo{\n    aa: fn () string\n    bb: 22\n}\n"
        "[fn () string, fn () string]\n{'aaa': fn () string, 'bbb': fn () string}\n"
    ),
    "builtin_strings_and_interpolation/string_interpolation_multi_return_test.v": "",
    "byte_as_sizeof_operand_test.v": "",
    "casts/cast_in_index_of_ref_fixed_array_test.v": "0\n",
    "casts/cast_to_array_test.v": "",
    "closure_capture_of_imported_field_type/closure_capture_of_imported_field_type_test.v": "",
    "closures/closure_returned_by_local_closure_var_test.v": "",
    "comptime/comptime_const_def_test.v": "",
    "comptime/comptime_if_sizeof_test.v": "",
    "comptime/comptime_infix_assign_test.v": "",
    "comptime/comptime_println_test.v": "",
    "concurrency/fixed_array_select_copy_test.v": "",
    "concurrency/spawn_with_cond_fncall_test.v": "",
    "conditions/ifs/if_enum_comparison_test.v": "",
    "conditions/ifs/if_expr_with_compound_conds_1_test.v": "works\n",
    "conditions/ifs/ifexpr_with_option_result_test.v": "",
    "conditions/matches/match_case_with_struct_init_test.v": "200",
    "conditions/matches/match_compound_type_cond_test.v": "ret1 is true\nret2 is true\nret3 is true\nret4 is true\n",
    "conditions/matches/match_error_to_none_test.v": "0\n",
    "conditions/matches/match_expr_in_infix_expr_test.v": "false\ntrue\n",
    "conditions/matches/match_expr_skip_in_infix_expr_test.v": "false\nfalse\ntrue\ntrue\n",
    "conditions/matches/match_expr_with_enum_test.v": "b\nb\n",
    "conditions/matches/match_expr_with_if_or_match_expr_test.v": "1\n1\n",
    "conditions/matches/match_expr_with_non_last_if_expr_test.v": "a\n",
    "conditions/matches/match_expr_with_string_fn_test.v": "1\n",
    "conditions/matches/match_in_if_expression_test.v": "",
    "conditions/matches/match_struct_type_test.v": "",
    "conditions/matches/match_test.v": "three\na is 3\nb is tmp\n",
    "consts/const_if_guard_test.v": "42\n",
    "consts/const_map_init_order_test.v": "5\n{1.0: 'bit', 4.0: 'nibble', 8.0: 'byte', 8000.0: 'kB', 8e+06: 'MB'}\n",
    "consts/const_reference_argument_test.v": "",
    "consts/module_local_constants/global_registry/registry_test.v": "",
    "consts_with_complex_init/consts_should_not_conflict_test.v": "",
    "enums/enum_alias_field_str_test.v": "",
    "enums/enum_aliases_test.v": "",
    "enums/enum_append_conditional_test.v": "",
    "enums/enum_backing_type_fn_signature_test.v": "",
    "enums/enum_bitfield_64bit_test.v": "",
    "enums/enum_bitfield_test.v": "BfPermission{.read | .write | .execute | .other}\n" * 2,
    "enums/enum_explicit_size_big_and_small_test.v": "",
    "enums/enum_field_name_same_as_cpp_keywords_test.v": "",
    "enums/enum_flag_alias_methods_test.v": "",
    "enums/enum_flag_alias_op_test.v": "",
    "enums/enum_flag_compound_assign_test.v": "",
    "enums/enum_flag_from_test.v": "",
    "enums/enum_flag_test.v": "",
    "enums/enum_keyword_field_after_value_test.v": "",
    "f32_named_float_const_operand_test.v": "",
    "f32_untyped_float_constant_operand_test.v": "",
    "f32_untyped_float_infix_type_test.v": "",
    "fixed_array_expr_field_assign_test.v": "",
    "enums/enum_method_homonyms/main_test.v": "",
    "enums/enum_named_like_c_typedef_test.c.v": "",
    "enums/enum_short_in_test.v": "",
    "enums/enum_short_infix_commutative_test.v": "",
    "field_named_like_module_global/field_named_like_module_global_test.v": "",
    "fn_field_ref_param_struct_init_test.v": "",
    "for_range_len_index_test.v": "",
    "fns/anon_fn_with_option_test.v": (
        "App{\n    routes: [Route{\n        handler: fn (mut App) Response\n"
        "        middlewares: [fn (mut App) ?Response]\n    }]\n}\n"
    ),
    "fns/closure_fn_arg_in_map_test.v": "",
    "fns/fn_call_comptime_array_arg_test.v": "",
    "fns/method_call_var_comp_test.v": "",
    "fns/return_multi_aliased_fixed_array_test.v": "",
    "generic_optional_assignment_inference_test.v": "",
    "generics/explicit_generic_arg_named_like_callee_generic_struct_test.v": "",
    "generics/explicit_generic_call_args_inside_generic_fn_test.v": "",
    "generics/generic_array_call_membership_name_collision_test.v": "",
    "generics/generic_array_call_membership_test.v": "",
    "generics/generic_arrays_sum_test.v": "Point{\n    x: 3\n    y: 3\n}\n10\n",
    "generics/generic_call_field_shift_test.v": "",
    "generics/generic_comptime_test.v": "",
    "generics/generic_fn_short_struct_init_reference_inference_test.v": "",
    "generics/generic_options_with_reserved_ident_test.v": "123\nhello\n",
    "generics/generic_return_test.v": "",
    "generics/generic_sort_multi_instantiation_test.v": "",
    "generics/generic_struct_test.v": "",
    "generics/generic_tuple_receiver_result_test.v": "",
    "generics/simplemodule/importing_test.v": "",
    "global_array_literal_init_test.v": "",
    "global_fixed_arr_init_test.v": (
        "GameObject{\n"
        "    rot: Mat4([1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0])\n"
        "    transform: Mat4([1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0])\n"
        "}\n"
    ),
    "global_generic_sumtype_test.v": "",
    "imported_symbols_test.v": "",
    "in_map_reference_test.v": "",
    "infix_auto_deref_both_operands_test.v": "",
    "interfaces/interface_is_as_other_interface_test.v": "",
    "interfaces/interface_match_string_slice_regression_test.v": "",
    "interfaces/interface_smartcast_field_access_test.v": "",
    "interfaces/interface_smartcast_match_retest_test.v": "",
    "interfaces/interface_smartcast_struct_reference_test.v": "",
    "interfaces/interface_var_test.v": "false\nfalse\ntrue\n",
    "interfaces/smartcast_interface_field_method_test.v": "",
    "keyword_as_params_field_test.v": "",
    "keyword_field_after_struct_default_test.v": "",
    "left_padding_test.v": "",
    "loops/for_c_init_with_var_assign_test.v": "2\n",
    "loops/for_c_multiple_expressions_in_increment_test.v": "",
    "loops/for_c_unsigned_boundaries_test.v": "",
    "loops/for_smartcast_test.v": "",
    "maps/map_pointer_len_test.v": "",
    "match_array_fixed_test.v": "",
    "native_struct_primitive_layout_test.v": "",
    "nested_map_of_fn_call_test.v": "0\n",
    "nested_map_test.v": "{'x': 3}\n",
    "operators/alias_derived_comparison_operators_test.v": "",
    "option_result_void_native_test.v": "",
    "options/option_empty_map_test.v": "",
    "options/global_inferred_option_payload_test.v": "",
    "options/option_case_test.v": "",
    "options/option_fn_alias_test.v": "",
    "options/option_generic_mut_param_none_assign_test.v": "",
    "options/option_if_guard_after_none_check_global_test.v": "",
    "options/option_match_case_cast_test.v": "",
    "options/option_match_cases_test.v": "",
    "options/option_match_expr_test.v": "",
    "options/option_match_test.v": "Option(12)\nelse\nnone\nOption('aaa')\nelse\nnone\n",
    "options/option_ptr_arg_none_test.v": "",
    "options/option_fixed_array_alias_assign_test.v": "",
    "pointers/addr_test.v": "",
    "pointers/aligned_allocation_and_pointer_casts_test.c.v": "",
    "concurrency/sync_channel_push_string_literal_test.v": "",
    "pointers/address_of_collection_named_receiver_test.v": "",
    "pointers/double_ref_deref_test.v": "",
    "pointers/heap_struct_test.v": "",
    "pointers/isreftype_test.v": "",
    "pointers/null_constant_reference_in_c_file_test.c.v": "",
    "pointers/struct_update_reference_arg_test.v": "",
    "pointers/unsigned_offset_subtraction_test.v": "",
    "printing/dump_fns_test.v": "",
    "printing/print_anon_fn_test.v": "Option(none)\nOption(none)\n",
    "printing/print_smartcast_interface_variable_test.v": "> integer answer: 246\n> string answer: abc, len: 3\n",
    "project_with_tests_for_main/my_test.v": "",
    "return_fixed_array_test.v": "",
    "return_if_guard_binding_address_test.v": "",
    "return_if_multi_guard_binding_address_test.v": "",
    "return_option_test.v": "0, 1\n",
    "sizeof_expr_call_args_test.c.v": "",
    "skip_sort_arg_check_test.v": "",
    "static_method_fn_value_global_root_test.v": "",
    "storage_borrow_lifetime_test.v": "",
    "structs/embed_struct_with_sumtype_field_test.v": "",
    "structs/empty_struct_test.v": "",
    "structs/explicit_layout_test.v": "",
    "structs/operator_overloading_index_test.v": "",
    "structs/struct_field_fixed_array_init_with_default_value_test.v": (
        "GameObject{\n    transform: Mat4([1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0])\n}\n"
    ),
    "shift_test.v": "",
    "options/option_field_assignment_and_propagation_test.v": "",
    "options/result_or_payload_shape_test.v": "",
    "sumtypes/sumtype_map_set_test.v": "",
    "pointers/autogen_free_test.v": "",
    "structs/free_method_test.v": "",
    "structs/struct_field_named_as_c_keyword_test.v": "cool\n",
    "sub/global_fixed_array_test.v": "",
    "sumtype_cast_reserved_common_field_test.v": "",
    "sumtype_common_fields_duplicate_embed_test.v": "",
    "sumtype_default_common_field_test.v": "",
    "sumtypes/aggregate_with_struct_embed_test.v": "hello\n",
    "sumtypes/if_value_smartcast_clone_type_test.v": "",
    "sumtypes/match_selector_subject_branch_value_test.v": "",
    "sumtypes/sumtype_common_fields_test.v": "",
    "sumtypes/sumtype_equality_test.v": "",
    "sumtypes/sumtype_narrowed_assignment_test.v": "",
    "sumtypes/sumtype_narrowed_compound_assign_test.v": "",
    "sumtypes/sumtype_not_is_return_branch_value_smartcast_test.v": "",
    "sumtypes/sum_type_aligned_storage_test.v": "",
    "sumtypes/sum_type_reference_alias_variant_test.v": "",
    "sumtypes/sum_type_smartcast_borrow_test.v": "",
    "sumtypes/sumtype_unique_variant_field_of_call_test.v": "",
    "sumtypes/sumtype_with_alias_fntype_fn_call_test.v": "1\nNone fn\nyes fn: fn (int) int\n",
    "tmpl_html_alias_test.v": "",
    "tmpl_html_directive_test.v": "",
    "tmpl_html_directive_typed_test.v": "",
    "tmpl_html_params_test.v": "",
    "tmpl_html_params_struct_test.v": "",
    "tmpl_literal_dollar_test.v": "",
    "value_branch_negative_float_operand_test.v": "",
}


def run(*args, check=True, env=None):
    result = subprocess.run(args, capture_output=True, text=True, timeout=30, env=env)
    if check and result.returncode:
        raise AssertionError(f"{args} exited {result.returncode}:\n{result.stderr}")
    return result


def test_range_counter_conversions():
    source = """
fn byte_value(n u8) int { return int(n) }
fn signed_value(n i8) int { return int(n) }
fn main() {
    mut total := 0
    for i in 0 .. 256 {
        total += byte_value(i)
    }
    assert total == 32640
    for i in -128 .. 128 {
        assert signed_value(i) == i
    }
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)
    for invalid in (source.replace("0 .. 256", "0 .. 257"),
                    source.replace("0 .. 256", "-1 .. 256"),
                    source.replace("byte_value(i)", "byte_value(i + 1)")):
        failed = run(CFABRIC, "--lang=v", "-e", invalid, check=False)
        assert failed.returncode and "expected u8, got int" in failed.stderr, failed


def test_range_updates():
    source = """
struct Point {
    x int
    y int
}
fn repeat(start int, stop int, amount int) int {
    mut total := 7
    for _ in start .. stop { total += amount }
    return total
}
fn field(start int, stop int, point Point) int {
    mut total := -3
    for _ in start .. stop { total -= point.x }
    return total
}
fn lookup(start int, stop int, row map[string]int, key string) int {
    mut total := 7
    for _ in start .. stop { total += row[key] }
    return total
}
fn bump(mut calls []int) int {
    calls[0]++
    return calls[0]
}
fn main() {
    assert repeat(-4, 8, 3) == 43
    assert repeat(2, 2, 10) == 7
    assert repeat(20, 2, 10) == 7
    assert repeat(0, 3, 2147483647) == 6442450948
    assert field(2, 12, Point{3, 2}) == -33
    assert lookup(-1, 5, {'x': 2, 'y': 3}, 'y') == 25
    assert lookup(0, 8, {'x': 4}, 'missing') == 7
    mut subtotal := u32(2)
    for _ in 0 .. 10 { subtotal -= u32(1) }
    assert subtotal == u32(4294967288)
    mut large := i64(0)
    for _ in 0 .. 10 { large += i64(2147483647) }
    assert large == i64(21474836470)
    mut sum := 1
    for _ in 0 .. 5 { sum += sum }
    assert sum == 32
    mut m := {0: 2, 1: 3, 2: 5}
    for i in 0 .. 3 { sum += m[i] }
    assert sum == 42
    for _ in 0 .. 3 {
        sum += m[0]
        m[0]++
    }
    assert sum == 51
    mut calls := [0]
    for _ in 0 .. 3 { sum += bump(mut calls) }
    assert sum == 57 && calls[0] == 3
    mut f := 0.0
    for _ in 0 .. 10 { f += 0.1 }
    assert f < 1.0
    mut counter := 0
    mut total := 0
    for counter < 19 {
        total += counter & 7
        counter++
    }
    assert counter == 19 && total == 59
    for counter < 19 { counter++ }
    assert counter == 19
    for counter < 40 {
        if counter == 23 { break }
        counter++
    }
    assert counter == 23
    println(sum)
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        assert run(CFABRIC, "--lang=v", "-e", source, env=env).stdout == "57\n"
    for arch in ("arm64", "x64"):
        ir = run(CFABRIC, "--arch=" + arch, "--netlist", "--emit-only", "--lang=v", "-e", source).stderr
        lookup = ir.split("=== IP Core: lookup ", 1)[1].split("=== IP Core:", 1)[0]
        assert "DSP_MADD" in lookup or "MUL " in lookup, lookup


def test_script_entry():
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "hello_world.v"
        script.write_text("println('Hello, World!')\n")
        assert run(CFABRIC, script).stdout == "Hello, World!\n"
        exe = Path(tmp) / "hello"
        run(CFABRIC, "-o", exe, script)
        assert run(exe).stdout == "Hello, World!\n"

        script.write_text("fn main() {}\nprintln(1)\n")
        failed = run(CFABRIC, script, check=False)
        assert failed.returncode and "hello_world.v:2:" in failed.stderr and "explicit main" in failed.stderr, failed

        script.write_text("module main\nfn main() {}\n")
        entry = Path(tmp) / "main.v"
        entry.write_text("module main\nprintln(1)\n")
        failed = run(CFABRIC, entry, check=False)
        assert failed.returncode and "duplicate function 'main'" in failed.stderr, failed

    source = """fn twice(n int) int { return n * 2 }
x := twice(3)
if x == 6 { println(@LINE) }
println(x) // no final newline"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "3\n6\n"
    for invalid in ("println(1) }", "if true { println(1)"):
        assert run(CFABRIC, "--lang=v", "-e", invalid, check=False).returncode


def test_examples():
    expected = "Hello, world!\n"
    assert run(CFABRIC, HELLO).stdout == expected

    assert "--help-v" in run(CFABRIC, "--help").stderr
    help_v = run(CFABRIC, "--help-v").stderr
    assert "CFabric V options" in help_v and "v env VROOT" in help_v, help_v
    source = "fn main() { $if prod && opt_size ? { println('size') } $else { println('default') } }"
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "default\n"
    assert run(CFABRIC, "--lang=v", "-Dprod", "-Dopt_size", "-e", source).stdout == "size\n"
    source = """
const timeout = $d('timeout', 10_000)
fn main() {
    println(timeout)
    println($d('label', 'default'))
    println($d('trace', false))
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "10000\ndefault\nfalse\n"
    overridden = run(CFABRIC, "--lang=v", "-Dtimeout=0x10", "-Dlabel=two words", "-Dtrace=true", "-e", source)
    assert overridden.stdout == "16\ntwo words\ntrue\n"

    required = "struct Box { value int @[required] }\nstruct Outer { box Box }\n"
    run(CFABRIC, "--lang=v", "-e", required + "fn main() { assert Box{value: 42}.value == 42 }")
    failed = run(CFABRIC, "--lang=v", "-e", required + "fn main() { _ = Outer{} }", check=False)
    assert failed.returncode == 1 and "field 'Box.value' must be initialized" in failed.stderr, failed

    attrs = "@[inline; unsafe; manualfree]\nfn value() int { return 42 }\n"
    unsafe_call = run(CFABRIC, "--lang=v", "-e", attrs + "fn main() { assert value() == 42 }")
    assert "warning: V: call to 'value' requires an unsafe block" in unsafe_call.stderr, unsafe_call
    safe_call = run(CFABRIC, "--lang=v", "-e", attrs + "fn main() { assert unsafe { value() } == 42 }")
    assert safe_call.stderr == "", safe_call

    entry = "\nfn value() int { return 42 }\nfn main() { assert value() == 42 }"
    deprecated = run(CFABRIC, "--lang=v", "-e", "@[deprecated: 'use answer instead']" + entry)
    assert "function 'value' is deprecated, use answer instead" in deprecated.stderr, deprecated
    expired = run(
        CFABRIC, "--lang=v", "-e", "@[deprecated; deprecated_after: '2000-01-01']" + entry, check=False
    )
    assert expired.returncode and "has been deprecated since 2000-01-01" in expired.stderr, expired

    source = r'''
module main
/* outer /* nested */ comment */
fn main() {
    println('café\nnext')
    println("a tab:\t\$5"); println('')
}
'''
    assert run(CFABRIC, "--lang=vlang", "-e", source).stdout == "café\nnext\na tab:\t$5\n\n"

    multiline = r"""
fn template[T](value T) string {
    return 'value ${if true {
        /* braces in comments: } */ 'inner ${value}'
    } else { '}' }}'
}

fn main() {
    println('first
second')
}
"""
    assert run(CFABRIC, "--lang=v", "-e", multiline).stdout == "first\nsecond\n"
    bad_line = run(CFABRIC, "--lang=v", "-e", multiline.replace("second')", "second')\n    missing()"),
                   check=False)
    assert bad_line.returncode and "line 11: V: unknown function 'missing'" in bad_line.stderr, bad_line

    run(CFABRIC, "--lang=v", "-e", r"""
fn main() {
    assert `'` == 39 && `"` == 34 && `\t` == 9
    assert '\a\b\f\v\044' == '\x07\x08\x0c\x0b$'
    assert '\44x' == r'\44x'
    assert '\0x'.len == 2
    assert int(`\x80`) == 128 && `\xff` == rune(255) && `\377` == `\xff`
    assert `🚀` == `\U0001f680` && `★` == `\u2605`
    assert `★` == `\xe2\x98\x85` && `★` == `\342\230\205`
}
""")
    invalid_rune = run(CFABRIC, "--lang=v", "-e", "fn main() { assert `ab` == 0 }", check=False)
    assert invalid_rune.returncode and "expected a single rune" in invalid_rune.stderr, invalid_rune
    invalid_octal_rune = run(CFABRIC, "--lang=v", "-e", r"fn main() { assert `\00` == 0 }", check=False)
    assert invalid_octal_rune.returncode and "invalid rune escape" in invalid_octal_rune.stderr, invalid_octal_rune

    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    values := [10, 20, 30]
    mut total := 0
    for i in 0 .. values.len {
        total += values[i]
    }
    assert total == 60 && 'café'[3] == 195
}
""")
    for index in ("-1", "3"):
        invalid_index = run(
            CFABRIC, "--lang=v", "-e", f"fn main() {{ println([10, 20, 30][{index}]) }}", check=False
        )
        assert invalid_index.returncode == 1 and "index out of range" in invalid_index.stderr, invalid_index

    flow = EXAMPLES / "control_flow.v"
    assertions = EXAMPLES / "control_flow_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        assert run(CFABRIC, flow, env=env).stdout == "45\nwithin range\n"
        assert run(CFABRIC, assertions, env=env).stdout == ""
        for fixture in ("c_intrinsics_test.v", "channels_test.v", "closures_test.v",
                        "collection_methods_test.v", "comptime_types_test.v", "constant_aliases_test.v",
                        "constant_maps_test.v",
                        "enums_test.v", "generics_test.v", "if_guards_test.v", "interfaces_test.v",
                        "multiple_returns_test.v", "nested_records_test.v", "operator_aliases_test.v",
                        "options_test.v", "option_pointers_test.v", "owned_arrays_test.v", "packed_records_test.v",
                        "record_arrays_test.v",
                        "record_pointers_test.v", "results_test.v", "runtime_collection_constants_test.v",
                        "static_locals_test.v", "static_methods_test.v", "string_escapes_test.v", "string_references_test.v",
                        "sum_types_test.v", "unions_test.v"):
            assert run(CFABRIC, EXAMPLES / fixture, env=env).stdout == ""
        run(CFABRIC, "--lang=v", "-e", """
const backend = @BACKEND
fn main() {
    $if @BACKEND == 'c' { assert false }
    $if @BACKEND != 'c' { assert backend == 'native' && @BACKEND == backend }
}
""")
        compile_time = EXAMPLES / "compile_time.v"
        assert run(CFABRIC, compile_time, env=env).stdout == "Hello from V\n"
        traced = "greet called\nHello from V\ngreet called\nTracing is enabled\n"
        assert run(CFABRIC, "-D", "trace", compile_time, env=env).stdout == traced

    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        obj = directory / "hello.o"
        exe = directory / "hello"
        run(CFABRIC, "-o", exe, HELLO)
        assert run(exe).stdout == expected
        run(CFABRIC, "-c", "-o", obj, HELLO)
        run("cc", obj, "-o", exe)
        assert run(exe).stdout == expected

        # A C object can supply the native symbol used by the V entry point.
        hook = directory / "hook.c"
        hook.write_text('#include <stdio.h>\nint puts(const char *text) { return printf("C: %s\\n", text); }\n')
        hook_obj = directory / "hook.o"
        run("cc", "-c", hook, "-o", hook_obj)
        run(CFABRIC, "-o", exe, HELLO, hook_obj)
        assert run(exe).stdout == "C: " + expected

        run(CFABRIC, "-o", exe, assertions)
        assert run(exe).stdout == ""

        host_arch = "arm64" if platform.machine() in ("arm64", "aarch64") else "amd64"
        for suffix in ("c", host_arch):
            qualified_test = directory / f"qualified_test.{suffix}.v"
            qualified_test.write_text("""
fn testsuite_begin() { println('begin') }
fn test_body() { println('body') }
fn testsuite_end() { println('end') }
""")
            assert run(CFABRIC, qualified_test).stdout == "begin\nbody\nend\n"

        target = directory / "target.v"
        target.write_text("""
fn main() {
    $if windows && amd64 {
        println('v-target-windows-x64')
    } $else $if linux && arm64 {
        println('v-target-linux-arm64')
    } $else {
        println('v-target-other')
    }
}
""")
        run(CFABRIC, "--target=x86_64-windows", "-c", "-o", obj, target)
        artifact = obj.read_bytes()
        assert b"v-target-windows-x64\0" in artifact
        assert b"v-target-other\0" not in artifact
        run(CFABRIC, "--os=linux", "--arch=arm64", "-c", "-o", obj, target)
        artifact = obj.read_bytes()
        assert b"v-target-linux-arm64\0" in artifact
        assert b"v-target-windows-x64\0" not in artifact

        invalid = directory / "invalid.v"
        invalid.write_text("fn main() {\n    break\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode != 0
        assert f"{invalid}:2: V: break and continue require an enclosing for loop" in failed.stderr

        invalid.write_text("fn main() {\n    assert 1 == 2, 'assertion sentinel'\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode == 1
        assert failed.stderr == "assertion sentinel\n"

        invalid.write_text("""
fn detail(value int) string {
    println('message evaluated')
    return 'value: ${value}'
}

fn main() {
    assert true, detail(1)
    assert false, '${detail(2)}'
}
""")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode == 1 and failed.stdout == "message evaluated\n", failed
        assert failed.stderr == "value: 2\n", failed

        invalid.write_text("fn main() { assert true, 42 }")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode and "expected string, got int" in failed.stderr, failed

        invalid.write_text("fn main() {\n    defer { println('cleanup') }\n    panic('panic sentinel')\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode == 1
        assert failed.stderr == "V panic: panic sentinel\n"
        assert failed.stdout == ""

        invalid.write_text("fn main() {\n    exit(7)\n}\n")
        assert run(CFABRIC, invalid, check=False).returncode == 7

        large = directory / "large.v"
        large.write_text("/*" + " " * (1024 * 1024) + "*/\nfn main() { println('loaded') }\n")
        failed = run(CFABRIC, large, check=False)
        assert failed.returncode and "source exceeds the 1 MiB static buffer" in failed.stderr, failed
        assert run(CFABRIC, "--grow-buffers", large).stdout == "loaded\n"

    print("PASS: native V control flow, tests, objects, executables, C linking and diagnostics")


def test_dos32():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        hello = root / "hello.exe"
        run(CFABRIC, "--target=i386-dos", "--lang=v", "-o", hello, "-e",
            'fn main() { println("Hello World") }')
        image = hello.read_bytes()
        assert image[:2] == b"MZ"
        payload = bytes.fromhex("0e 1f ba 0e 00 b4 09 cd 21 b8 00 4c cd 21") + b"Hello World\r\n$"
        # The console writer pads the MZ file to a complete 512-byte page.
        assert image[32:] == payload.ljust(512 - 32, b"\0")

        source = root / "conditions.v"
        source.write_text("""fn main() {
    $if msdos && i386 && x32 && !x64 && little_endian && freestanding && !posix {
        println('DOS conditions')
    } $else {
        println('wrong target')
    }
}
""")
        conditions = root / "conditions.exe"
        run(CFABRIC, "--target=i386-dos", "-o", conditions, source)
        assert b"DOS conditions\r\n$" in conditions.read_bytes()
        assert b"wrong target" not in conditions.read_bytes()

        dynamic = root / "dynamic.exe"
        run(CFABRIC, "--target=i386-dos", "--lang=v", "-o", dynamic, "-e", """
fn factorial(n int) int {
    if n <= 1 { return 1 }
    return n * factorial(n - 1)
}
fn main() {
    if factorial(5) == 120 { println('protected mode') }
}
""")
        assert dynamic.read_bytes()[:2] == b"MZ"
        assert len(dynamic.read_bytes()) > 60

        failed = run(CFABRIC, "--target=i386-dos", "--lang=v", "-o", root / "bad.exe", "-e",
                     "fn main() { println(42) }", check=False)
        assert failed.returncode == 1
        assert "i386-dos has no hosted runtime for 'printf'" in failed.stderr
    print("PASS: V i386-dos console, conditions, protected mode and runtime diagnostic")


def test_optimization_flags():
    env = {**os.environ, "CF_OPT_TRACE": "1"}
    env.pop("CF_NO_OPT", None)
    source = EXAMPLES / "control_flow.v"
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "app"
        for flags, optimized in (([], True), (["-O0"], False),
                                 (["-O0", "-O2"], True), (["-O2", "-O0", "-lm"], False)):
            result = run(CFABRIC, *flags, "-o", exe, source, env=env)
            assert ("[opt]" in result.stderr) == optimized, result
            assert run(exe).stdout == "45\nwithin range\n"
        result = run(CFABRIC, "-O0", "--link", source, env=env)
        assert "[opt]" not in result.stderr and result.stdout == "45\nwithin range\n", result


def test_macho_executable():
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        exe = root / "app"
        env = {**os.environ, "PATH": tmp}
        run(CFABRIC, "-o", exe, HELLO, env=env)
        assert run(exe).stdout == "Hello, world!\n"
        source = root / "probe.v"
        source.write_text("#flag -lm\nfn C.sqrt(x f64) f64\nfn C.missing_v_symbol()\n"
                          "fn main() { assert C.sqrt(81) == 9 }\n")
        run(CFABRIC, "-o", exe, source, env=env)
        run(exe)
        for flag in ("--linker=system", "-g"):
            result = run(CFABRIC, flag, "-o", exe, HELLO, env=env, check=False)
            assert result.returncode and "cannot run cc" in result.stderr, result
        source.write_text("fn C.missing_v_symbol()\nfn main() { C.missing_v_symbol() }\n")
        failed = run(CFABRIC, "-o", exe, source, check=False)
        assert failed.returncode and "missing_v_symbol" in failed.stderr, failed
        run(exe)  # A failed link preserves the previous executable.


def test_modules():
    with tempfile.TemporaryDirectory() as tmp:
        project = Path(tmp)
        files = {
            "v.mod": "Module { name: 'probe' base_url: 'src' dependencies: [] }\n",
            "app/main.v": (
                "module main\nimport geom as g { answer, Pair, Digits, marker, answer_id }\nimport probe\n"
                "import geom.scalar as _\nimport probe.util as _\n"
                "const public_id = g.answer_id\n"
                "const combined = g.answer_id + answer_id * 2\n"
                "const origin = g.Pair.make(0)\n"
                "const elapsed = g.Duration(250)\n"
                "const by_name = {'first': Pair{value: 7}}\n"
                "struct Bag {\n"
                "    entries Digits = g.make_digits(42)\n"
                "    empty Digits\n"
                "}\n"
                "fn make_bag() Bag { return Bag{} }\n"
                "fn echo(pair Pair) int { return pair.value }\n"
                "fn bounded[T g.Number](value T) T { return g.numeric[T](value) }\n"
                "fn main() {\n"
                "    latest_pair = Pair.make(19)\n"
                "    assert g.latest_value() == 19 && latest_pair.value == 19\n"
                "    assert probe.offset() == 8 && probe_offset == 21\n"
                "    bag := make_bag()\n"
                "    assert bag.entries.len == 2 && bag.entries[0] == 42 && bag.entries[1] == 17\n"
                "    assert bag.empty.len == 0 && Bag{entries: Digits([]u8{})}.entries.len == 0\n"
                "    assert public_id == 42 && marker == `!`\n"
                "    assert combined == 126\n"
                "    assert origin.value == 0 && Pair.make(3).value == 3\n"
                "    assert g.Pair.make(4).value == 4\n"
                "    pairs := [Pair{value: 5}]\n"
                "    assert pairs.head() == 5\n"
                "    assert by_name.head() == 7\n"
                "    assert bounded[int](3) == 3\n"
                "    assert i64(elapsed) == i64(250)\n"
                "    selected := $if feature ? { extra() } $else { 0 }\n"
                "    println(echo(Pair{value: answer()}) + correction() + probe.offset() + selected)\n"
                "}\n"
            ),
            "app/helpers.v": "module main\nfn correction() int { return -1 }\n",
            "app/skip_d_optional.v": "module main\nfn broken() { missing() }\n",
            "app/selected_d_feature.v": "module main\nfn extra() int { return 7 }\n",
            "app/selected_notd_feature.v": "module main\nfn extra() int { return 0 }\n",
            "app/skip_test.v": "module main\nfn test_skip() { assert false }\n",
            "geom/alias.v": "@[alias: '@VMODROOT/lib/geom']\nmodule geom\n",
            "lib/geom/value.v": (
                "@[has_globals; manualfree]\nmodule geom\nimport geom.scalar\npub struct Pair { pub: value int }\n"
                "__global latest_pair Pair\n"
                "__global probe_offset = 21\n"
                "@[_linker_section: '.requests']\n@[cinit]\n__global ( volatile section_probe = 7 )\n"
                "pub fn latest_value() int { return latest_pair.value }\n"
                "pub fn Pair.make(value int) Pair { return Pair{value: value} }\n"
                "pub fn (pairs []Pair) head() int { return pairs[0].value }\n"
                "pub fn (pairs map[string]Pair) head() int { return pairs['first'].value }\n"
                "pub type Number = int | f64\n"
                "pub type Duration = i64\n"
                "pub fn numeric[T Number](value T) T { return value }\n"
                "pub type Digits = Bytes\ntype Bytes = []u8\n"
                "pub fn make_digits(initial u8) Digits { return Digits([initial, 17]) }\n"
                "pub const answer_id = 42\npub const marker = `!`\n"
                "pub fn answer() int { return scalar.value() }\n"
            ),
            "lib/geom/scalar/value.v": "@[manualfree]\nmodule scalar\npub fn value() int { return 43 }\n",
            "src/probe.v": (
                "module probe\nimport probe.util\nconst probe_offset = 8\n"
                "pub fn offset() int { assert util.offset() == probe_offset return probe_offset }\n"
            ),
            "util/offset.v": "module util\npub fn offset() int { return 8 }\n",
        }
        for name, source in files.items():
            path = project / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
        assert run(CFABRIC, project / "app").stdout == "50\n"
        assert run(CFABRIC, "-Dfeature", project / "app").stdout == "57\n"
        assert run(CFABRIC, project / "app/main.v").stdout == "50\n"
        assert run(CFABRIC, "-Dfeature", project / "app/main.v").stdout == "57\n"
        assert run(CFABRIC, "--link", project / "app").stdout == "50\n"
        exe = project / "probe"
        run(CFABRIC, "-o", exe, project / "app")
        assert run(exe).stdout == "50\n"

        imported = project / "lib/geom/value.v"
        failed = run(CFABRIC, "-o", imported, project / "app", check=False)
        assert failed.returncode and "is an input file" in failed.stderr, failed
        assert imported.read_text() == files["lib/geom/value.v"]

        imported.write_text(files["lib/geom/value.v"].replace("pub fn Pair.make", "fn Pair.make"))
        failed = run(CFABRIC, project / "app", check=False)
        assert failed.returncode and "method 'make' is private" in failed.stderr, failed
        imported.write_text(files["lib/geom/value.v"])

        (project / "lib/geom/scalar/value.v").write_text("module scalar\nfn value() int { return 43 }\n")
        failed = run(CFABRIC, project / "app", check=False)
        assert failed.returncode and "function 'value' is private" in failed.stderr, failed


def test_generic_positional_initializers():
    source = """
fn number[T]() T { return T{3} }
fn pair[T]() T { return T{3, 5} }
fn repeated[T]() T { return T{len: 2, init: 7} }
fn main() {
    assert number[int]() == 3
    assert number[f64]() == 3.0
    assert number[bool]()
    assert pair[[]u8]() == [u8(3), 5]
    assert pair[[2]int]() == [3, 5]!
    assert repeated[[]int]() == [7, 7]
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    invalid = source.replace("pair[[2]int]() == [3, 5]!", "pair[[3]int]().len == 3")
    failed = run(CFABRIC, "--lang=v", "-e", invalid, check=False)
    assert failed.returncode and "wrong number of elements" in failed.stderr, failed


def test_embedded_arguments_and_reference_guards():
    run(CFABRIC, "--lang=v", "-e", """
struct Padding {
    pad int
}
struct Base {
    n int
}
struct Mid {
    Padding
    Base
}
struct Outer {
    Mid
}
fn read(b &Base) int {
    return b.n
}
fn by_value(b Base) int {
    return b.n
}
fn main() {
    x := &Outer{Mid{Padding{11}, Base{42}}}
    assert read(x) == 42
    assert by_value(*x) == 42
}
""")
    run(CFABRIC, "--lang=v", "-e", """
struct Entry { n int }
type Value = Entry | int
type Both = Entry | &Entry
fn main() {
    a := &Value(Entry{7})
    if a is &Entry {
        assert a.n == 7
    } else {
        assert false
    }
    b := &Both(Entry{9})
    assert b !is &Entry
    c := &Both(&Entry{11})
    assert c is &Entry
}
""")


def test_generic_member_access():
    with tempfile.TemporaryDirectory() as tmp:
        project = Path(tmp)
        (project / "v.mod").write_text("Module { name: 'probe' }\n")
        (project / "inspect").mkdir()
        (project / "inspect/inspect.v").write_text(
            "module inspect\n"
            "pub fn read[T](obj T) string { return obj.label() + obj.text }\n"
            "pub struct Other { text string }\n"
            "pub fn other() Other { return Other{'other'} }\n"
        )
        main = project / "main.v"
        source = (
            "module main\nimport inspect\n"
            "struct Local { text string }\n"
            "fn (obj Local) label() string { return 'label: ' }\n"
        )
        main.write_text(source + "fn main() { assert inspect.read(&Local{'test'}) == 'label: test' }\n")
        run(CFABRIC, main)
        main.write_text(source + "fn main() { println(inspect.other().text) }\n")
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "field 'text' of 'Other' is private" in failed.stderr, failed


def test_sibling_module():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        project = root / "toolkit"
        (project / "app").mkdir(parents=True)
        (project / "lib").mkdir()
        (project / "v.mod").write_text("Module { name: 'toolkit' base_url: 'lib' }\n")
        main = project / "app/desktop.v"
        main.write_text("module main\nimport toolkit\nfn main() { println(toolkit.ImageMode.blocks.width()) }\n")
        (project / "lib/draw.v").write_text(
            "module toolkit\nimport pixels\npub type ImageMode = pixels.Mode\n")
        (root / "pixels").mkdir()
        (root / "pixels/value.v").write_text(
            "module pixels\npub enum Mode { blocks }\npub fn (m Mode) width() int { return 42 }\n")
        (root / ".v.mod.stop").touch()
        assert run(CFABRIC, main).stdout == "42\n"

        (project / ".v.mod.stop").touch()
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "cannot find module 'pixels'" in failed.stderr, failed


def test_main_file():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "v.mod").write_text("Module { name: 'probe' }\n")
        src = root / "src"
        src.mkdir()
        main = src / "main.v"
        main.write_text("""
module main
const version = '0.1.0'
fn main() {
    cli() or { panic(err) }
}
""")
        cli = src / "cli.v"
        cli.write_text("module main\nfn cli() ! { println('version ${version}') }\n")
        (src / "cli_test.v").write_text("module main\nfn cli() ! { assert false }\n")
        (src / "other.v").write_text("module other\nimport missing\n")
        (src / "alias_main.v").symlink_to(main)
        assert run(CFABRIC, main).stdout == "version 0.1.0\n"
        exe = root / "app"
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == "version 0.1.0\n"
        failed = run(CFABRIC, "-o", cli, main, check=False)
        assert failed.returncode and "is an input file" in failed.stderr, failed

        standalone = src / "standalone.v"
        standalone.write_text("module main\nfn main() { println('standalone') }\n")
        assert run(CFABRIC, standalone).stdout == "standalone\n"
        main.write_text("fn main() { println('script') }\n")
        assert run(CFABRIC, main).stdout == "script\n"


def test_import_resolution():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        files = {
            "v.mod": "Module { name: 'probe' }\n",
            "app/nested/run.v": """
import choice
import nearby
import west
import east

fn main() {
    assert choice.tag() == 5
    assert nearby.tag() == 7
    println(west.tag())
    println(east.tag())
}
""",
            "choice/value.v": "module choice\npub fn tag() int { return 5 }\n",
            "app/nested/choice/value.v": "module choice\npub fn tag() int { return 99 }\n",
            "app/nearby/value.v": "module nearby\npub fn tag() int { return 7 }\n",
            "west/west.v": "module west\nimport leaf\npub fn tag() int { return leaf.tag() }\n",
            "east/east.v": "module east\nimport leaf\npub fn tag() int { return leaf.tag() }\n",
            "west/leaf/value.v": "module leaf\npub fn tag() int { return 11 }\n",
            "east/leaf/value.v": "module leaf\npub fn tag() int { return 21 }\n",
            "app/test_app/helpers.v": """
module main
fn helper() int { return 23 }
fn main() { assert false }
fn test_helper() { assert false }
fn testsuite_begin() { assert false }
""",
            "app/test_app/selected_test.v": "module main\nfn test_selected() { assert helper() == 23 }\n",
            "app/test_app/unselected_test.v": "module main\nfn test_selected() { assert false }\n",
            "app/test_app/unrelated.v": "module unrelated\nfn wrong_file() { assert false }\n",
        }
        for name, contents in files.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents)
        assert run(CFABRIC, root / "app/nested/run.v").stdout == "11\n21\n"
        assert run(CFABRIC, root / "app/test_app/selected_test.v").stdout == ""


def test_tender_language_cases():
    with tempfile.TemporaryDirectory() as tmp:
        project = Path(tmp)
        (project / "v.mod").write_text("Module { name: 'probe' }")
        (project / "choice").mkdir()
        (project / "choice" / "value.v").write_text(
            "module choice\npub fn value() int { return 7 }\npub struct Ticket { pub: id int }\n"
            "pub fn echo[T](v T) T { return v }\n"
        )
        main = project / "main.v"
        main.write_text("""
module main

$if missing ? {
    import unavailable as selected
} $else $if linux || macos {
    import choice as selected
} $else {
    import choice as selected
}

enum Operation {
    union
    difference
}

const operations = [Operation.union, .difference]!

struct Point {
    x int
}

fn (point &Point) count(steps int) int {
    if steps == 0 { return point.x }
    return point.count(steps - 1) + 1
}

fn count(point &Point) int {
    return point.count(2)
}

fn capture(point &Point) fn () int {
    return fn [point] () int { return point.x }
}

fn captured_value() fn () int {
    point := Point{42}
    return capture(&point)
}

fn number() f64 {
    return 1.25
}

fn identity[T](value T) T {
    return value
}

fn get(points []Point, i int) ?Point {
    return points[i] or { none }
}

fn main() {
    assert operations[0] == .union
    assert selected.value() == 7
    echo := selected.echo[int]
    assert echo(7) == 7
    ticket := selected.Ticket{id: 7}
    assert ticket.str() == 'choice.Ticket{\\n    id: 7\\n}'
    maybe := ?int(3)
    assert identity(maybe or { 0 }) == 3
    path := 'a/b'
    assert identity(path.all_before('/')) == 'a'
    assert identity(path.all_after('/')) == 'b'
    point := identity(Point{3})
    assert count(&point) == 5
    read := captured_value()
    assert read() == 42
    points := [point]
    assert point in points && Point{4} !in points
    rows := identity(points.filter(it.x > 0).map({'x': it.x}))
    assert rows[0]['x'] == 3
    assert get(points, 0) != none && get(points, 1) == none
    mut values := map[int][]int{}
    for i in 0 .. 10 { values[i % 3] << i }
    assert values[0] == [0, 3, 6, 9] && values[1] == [1, 4, 7]
    mut narrowed := f32(0)
    narrowed = number()
    assert narrowed == f32(1.25)
}
""")
        run(CFABRIC, main)
        missing = run(CFABRIC, "-Dmissing", main, check=False)
        assert missing.returncode and "cannot find module 'unavailable'" in missing.stderr, missing


def test_c_source_overrides():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        overrides = root / "overrides"
        overrides.mkdir()
        (overrides / "choose.v").write_text("""
module overrides
pub struct Item {}
@[export: 'probe_selected']
pub fn selected() int { return 11 }
pub fn common_only() int { return 3 }
pub fn (item Item) code() int { return 4 }
pub fn generic[T](item T) int { return 5 }
pub fn trace() { println('common') }
""")
        (overrides / "choose.c.v").write_text("""
module overrides
@[export: 'probe_selected']
pub fn selected(value int) int { return 22 + value }
pub fn (item Item) code() int { return 8 }
pub fn generic[T](item T) int { return 9 }
@[if feature ?]
pub fn trace() { println('specialized') }
""")
        main = root / "main.v"
        main.write_text("""
module main
import overrides
fn main() {
    item := overrides.Item{}
    assert overrides.selected(1) == 23 && overrides.common_only() == 3
    assert item.code() == 8 && overrides.generic[int](1) == 9
    overrides.trace()
}
""")
        assert run(CFABRIC, main).stdout == ""
        exe = root / "overrides-check"
        run(CFABRIC, "-Dfeature", "-o", exe, main)
        assert run(exe).stdout == "specialized\n"

        (overrides / "unrelated.c.v").write_text("module overrides\npub fn common_only() int { return 7 }\n")
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "duplicate function 'common_only'" in failed.stderr, failed


def test_reachable_imports():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        helper = root / "helper"
        helper.mkdir()
        (helper / "constants.h").write_text("#define CF_HELPER_TOKEN 27\n")
        (helper / "constants.c.v").write_text('module helper\n#include "@DIR/constants.h"\n')
        (helper / "helper.v").write_text("""
module helper
const start = start_value()
pub const enabled = true
pub const fault = error('module fault')
pub struct Secret {
    value int
}
pub fn secret() Secret { return Secret{value: 42} }
fn start_value() int {
    print('constant ')
    return 5
}
fn init() { print('init ') }
fn value() int { return start }
pub fn callback() fn () int { return value }
pub fn unavailable() { missing_body_function() }
pub fn unused() {
""" + "    println('unused body')\n" * 24_000 + "}\n")
        main = root / "main.v"
        main.write_text("""
import helper
fn reveal[T](secret T) int {
    mut result := 0
    $for field in T.fields {
        result += secret.$(field.name)
    }
    return result
}
fn main() {
    assert C.CF_HELPER_TOKEN == 27
    assert helper.fault.msg() == 'module fault'
    assert reveal(helper.secret()) == 42
    callback := helper.callback()
    if helper.enabled { println(callback()) }
}
""")
        assert run(CFABRIC, "--grow-buffers", main).stdout == "constant init 5\n"
        exe = root / "reachable"
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == "constant init 5\n"
        main.write_text("import helper\nfn main() { helper.unavailable() }\n")
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "unknown function 'missing_body_function'" in failed.stderr, failed


def test_platform_conditions():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "main.v"
        source.write_text("""
fn main() {
    $if js || js_node || js_browser || js_freestanding {
        println('js-backend')
    } $else $if wasm32 {
        println('wasm-backend')
    } $else $if windows && !js {
        println('windows-platform')
    } $else $if dragonfly || termux || solaris || qnx || haiku || serenity || vinix || wasm32_emscripten {
        println('other-platform')
    } $else $if bsd {
        println('bsd-platform')
    } $else {
        println('default-platform')
    }
}
""")
        for platform, expected in (
            ("linux", b"default-platform"), ("freebsd", b"bsd-platform"), ("windows", b"windows-platform"),
        ):
            obj = root / f"{platform}.o"
            run(CFABRIC, f"--os={platform}", "--arch=x64", "-c", "-o", obj, source)
            artifact = obj.read_bytes()
            assert expected + b"\0" in artifact
            assert b"other-platform\0" not in artifact
            assert b"js-backend\0" not in artifact
            assert b"wasm-backend\0" not in artifact


def test_arch_source_overrides():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        overrides = root / "overrides"
        overrides.mkdir()
        (overrides / "choose.v").write_text("""
module overrides
pub fn selected() string { return 'portable-choice' }
pub fn common_only() string { return 'portable-helper' }
pub fn generic[T](item T) string { return 'portable-generic' }
""")
        for arch in ("arm64", "amd64"):
            (overrides / f"choose.{arch}.v").write_text(f"""
module overrides
pub fn selected() string {{ return '{arch}-choice' }}
pub fn generic[T](item T) string {{ return '{arch}-generic' }}
""")
        (overrides / "unsupported.riscv64.v").write_text("module overrides\nimport unavailable\n")
        main = root / "main.v"
        main.write_text("""
module main
import overrides
fn main() {
    println(overrides.selected())
    println(overrides.generic[int](1))
    println(overrides.common_only())
}
""")
        obj = root / "choose.o"
        for arch, selected, excluded in (
            ("arm64", b"arm64", b"amd64"),
            ("x64", b"amd64", b"arm64"),
        ):
            run(CFABRIC, "--os=linux", f"--arch={arch}", "-c", "-o", obj, main)
            artifact = obj.read_bytes()
            assert selected + b"-choice\0" in artifact and selected + b"-generic\0" in artifact
            assert excluded + b"-choice\0" not in artifact
            assert b"portable-choice\0" not in artifact and b"portable-helper\0" in artifact

        (overrides / "choose.c.v").write_text("""
module overrides
pub fn selected() string { return 'c-choice' }
""")
        assert run(CFABRIC, main).stdout.splitlines() in (
            ["c-choice", "arm64-generic", "portable-helper"],
            ["c-choice", "amd64-generic", "portable-helper"],
        )


def test_sqlite_bound_values(vroot):
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        main.write_text("""module main
import db.sqlite

@[table: 'quoted items']
struct Item {
    id int @[primary; sql: serial]
    name string
    labels []Label @[fkey: 'item_id']
}
struct Label {
    id int @[primary; sql: serial]
    item_id int
    text string @[sql: 'display text']
}
struct Search {
    name ?string
    id ?int
}
fn main() {
    mut db := sqlite.connect(':memory:')!
    defer { db.close() or { panic(err) } }
    sql db { create table Item create table Label }!
    name := "O'Brien"
    item := Item{name: name, labels: [Label{text: name}, Label{text: 'second'}]}
    changed := sql db { insert item into Item }!
    assert changed == 1
    rows := sql db { select from Item where name == name }!
    assert rows.len == 1
    assert rows[0].name == name
    assert rows[0].id == 1
    assert rows[0].labels.len == 2
    assert rows[0].labels[0].item_id == rows[0].id
    assert rows[0].labels[0].text == name
    request := Search{name: name}
    filters := {
        if n := request.name { name == n },
        if i := request.id { id == i }
    }
    filtered := sql db { dynamic select from Item where filters limit 1 }!
    assert filtered.len == 1
    assert filtered[0].labels[1].text == 'second'
    labels := sql db { select count from Label where item_id == 1 }!
    assert labels == 2
    sql db { drop table Item }!
    empty := sql db { select from Item } or { []Item{} }
    assert empty.len == 0
}
""")
        env = dict(os.environ, VROOT=str(vroot.resolve()), VLIBROOT=str(vroot.resolve() / "vlib"))
        run(CFABRIC, "--grow-buffers", main, env=env)


def test_atomic_integer_updates():
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        main.write_text("""module main
struct Counter {
mut:
    prefix int
    count atomic int
}
fn main() {
    mut counter := Counter{prefix: 7}
    counter.count = 4
    counter.count++
    counter.count -= 2
    assert counter.count == 3
    assert counter.prefix == 7
    atomic n := 1
    n += 3
    assert n == 4
}
""")
        run(CFABRIC, main)


def test_nested_sum_and_fixed_row():
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        main.write_text("""module main
type Leaf = int | string
type Tree = Leaf | bool
fn size(t Tree) int {
    return match t {
        int { t }
        string { t.len }
        bool { 0 }
    }
}
fn main() {
    assert size(7) == 7
    assert size('abc') == 3
    assert size(true) == 0
    rows := [[1, 2]!, [3, 4]!]!
    second := unsafe { &rows[0] + 1 }
    assert unsafe { (*second)[0] } == 3
}
""")
        run(CFABRIC, main)


def test_generic_receiver_and_comptime_iteration():
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        main.write_text("""module main
struct Box[T] {
    value T
}
fn (b Box[[]T]) first() T {
    return b.value[0]
}
fn sample(a int, b string) {}
fn main() {
    b := Box[[]int]{value: [7, 9]}
    assert b.first() == 7
    mut names := []string{}
    $for param in sample.params {
        names << param.name
    }
    assert names == ['a', 'b']
    source := '  a b  '
    mut words := []string{}
    $for word in source.fields() {
        words << word
    }
    assert words == names
}
""")
        run(CFABRIC, main)


def test_constant_strings_and_method_attributes():
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        main.write_text("""module main

const route = '  GET /items  '.trim_space().all_after(' ')
const labels = ['path=${route}']

struct Routes {}

@['GET /items']
fn (r Routes) list() {}

fn (r Routes) helper() {}

fn main() {
    assert labels[0] == 'path=/items'
    mut hits := []string{}
    $for method in Routes.methods {
        $if method.attrs.len > 0 && method.attrs[0].starts_with('GET ') {
            hits << method.name
        }
        $if 'GET /items' in method.attrs {
            assert method.attrs.contains('GET /items')
        }
    }
    assert hits == ['list']
    path := 'a/b/c'
    assert path.all_before_last('/') == 'a/b'
    assert path.all_after_last('/') == 'c'
    assert path.count('/') == 2
}
""")
        run(CFABRIC, main)


def test_source_location_literals():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        (root / "v.mod").write_text("Module { name: 'probe' }\n")
        dependency = root / "dependency"
        dependency.mkdir()
        (dependency / "dep.v").write_text("""module dependency
pub const location = @DIR
pub fn source() string { return @FILE }
""")
        main = root / "main.v"
        main.write_text("""import dependency
const source = @FILE
const line = @LINE
fn main() {
    assert line == '3'
    assert @LINE == '6'
    assert @FILE == @DIR + '/main.v'
    println(source)
    println(dependency.location)
    println(dependency.source())
    assert after_body() == '16'
}
/* A comment with } and a newline
   between two declarations. */
fn after_body() string {
    return @LINE
}
""")
        assert run(CFABRIC, main).stdout.splitlines() == [str(main), str(dependency), str(dependency / "dep.v")]


def test_template_and_embedded_file():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "main.txt").write_text("@if visible\n@for item in items\n@include 'item.txt'\n@end\n@end\n")
        (root / "item.txt").write_text("@@name @item: ${item * 2}")
        (root / "prompt.txt").write_text("  hello\n")
        (root / "data.bin").write_bytes(b"a\0b")
        main = root / "main.v"
        main.write_text(r"""fn main() {
    visible := true
    items := [1, 3]
    path := 'main.txt'
    assert $tmpl(path) == '@name 1: 2\n@name 3: 6\n'
    data := $embed_file('data.bin').to_string()
    assert data.len == 3 && data[1] == 0 && data[2] == 98
    assert @FILE_LINE == 'main.v:8'
    assert @LOCATION.ends_with('main.v:9, main.main')
    assert @CCOMPILER.len > 0
    assert prompt == '  hello'
    assert version == 'hello'
}

const prompt = $embed_file('prompt.txt').to_string().trim_right('\n')
const version = $embed_file('prompt.txt').to_string().trim_space()
""")
        run(CFABRIC, main)


def test_manifest_literal():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "app/main.v"
        main.parent.mkdir()
        dependency = root / "dependency"
        dependency.mkdir()
        project = "Module { name: 'probe' version: '1.2.3' }\n"
        nested = "Module { name: 'dependency' version: '9.8.7' }\n"
        (root / "v.mod").write_text(project)
        (dependency / "v.mod").write_text(nested)
        (dependency / "marker.h").write_text("/* dependency marker */\n")
        (dependency / "dep.v").write_text("""
module dependency
#include "@VMODROOT/marker.h"
pub fn manifest() string {
    assert @VMODROOT == @DIR
    return @VMOD_FILE
}
""")
        main.write_text("""
import dependency
const manifest = @VMOD_FILE
fn main() {
    assert manifest == @VMOD_FILE
    print(manifest)
    print(dependency.manifest())
}
""")
        assert run(CFABRIC, main).stdout == project + nested
        exe = root / "probe"
        run(CFABRIC, "-o", exe, main)
        (root / "v.mod").unlink()
        (dependency / "v.mod").unlink()
        assert run(exe).stdout == project + nested
        main.write_text("fn main() { print(@VMOD_FILE) }\n")
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "@VMOD_FILE requires a v.mod file" in failed.stderr, failed


def test_results():
    source = """
struct Manifest { version string }

fn decode(ok bool) !Manifest {
    if !ok { return error('invalid manifest') }
    return Manifest{version: '1.2.3'}
}

fn forwarded(ok bool) !Manifest {
    return decode(ok)
}

fn propagated(ok bool) !int {
    defer { print('cleanup ') }
    value := forwarded(ok)!
    return if value.version == '1.2.3' { 42 } else { 0 }
}

fn check(ok bool) ! {
    if !ok { return error('check failed') }
}

fn byte_at(text string, i int) !u8 { return text[i]! }
fn item_at(items []int, i int) !int { return items[i]! }

fn main() {
    bad_byte := byte_at('abc', 3) or {
        assert '${err}' == 'none' && err.msg() == ''
        u8(0)
    }
    bad_index := item_at([1], 1) or {
        assert '${err}' == 'none' && err.msg() == ''
        -1
    }
    assert bad_byte == 0 && bad_index == -1
    manifest := forwarded(true) or { Manifest{version: 'fallback'} }
    assert manifest.version == '1.2.3'
    fallback := forwarded(false) or {
        assert err.msg() == 'invalid manifest'
        Manifest{version: 'fallback'}
    }
    assert fallback.version == 'fallback'
    assert (propagated(true) or { 0 }) == 42
    assert (propagated(false) or { 7 }) == 7
    check(true)!
    check(false) or { println(err.msg()) }
}
"""
    expected = "cleanup cleanup check failed\n"
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == expected
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "results.v"
        exe = Path(tmp) / "results"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == expected

        test = Path(tmp) / "fallible_test.v"
        test.write_text("fn test_success() ! { assert true }\n")
        run(CFABRIC, test)
        test.write_text("fn test_absent() ? { return none }\n")
        failed = run(CFABRIC, test, check=False)
        assert failed.returncode and "option not set" in failed.stderr, failed
        test.write_text("fn test_failure() ! { return error('failure') }\n")
        failed = run(CFABRIC, test, check=False)
        assert failed.returncode == 1 and failed.stderr == "V test failed: failure\n", failed

        definitions = """
fn answer(ok bool) !int {
    if !ok { return error('result sentinel') }
    return 42
}

fn maybe(ok bool) ?int {
    if !ok { return none }
    return 42
}
"""
        test.write_text(definitions + """
fn testsuite_begin() { assert answer(true)! == 42 }
fn test_propagation() { assert maybe(true)? == answer(true)! }
fn testsuite_end() { assert maybe(true)? == 42 }
""")
        run(CFABRIC, test)

        for expression, message in (("answer(false)!", "result sentinel"), ("maybe(false)?", "option not set")):
            test.write_text(definitions + f"fn test_propagation() {{ println({expression}) }}")
            failed = run(CFABRIC, test, check=False)
            assert failed.returncode == 1 and failed.stderr == f"V panic: {message}\n", failed
            assert failed.stdout == "", failed

        path.write_text(definitions + "fn main() { assert maybe(true)? == 42 }")
        run(CFABRIC, path)
        test.write_text(definitions + """
fn helper() { println(answer(true)!) }
fn test_propagation() { helper() }
""")
        failed = run(CFABRIC, test, check=False)
        assert failed.returncode and "! propagation requires a result-returning function" in failed.stderr, failed
        test.write_text(definitions + "fn test_propagation() { defer { println(answer(true)!) } }")
        failed = run(CFABRIC, test, check=False)
        assert failed.returncode and "error propagation is illegal inside defer" in failed.stderr, failed


def test_error_payloads():
    source = """
type Code = int
type OtherCode = Code
fn (x Code) msg() string { return 'code ${int(x)}' }
fn (x Code) code() int { return int(x) }

struct Detail { n int }
fn (d Detail) msg() string { return 'detail' }
fn (d Detail) code() int { return d.n }
interface Message { msg() string }
fn as_message() !Message { return Detail{42} }
fn as_pointer() !voidptr { return &Detail{42} }
fn as_detail(e IError) !Detail {
    return match e {
        Detail { e }
        else { error('not a detail') }
    }
}

fn fail() !IError { return error_with_code('outer', 7) }
struct ErrorSlot {
    saved &IError = unsafe { nil }
}
struct LoopIndex {
mut:
    i int
}
fn failure_at(i int) !int { return error_with_code('failed', i + 1) }
fn propagated() !IError { return fail()! }
fn rethrown() !IError { fail() or { return err } return error('unreachable') }
fn recovered() !IError {
    fail() or {
        return unsafe {
            _, err := 1, error('payload')
            err
        }
    }
    return error('unreachable')
}

fn main() {
    mut first := ErrorSlot{}
    for index := LoopIndex{}; index.i < 3; index.i++ {
        failure_at(index.i) or {
            if index.i == 0 { first = ErrorSlot{&err} }
        }
    }
    assert first.saved.msg() == 'failed'
    assert first.saved.code() == 1
    make_error := error
    assert make_error('shared') == error('shared')
    assert make_error('shared') != error('different')
    assert error_with_code('shared', 7) != make_error('shared')
    assert error_with_code('shared', 7) == error_with_code('shared', 7)
    assert recovered()!.msg() == 'payload'
    if _ := propagated() { assert false } else { assert err.code() == 7 }
    if _ := rethrown() { assert false } else { assert err.msg() == 'outer' }
    assert as_message()!.msg() == 'detail'
    p := as_pointer()!
    assert unsafe { (&Detail(p)).n } == 42
    assert as_detail(IError(Detail{8}))!.n == 8
    code := Code(-3)
    mut errors := [IError(&code), IError(OtherCode(0))]
    errors << [Detail{5}]
    assert errors.map(it.code()) == [-3, 0, 5]
    assert errors[0].msg() == 'code -3'
    assert errors[1] is OtherCode
    assert errors[1] as OtherCode == OtherCode(0)
    if _ := as_detail(errors[1]) { assert false } else { assert err.msg() == 'not a detail' }
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "payloads.v"
        exe = Path(tmp) / "payloads"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        run(exe)


def test_numeric_match_patterns():
    run(CFABRIC, "--lang=v", "-e", """
type Code = u32
fn pick(v Code) i64 {
    x := match v {
        Code(1), 2 { 3 }
        4 ... 6 { 5 }
        else { i64(1) << 40 }
    }
    return x
}
fn main() {
    assert pick(Code(2)) == 3
    assert pick(Code(5)) == 5
    assert pick(Code(3)) == i64(1) << 40
}
""")


def test_numeric_alias_operators():
    run(CFABRIC, "--lang=v", "-e", """
type Counter = int
fn (a Counter) * (b Counter) Counter { return Counter(int(a) * 1000 + int(b)) }
type Ratio = f64
fn (a Ratio) - (b Ratio) Ratio { return Ratio(f64(a) * 10 - f64(b)) }
fn main() {
    c := Counter(3)
    assert 2 * c * c == Counter(2003003)
    assert -2 * c == Counter(-1997)
    assert c * 2 == Counter(3002)
    assert typeof(2 * c).name == 'Counter'
    assert typeof(c * 2).name == 'Counter'
    assert 2 + c == 5
    assert int(2) * c == 6
    assert 2.5 - Ratio(3) == Ratio(22)
}
""")


def test_nested_array_bindings():
    run(CFABRIC, "--lang=v", "-e", """
fn rows() ?[][]int { return [[1, 2], [3]] }
fn main() {
    it := 7
    a := [10, 20]
    assert a.filter(if it := rows() { it.any(it.len == 1) } else { false }) == a
    assert a.map([]int{len: it / 10, init: it + index}) == [[0], [0, 2]]
    assert it == 7
}
""")


def test_option_field_casts():
    run(CFABRIC, "--lang=v", "-e", r"""
type Choice = int | string
struct Row {
    text ?string
    choice ?&Choice
}
fn flag(n int) ?bool { return ?bool(n) }
fn main() {
    empty := Row{}
    assert (empty.text as ?string) == none
    assert (empty.text as string) == ''
    item := Choice(42)
    row := Row{text: 'a\x00b', choice: &item}
    assert (row.text as string).len == 3
    assert row.text?.len == 3
    assert (row.text or { '' }).len == 3
    assert (row.choice as int) == 42
    assert (row.choice as Choice) == item
    assert flag(2)?
    assert !flag(0)?
}
""")


def test_optional_calls_and_guards():
    source = """
@[params]
struct Settings { step int = 2 }
struct Box { n int }
fn read(box ?&Box) int {
    if b := box { return b.n }
    return -1
}
fn add(x int, y ?int, z ?int, settings Settings) int {
    return x + (y or { 0 }) + (z or { 0 }) + settings.step
}
fn push(mut xs ?[]int) int {
    return if mut items := xs {
        items << 4
        items.len
    } else { -1 }
}
fn borrow(mut words ?[]string) &[]string {
    if mut items := words { return &items }
    panic('missing words')
}
@[noinline]
fn temporary() &[]string { return borrow(mut ['one', 'two']) }
@[noinline]
fn overwrite() int {
    mut scratch := [512]int{}
    for i in 0 .. scratch.len { scratch[i] = i + 1 }
    return scratch[13]
}
fn bump[T](mut x ?T) {
    if x != none {
        if mut n := x { n++ }
    }
}
fn first() !int { return error('first') }
fn second(ok bool) !int {
    if ok { return 7 }
    return error('second')
}
fn either(ok bool) !int { return first() or { second(ok) } }
fn main() {
    f := add
    assert add(1) == 3
    assert f(1, step: 4) == 5
    assert add(1, 2, step: 5) == 8
    assert read() == -1
    assert read(n: 3) == 3
    mut xs := ?[]int([1, 2])
    assert push(mut xs) == 3
    assert xs or { []int{} } == [1, 2, 4]
    xs = none
    assert push(mut xs) == -1
    mut plain := [1]
    assert push(mut plain) == 2
    assert push(mut plain) == 3
    assert plain == [1, 4, 4]
    saved := temporary()
    assert overwrite() == 14
    assert *saved == ['one', 'two']
    mut words := ?[]string(['a'])
    mut ref := borrow(mut words)
    ref << 'b'
    assert words or { []string{} } == ['a', 'b']
    mut n := ?int(41)
    bump(mut n)
    assert n or { 0 } == 42
    assert either(true)! == 7
    if _ := either(false) { assert false } else { assert err.msg() == 'second' }
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)
    global_guard = """
@[has_globals]
module main
struct Bucket {
mut:
    items ?[]int
}
__global bucket = Bucket{}
fn read_items() []int {
    if items := bucket.items { return items }
    return []
}
fn main() {
    assert read_items().len == 0
    bucket.items = [1, 2]
    mut items := read_items()
    items[0] = 9
    println(read_items())
}
"""
    assert run(CFABRIC, "--lang=v", "-e", global_guard).stdout == "[9, 2]\n"
    assert run(CFABRIC, "-Downership", "--lang=v", "-e", global_guard).stdout == "[1, 2]\n"
    missing = run(CFABRIC, "--lang=v", "-e", """
@[params]
struct Settings { step int }
fn required(x ?int, n int, settings Settings) int { return n }
fn main() { println(required(step: 3)) }
""", check=False)
    assert missing.returncode and "cannot omit a required argument" in missing.stderr, missing


def test_nil_branch_types():
    run(CFABRIC, "--lang=v", "-e", """
type Callback = fn (int) int
fn twice(x int) int { return x * 2 }
fn choose(off bool) Callback { return if off { unsafe { nil } } else { twice } }
fn main() {
    mut p := unsafe { nil }
    assert typeof(p).name == 'voidptr'
    x := 1
    p = voidptr(&x)
    assert p != unsafe { nil }
    assert choose(true) == unsafe { nil }
    assert choose(false)(4) == 8
}
""")


def test_option_literals():
    run(CFABRIC, "--lang=v", "-e", """
struct Box[T] { item ?T }
fn (b Box[T]) get() ?T { return b.item }
fn main() {
    b := Box[?int]{item: 42}
    assert '${b.item}' == 'Option(42)'
    assert '${b.get()}' == 'Option(42)'
    assert Box[?int]{}.get() == none
    if b.item != none {
        assert 'value ${b.item:04d}' == 'value 0042'
    } else { assert false }
}
""")
    source = """
struct Item {
    count int = 9
}

fn main() {
    guarded := ?int(3)
    assert guarded == none || 4 > guarded
    if guarded != none {
        read := fn [guarded] () int { return guarded + 1 }
        assert read() == 4
    }
    absent := ?Item{}
    assert absent == none
    for i in 0 .. 2 {
        inferred := if i == 0 { none } else { Item{count: i} }
        assert (inferred == none) == (i == 0)
        if found := inferred { assert found.count == 1 }
        text := match i { 0 { 'ok' } else { none } }
        assert (text or { 'missing' }) == ['ok', 'missing'][i]
    }
    item := ?Item{count: 0}
    assert item != none
    assert item?.count == 0
    assert ?[2]int{} == none
    assert ?map[string]int{} == none
    array := ?[]int{len: 1}
    assert array? == [0]
    fixed := ?[2]int{init: 3}
    assert fixed? == [3, 3]!
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_flag_enum_argument_evaluated_once():
    source = """
@[flag]
enum Access {
    read
    write
}

struct Counter {
mut:
    calls int
}

fn (mut c Counter) next() Access {
    c.calls++
    return Access.read
}

fn main() {
    mut c := Counter{}
    assert Access.zero().is_empty()
    assert Access.read.all(c.next())
    assert c.calls == 1
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_dump():
    source = r"""fn tick(mut seen []int) int {
    seen << 1
    return seen.len
}

fn main() {
    mut seen := []int{}
    assert dump(tick(mut seen)) == 1
    assert seen.len == 1
    assert dump(
        (seen[0] + 2)
    ) == 3
    dump('a\nb')
    dump({'x': [2, 3]})
    dump(?map[string]int{})
}
"""
    expected = (
        "[probe.v:8] tick(mut seen): 1\n"
        "[probe.v:10] (seen[0] + 2): 3\n"
        "[probe.v:13] 'a\\nb': a\nb\n"
        "[probe.v:14] {'x': [2, 3]}: {'x': [2, 3]}\n"
        "[probe.v:15] ?map[string]int{}: Option(none)\n"
    )
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "probe.v"
        path.write_text(source)
        binary = path.with_suffix("")
        run(CFABRIC, "-o", binary, path)
        for args in ((CFABRIC, path), (binary,)):
            result = run(*args)
            assert result.stdout == "" and result.stderr == expected, result


def test_manifest_constants():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "v.mod").write_text("Module { name: 'probe' version: '1.2.3' }\n")
        loader = root / "metadata"
        loader.mkdir()
        (loader / "metadata.v").write_text("""
module metadata

pub struct Manifest {
pub:
    version string
    license string
}

pub fn decode(contents string) !Manifest {
    if contents != @VMOD_FILE { return error('invalid manifest') }
    return Manifest{version: '1.2.3', license: 'MIT'}
}
""")
        main = root / "main.v"
        main.write_text("""
import metadata

const project_manifest = metadata.decode(@VMOD_FILE) or {
    metadata.Manifest{version: 'unknown'}
}
const broken = metadata.decode('invalid') or { metadata.Manifest{version: err.msg()} }
const license = project_manifest.license
const info = metadata.Manifest{version: version, license: license}
const version = project_manifest.version

fn main() {
    assert broken.version == 'invalid manifest'
    assert project_manifest.version == '1.2.3'
    assert info.version == version && info.license == license
    println(info.version)
    println(info.license)
}
""")
        expected = "1.2.3\nMIT\n"
        assert run(CFABRIC, main).stdout == expected
        exe = root / "probe"
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == expected


def test_unevaluated_sizeof():
    source = r"""
@[has_globals]
module main

__global calls int

const enabled = $d('enabled', true)
const byte = f64(8)
const constant_size = sizeof(byte)

struct Row {
    item u16
}

struct Fields {
    values ?[]int
    pair [2]int
    active bool
}

fn next() u16 {
    calls++
    return 7
}

fn row() Row {
    calls++
    return Row{7}
}

fn inspect[T]() int {
    mut arrays := 0
    $for field in T.fields {
        $if field.is_array {
            arrays++
        }
    }
    return arrays
}

fn size[T]() int {
    $if sizeof(T) == sizeof(u16) && sizeof(T) < u64(0xffff_ffff_ffff_ffff) {
        return 2
    } $else {
        return 0
    }
}

fn main() {
    $if enabled {
        assert size[u16]() == 2 && size[u8]() == 0
    } $else {
        assert false
    }
    assert constant_size == 8
    assert sizeof(c'a\nb') == 4
    assert sizeof([2]u16{init: next()}) == 4
    assert sizeof(next()) == 2
    assert sizeof(row().item) == 2
    item := u16(9)
    pointer := &item
    assert sizeof(*pointer) == 2 && *pointer == 9
    empty := unsafe { &u16(nil) }
    assert sizeof(*empty) == 2
    assert calls == 0
    assert inspect[Fields]() == 2
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)


def test_wide_integer_constants():
    source = """
const duration_parse_limit = u64(1) << 63
const half = (u64(1) << 63) / u64(2)
const maximum = u64(18_446_744_073_709_551_615)
const sign = i64(-1) >> 63
const shifted_literal = -5 >>> 1
const select_state_scanning = u32(4_294_967_295)
const int_bits = int(sizeof(int)) * 8
const product = 100000 * 100000
fn multiply(x int) int { return x * 100000 }
const upper_score = max_i64
fn accept_word(value u32) u32 { return value }
const unsigned_limit = max_u64 - 1

struct TileNeighbor {
    score i64 = max_i64
    byte_limit u8 = max_u8
}

@[ignore_overflow; noinline]
fn wrap_add(left u64, right u64) u64 {
    return left + right
}

fn main() {
    assert i8(-2) < u16(1)
    assert accept_word(72 + 80 * 2) == 232
    wide := i64(0x100000004)
    mut word := u32(0)
    word = -wide
    assert word == u32(0xfffffffc)
    word = u64(0x100000006)
    assert word == 6
    assert int(-1) != u32(0xffffffff)
    assert i64(-2) < u64(0xfffffffffffffffe)
    assert duration_parse_limit > u64(9_223_372_036_854_775_807)
    assert half == u64(4_611_686_018_427_387_904)
    assert sign == -1
    mut value := duration_parse_limit
    value >>= 63
    assert value == 1
    assert maximum / u64(2) == duration_parse_limit - 1
    assert maximum % u64(2) == 1
    assert wrap_add(maximum, u64(1)) == u64(0)
    assert wrap_add(0xffff_ffff_ffff_ffff, 1) == 0
    pattern := u64(2) * 0x0101_0101_0101_0101
    assert pattern == 0x0202_0202_0202_0202
    assert (pattern & 0x8080_8080_8080_8080) == 0
    assert select_state_scanning == u32(0xffff_ffff)
    assert select_state_scanning == u32(-1)
    assert i64(select_state_scanning) == i64(4_294_967_295)
    assert TileNeighbor{}.score == i64(9_223_372_036_854_775_807)
    assert TileNeighbor{}.byte_limit == 255 && upper_score == max_i64
    assert unsigned_limit == maximum - 1 && min_i64 == -max_i64 - 1
    assert max_u32 == select_state_scanning && min_int == -max_int - 1
    assert product == 10000000000 && multiply(100000) == product
    assert sizeof(i32) == 4 && sizeof([]int) == 48
    assert max_int == max_i64 && min_int == min_i64
    assert i32(100000) * 100000 == i32(1410065408)
    assert int(u32(0xffffffff)) == 4294967295 && i32(0xffffffff) == -1
    assert -5 >>> 1 == u32(2147483645) && shifted_literal == u32(2147483645)
    assert -1 >>> 32 == u32(0) && -1 >>> 0 == u32(4294967295)
    assert (-3 - 2) >>> 1 == u64(9223372036854775805)
    assert 1 << 40 == 1099511627776 && int(-5) >>> 1 == u64(9223372036854775805)
    mut words := [2147483648, product, -product, 4]
    assert '${words[0]} ${words[1]}' == '2147483648 10000000000'
    words.drop(2)
    assert words.element_size == 8 && words.offset == 16 && words[0] == -product
    assert [i32(1), 2].element_size == 4
    assert int_bits == 64 && sizeof(u64) == u32(8) && sizeof(voidptr) == u32(8)
    println(duration_parse_limit)
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "9223372036854775808\n"
    failed = run(CFABRIC, "--lang=v", "-e",
                 "const overflow = u64(1) << 64\nfn main() {}\n", check=False)
    assert failed.returncode and "shift count out of range in constant expression" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e",
                 "fn main() { value := 9223372036854775808; println(value) }", check=False)
    assert failed.returncode and "integer literal does not fit int" in failed.stderr, failed


def test_upstream_runner():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        suite = root / "vlib/v/tests"
        suite.mkdir(parents=True)
        (suite / "a_test.v").write_text("""// vtest build: !tinyc && !msvc // native
// vtest vflags: -enable-globals -gc none -w -nocache -d first -d second=42
@[deprecated]
fn old_value() int { return 42 }
fn test_defines() {
    assert old_value() == 42
    $if first ? {
        assert $d('second', 0) == 42
    } $else {
        assert false
    }
}
""")
        (suite / "b_test.v").write_text("// vtest vflags: -w\n// vtest vflags: -autofree\n")
        (suite / "c_test.v").write_text("// vtest build: !unknown_feature?\n")
        (suite / "d_test.v").write_text("fn test_failure() { assert false }\n")
        (suite / "e_test.v").write_text("fn test_clean() { $if first ? { assert false } }\n")
        (suite / "f_test.v").write_text("""// vtest vflags: -W
@[deprecated]
fn old_value() int { return 42 }
fn test_warning() { assert old_value() == 42 }
""")
        report = root / "report.jsonl"
        runner = ROOT / "tests/frontends/v/run_upstream.py"
        command = [sys.executable, runner, "--compiler", CFABRIC, "--vroot", root,
                   "--jobs", "2", "--report", report]
        result = run(*command, check=False)
        assert result.returncode == 1, result
        assert "Passed 50.00% of 4 executed files and 33.33% of 6 discovered files" in result.stdout, result
        rows = [json.loads(line) for line in report.read_text().splitlines()]
        assert [row["path"] for row in rows] == [f"{letter}_test.v" for letter in "abcdef"]
        assert [row["status"] for row in rows] == ["pass", "skip", "skip", "fail", "pass", "fail"], rows
        assert rows[0]["flags"] == ["-Dfirst", "-Dsecond=42"]
        assert rows[0]["env"] == {"CF_V_CACHE": "0", "CF_V_WARNINGS": "off"}
        assert not rows[0]["stderr"] and "is deprecated" in rows[5]["stderr"], rows
        assert "-autofree" in rows[1]["reason"] and "unknown_feature?" in rows[2]["reason"]
        assert run(*command, "--jobs", "0", check=False).returncode == 2


def test_vroot():
    with tempfile.TemporaryDirectory() as tmp:
        scratch = Path(tmp).resolve()
        main = scratch / "app/main.v"
        files = {
            "app/v.mod": "",
            "app/main.v": (
                "import os\nimport math { clip, sqrtf }\n"
                "fn main() { assert sqrtf(25) == 5 && sqrtf(25) == math.sqrtf(25); "
                "assert clip(5, 1, 4) == 4 && math.clip(0, 1, 4) == 1; "
                "assert builtin_selection() == 42; $if v3_backend ? { assert false } "
                "assert os.answer().test_import() == 84; println(os.answer()) }\n"
            ),
            "vcheckout/vlib/os/os.v": (
                "module os\nimport strings.parts\npub fn answer() int { return parts.number() }\n"
                "pub fn unit() int { return 1 }\n"
                "fn init() { print('os ') }\n"
            ),
            "vcheckout/vlib/strings/parts/platform_nix.c.v": (
                "@[has_globals]\nmodule parts\nimport os\nfn C.abs(x int) int\n"
                "fn init() { print('parts ') }\n"
                "@[inline; direct_array_access]\npub fn number() int { return C.abs(-41) + os.unit() }\n"
            ),
            "vcheckout/vlib/strings/parts/platform_default.v": "module parts\npub fn number() int { return 41 }\n",
            "vcheckout/vlib/strings/parts/skip_windows.c.v": "module parts\nfn broken() { missing() }\n",
            "vcheckout/vlib/strings/parts/skip_test.c.v": "module parts\nfn broken() { missing() }\n",
            "vcheckout/vlib/math/math.v": (
                "module math\n"
                "pub fn sqrtf(value f32) f32 { return value / 5 }\n"
                "pub fn clip[T](value T, low T, high T) T {\n"
                "    return if value < low { low } else if value > high { high } else { value }\n"
                "}\n"
            ),
            "vcheckout/vlib/math/bits/bits.v": "module bits\npub fn product() int { return 42 }\n",
            "vcheckout/vlib/math/bits/bits.arm64.v": "module bits\npub fn product() int { return 1 }\n",
            "vcheckout/vlib/math/bits/bits.amd64.v": "module bits\npub fn product() int { return 1 }\n",
            "vcheckout/vlib/builtin/selection_d_v3_backend.v": (
                "module builtin\npub fn builtin_selection() int { $if v3_backend ? { return 42 } return 0 }\n"
            ),
            "vcheckout/vlib/builtin/selection_notd_v3_backend.v": (
                "module builtin\npub fn builtin_selection() int { return -1 }\n"
            ),
            "vcheckout/vlib/builtin/int.v": (
                "module builtin\npub fn unrelated() { unknown() }\n"
                "pub fn int_min(a int, b int) int { return a - b }\n"
                "pub fn int_max(a int, b int) int { return a + b }\n"
            ),
            "vcheckout/vlib/builtin/extra.v": (
                "module builtin\n$if !skip_builtin_details ? {\n    import strings.parts as details\n}\n"
                "fn twice(value int) int { return value * 2 }\n"
                "pub fn (value int) test_scale(extra int) int { return twice(value) + extra }\n"
                "pub fn (value int) test_import() int { return value + details.number() }\n"
                "pub fn eprintln(value string) { assert value == 'failure' }\n"
                "pub fn eprint(value string) { assert value == '[1, 2]' }\n"
                "pub fn short_buffer() []u8 { mut data := [u8(65), 66]; data.len = 1; return data }\n"
                "pub fn (values []u8) test_value() int { return int(values[0]) }\n"
                "pub fn (values []int) test_value() int { return values[0] + 1 }\n"
                "pub fn reject_allocation() { _memory_panic('malloc', -1) }\n"
                "pub fn wide_string_buffer(size u64) string {\n"
                "    unsafe {\n        mut buffer := malloc_string_buffer(size)\n"
                "        buffer[0] = 65\n        buffer[1] = 0\n        return tos(buffer, 1)\n    }\n}\n"
                "pub fn (value int) counter() CounterIterator { return CounterIterator{value: value} }\n"
            ),
            "vcheckout/vlib/builtin/iterator.v": (
                "module builtin\nstruct Unsupported { value MissingType }\n"
                "pub struct CounterIterator {\nmut:\nvalue int\n}\n"
                "pub fn (mut counter CounterIterator) next() int { counter.value++; return counter.value }\n"
            ),
            "vcheckout/vlib/builtin/cfns.c.v": (
                "module builtin\nfn C.getcwd(buf &char, size uint) &char\n"
                "@[markused; noalloc; nosuspend]\nfn C.free(voidptr)\n"
            ),
        }
        for name, source in files.items():
            path = scratch / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
        empty_path = scratch / "empty"
        empty_path.mkdir()
        env = {**os.environ, "PATH": str(empty_path)}
        env.pop("VROOT", None)
        env.pop("VLIBROOT", None)
        failed = run(CFABRIC, main, env=env, check=False)
        assert failed.returncode and "put v on PATH" in failed.stderr, failed

        log = scratch / "v_calls"
        v = scratch / "bin" / "v"
        v.parent.mkdir()
        v.write_text(
            "#!/bin/sh\n"
            'test "$#" = 2 && test "$1" = env && test "$2" = VROOT || exit 1\n'
            'printf "%s\\n" "$*" >> "$CFABRIC_TEST_VROOT_LOG"\n'
            'printf "%s\\n" "$CFABRIC_TEST_DISCOVERED_VROOT"\n'
        )
        v.chmod(0o755)
        env.update(
            PATH=str(v.parent) + os.pathsep + os.environ.get("PATH", os.defpath),
            CFABRIC_TEST_VROOT_LOG=str(log),
            CFABRIC_TEST_DISCOVERED_VROOT=str(scratch / "vcheckout"),
        )
        # A symlink to a checkout needs no subprocess. This stand-in cannot
        # answer 'env VROOT', so the import only works via direct discovery.
        checkout = scratch / "vcheckout"
        shutil.copy2(CFABRIC, checkout / "v")
        (checkout / "vlib/builtin/builtin.v").write_text("module builtin\n")
        bin_dir = scratch / "linked bin"
        bin_dir.mkdir()
        (bin_dir / "v").symlink_to(checkout / "v")
        linked_env = {**env, "PATH": str(bin_dir) + os.pathsep + env["PATH"]}
        assert run(CFABRIC, main, env=linked_env).stdout == "parts os 42\n"
        # The first executable wins even when a later checkout is detectable.
        env["PATH"] = str(v.parent) + os.pathsep + linked_env["PATH"]
        assert run(CFABRIC, main, env=env).stdout == "parts os 42\n"
        assert log.read_text() == "env VROOT\n"

        env["VROOT"] = str(scratch / "missing")
        failed = run(CFABRIC, main, env=env, check=False)
        assert failed.returncode and f"'{scratch / 'missing' / 'vlib'}'" in failed.stderr, failed
        assert log.read_text() == "env VROOT\n"

        env["VLIBROOT"] = str(scratch / "vcheckout" / "vlib")
        assert run(CFABRIC, main, env=env).stdout == "parts os 42\n"
        del env["VLIBROOT"]

        env["VROOT"] = str(scratch / "vcheckout")
        exe = scratch / "probe"
        run(CFABRIC, "-o", exe, main, env=env)
        assert run(exe).stdout == "parts os 42\n"
        bits_main = main.with_name("bits_main.v")
        bits_main.write_text("import math.bits\nfn main() { println(bits.product()) }\n")
        assert run(CFABRIC, bits_main, env=env).stdout == "42\n"

        del env["VROOT"]
        local = main.parent / "os"
        local.mkdir()
        (local / "os.v").write_text("module os\npub fn answer() int { return 7 }\n")
        local_main = main.with_name("local_main.v")
        local_main.write_text("import os\nfn main() { println(os.answer()) }\n")
        assert run(CFABRIC, local_main, env=env).stdout == "7\n"
        assert log.read_text() == "env VROOT\n"

        archive = scratch / "vroot_literal.v"
        archive.write_text(
            "const archive = @VEXEROOT + '/vlib/time/tzdata/zoneinfo.zip'\n"
            f"fn main() {{ assert archive == '{scratch / 'vcheckout/vlib/time/tzdata/zoneinfo.zip'}' }}\n"
        )
        run(CFABRIC, archive, env=env)
        assert log.read_text() == "env VROOT\nenv VROOT\n"

        builtin_calls = scratch / "builtin_calls.v"
        builtin_calls.write_text("""
const total = int_max(12, 30)

fn main() {
    eprintln(error('failure'))
    eprint([1, 2])
    assert short_buffer() == [u8(65)]
    assert short_buffer().test_value() == 65 && [3].test_value() == 4
    assert wide_string_buffer(u64(2)) == 'A'
    minimum := int_min
    assert minimum(50, 8) == 42
    assert int_max(20, 22) == 42 && total == 42
    assert total.test_scale(5) == 89
    mut counter := total.counter()
    assert counter.next() == 43 && counter.next() == 44
    directory := C.getcwd(0, 4096)
    assert directory != 0
    C.free(directory)
}
""")
        for compile_env in (env, {**env, "CF_NO_OPT": "1"}):
            run(CFABRIC, builtin_calls, env=compile_env)
        run(CFABRIC, "-o", exe, builtin_calls, env=env)
        run(exe)
        builtin_calls.write_text("fn main() { wide_string_buffer(u64(0x100000002)) }\n")
        failed = run(CFABRIC, builtin_calls, env=env, check=False)
        assert failed.returncode == 1 and failed.stderr == "V panic: V string buffer is too large\n", failed
        builtin_calls.write_text("fn main() { reject_allocation() }\n")
        failed = run(CFABRIC, builtin_calls, env=env, check=False)
        assert failed.returncode == 1 and failed.stderr == "malloc(-1)\nV panic: memory allocation failure\n", failed

        # A late lookup indexes earlier declarations. Keep overloads, private
        # helpers, attributes and source precedence when revisiting them.
        builtin = checkout / "vlib/builtin"
        (builtin / "probe.v").write_text("module builtin\npub fn test_late() int { return -1 }\n")
        (builtin / "probe.c.v").write_text("""
module builtin
fn test_private() int { return 7 }
@[inline]
pub fn (v int) probe_number() int { return v + test_private() }
pub fn (v u8) probe_number() int { return int(v) * 2 }
pub const probe_answer = 42
pub fn test_late() int { return 35 }
""")
        builtin_calls.write_text("""
fn main() {
    value := test_late()
    assert value.probe_number() == probe_answer
    assert u8(21).probe_number() == probe_answer
}
""")
        run(CFABRIC, builtin_calls, env=env)
        builtin_calls.write_text("fn main() { test_late(); test_private() }\n")
        failed = run(CFABRIC, builtin_calls, env=env, check=False)
        assert failed.returncode and "test_private" in failed.stderr, failed


def test_floats():
    failed = run(CFABRIC, "--lang=v", "-e", "fn main() { println(+true) }", check=False)
    assert failed.returncode and "unary + requires a numeric operand" in failed.stderr, failed
    source = """
module main
import math as m

const powers_of_10 = [u64(1e0), u64(1e1), u64(1e17), u64(1e19)]!
const wide_words = [u64(1), 0x45f306dc9c882a53, 0xf84eafa3ea69bb81]!
const rounded = int(-4.875)
const untyped_sum = 1.2 + 0.1
const typed_double = f64(1.3)

@[noinline]
fn to_unsigned(value f64) u64 {
    return u64(value)
}

fn affine(gain f32, steps int, bias f64) f64 {
    mut result := bias
    result += gain * steps
    defer { result = 0.0 }
    return result
}

fn square_root(value f32) f32 {
    if value >= 0 {
        defer(fn) { assert value >= 0 }
    }
    return m.sqrtf(value)
}

fn main() {
    two := 2
    assert +two == 2 && +(two - 1) == 1
    assert +f32(-1.5) == -1.5 && +powers_of_10[1] == 10
    assert powers_of_10[0] == u64(1) && powers_of_10[1] == u64(10)
    assert wide_words[1] == u64(0x45f306dc9c882a53) && wide_words[2] == u64(0xf84eafa3ea69bb81)
    assert powers_of_10[2] == u64(100_000_000_000_000_000)
    assert powers_of_10[3] == u64(10_000_000_000_000_000_000)
    assert rounded == -4 && to_unsigned(1e19) == powers_of_10[3]
    assert affine(1.5, 3, 0.25) == 4.75
    assert square_root(25) == 5
    assert m.is_finite(m.max(f32(-1.25), m.abs(f32(-0.5))))
    assert m.min(f32(0.25), f32(0.5)) == 0.25
    assert f64(f32(1.5)) == 1.5 && int(4.875) == 4
    assert .5 == 5e-1
    narrow := f32(1.3)
    assert narrow == untyped_sum && narrow == 1.2 + 0.1 && -narrow == -(0.6 + 0.7)
    assert typeof(narrow + untyped_sum).name == 'f32'
    assert typeof(narrow + typed_double).name == 'f64'
    assert narrow != typed_double && narrow != f64(1.3)
    nan := m.sqrt(-1.0)
    assert nan != nan && !(nan < 2) && !(nan == nan)
    assert !m.is_finite(nan)
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "floats.v"
        path.write_text(source)
        exe = Path(tmp) / "floats"
        run(CFABRIC, "-o", exe, path)
        run(exe)
    failed = run(CFABRIC, "--lang=v", "-e",
                 "const overflow = u64(1e20)\nfn main() {}", check=False)
    assert failed.returncode and "constant cast overflows" in failed.stderr, failed


def test_records():
    run(CFABRIC, "--lang=v", "-e", """
struct Count {
mut:
    value int
}
fn bump(mut c Count) { c.value++ }
const counts = {0: &Count{value: 1}}
struct Reader {
mut:
    done bool
}
fn (mut r Reader) next() ?&Count {
    if r.done { return none }
    r.done = true
    return counts[0]
}
fn main() {
    mut values := [&Count{value: 2}]
    for mut c in values { bump(mut *c) }
    assert values[0].value == 3
    assert voidptr(42).hex_full() == '000000000000002a'
    reader := Reader{}
    for mut c in reader { assert c.value == 1 }
}
""")

    run(CFABRIC, "--lang=v", "-e", """
fn number() int {
    struct Entry { value int }
    entries := [Entry{42}]
    return entries[0].value
}
fn main() {
    struct Entry { text string }
    entry := Entry{'ok'}
    assert number() == 42
    assert entry.text == 'ok'
}
""")
    failed = run(CFABRIC, "--lang=v", "-e", """
fn main() {
    if true {
        struct Private { x int }
        _ = Private{1}
    }
    _ = Private{2}
}
""", check=False)
    assert failed.returncode and "Private" in failed.stderr, failed

    run(CFABRIC, "--lang=v", "-e", """
struct Cell {
mut:
    n int
}
type Middle = Cell
type Outer = Middle
type Handle = &Cell
fn (x Cell) score() int { return 1 }
fn (x Middle) score() int { return 2 }
fn (x Handle) plus(v int) int { return x.n + v }
fn (x Handle) cell() &Cell { return x }
type Buffer = []u8
fn (b Buffer) first_byte() u8 { return b[0] }
fn main() {
    x := Outer{}
    assert x.score() == 2
    p := &x
    pp := &p
    assert pp.score() == 2
    h := Handle(&Cell{})
    h.cell().n = 40
    assert h.plus(if true { 2 } else { 0 }) == 42
    bytes := Buffer([u8(1), 2])
    assert bytes[1..].first_byte() == 2
}
""")
    defaults = """
struct Node {
    next &Node = nil
    data voidptr = nil
}
fn main() {
    node := Node{}
    assert node.next == unsafe { nil }
    assert node.data == unsafe { nil }
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "node.c.v"
        path.write_text(defaults)
        run(CFABRIC, path)
    failed = run(CFABRIC, "--lang=v", "-e", defaults, check=False)
    assert failed.returncode and "nil requires unsafe" in failed.stderr, failed
    run(CFABRIC, "--lang=v", "-e", defaults.replace("&Node = nil", "&Node = unsafe { nil }"))

    source = """
module main

struct Point {
    x f32
    y f32
}

@[params]
struct Settings {
    count int = 8
    ratio f32 = -0.5
    enabled bool = true
    label string = 'default'
}

@[heap]
struct Letter {
    mark rune = `★`
}

struct Counter {
mut:
    value int
}

fn (mut c Counter) increment() {
    c.value++
}

fn set_counter(mut c Counter, value int) {
    c.value = value
}

fn configured(base int, settings Settings) int {
    return base + settings.count
}

fn (a Point) + (b Point) Point {
    return Point{a.x + b.x, a.y + b.y}
}

fn (a Point) * (b Point) Point {
    return Point{a.x * b.x, a.y * b.y}
}

fn (a Point) / (b Point) Point {
    return Point{a.x / b.x, a.y / b.y}
}

fn (a Point) % (b Point) Point {
    return Point{f32(int(a.x) % int(b.x)), f32(int(a.y) % int(b.y))}
}

fn (a Point) length_squared() f32 {
    return a.x * a.x + a.y * a.y
}

fn moved(a Point, dx f32) Point {
    mut result := Point{x: a.x + dx, y: a.y}
    defer { result = Point{} }
    return result
}

fn main() {
    mut counter := Counter{}
    counter.increment()
    assert counter.value == 1
    before := counter
    set_counter(mut counter, 42)
    assert counter.value == 42 && before.value == 1
    assert int(Letter{}.mark) == 9733
    assert configured(3) == 11
    assert configured(3, count: 4, enabled: false) == 7
    assert configured(3, Settings{count: 9}) == 12
    defaults := Settings{}
    override := Settings{ count: 2, label: 'custom' }
    assert defaults.count == 8 && defaults.ratio == -0.5
    assert defaults.enabled && defaults.label == 'default'
    assert override.count == 2 && override.enabled && override.label == 'custom'
    original := Point{3.0, 4.0}
    assert moved(original, 1).x == 4
    assert original.length_squared() == 25
    assert (original + Point{4.0, 3.0} * original).x == 15
    assert (original / Point{1.0, 2.0}).y == 2
    assert (original % Point{2.0, 3.0}).x == 1
    shifted := if original.x > 0 { original + Point{x: 2} } else { Point{} }
    assert shifted.x == 5 && shifted.y == 4
    mut a := original
    mut b := shifted
    a, b = b, a
    assert a.x == 5 && b.x == 3 && original.x == 3
    for i in 0 .. 3 {
        a = moved(a, i + 1)
    }
    assert a.x == 11 && b.x == 3
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "main.v"
        gate = root / "gate"
        gate.mkdir()
        (gate / "gate.v").write_text("""
module gate

@[noinit; params]
pub struct Handle {
pub:
    fd int = 7
}

pub fn open() Handle { return Handle{fd: 42} }
pub fn descriptor(handle Handle) int { return handle.fd }
""")
        main.write_text("""
import gate

fn main() {
    handle := gate.open()
    assert gate.descriptor(handle) == 42
    assert gate.descriptor() == 7
    assert gate.descriptor(fd: 9) == 9
}
""")
        run(CFABRIC, main)
        for imports, literal in (("import gate", "gate.Handle{}"),
                                 ("import gate { Handle }", "Handle{fd: 9}")):
            main.write_text(f"{imports}\nfn main() {{ handle := {literal}\nprintln(handle.fd) }}\n")
            failed = run(CFABRIC, main, check=False)
            assert failed.returncode and "@[noinit] struct 'Handle'" in failed.stderr, failed

    failed = run(CFABRIC, "--lang=v", "-e",
                 "struct Loop { child Loop }\nfn main() {}", check=False)
    assert failed.returncode and "recursive layout for 'Loop'" in failed.stderr, failed
    borrowed = "struct Inner { values []int }\nstruct Outer { inner Inner }\n"
    run(CFABRIC, "--lang=v", "-e", borrowed + """
fn make_outer() Outer { return Outer{inner: Inner{values: [42]}} }
fn main() { assert make_outer().inner.values[0] == 42 }
""")


def test_wide_integer_fields():
    run(CFABRIC, "--lang=v", "-e", """
fn wide_from_call() u128 { return u128(1) << 100 }
const runtime_half = wide_from_call() * 0.5
const max_wide = ~u128(0)
const quarter_wide = u128(1) << 126
const divided_wide = (i128(-1) << 127) / i128(-2)
const product_wide = quarter_wide * 0.5
struct Wide {
    tag u8
mut:
    first i128
    second u128
}
fn swap_wide(a &u128, b &u128) {
    unsafe {
        tmp := *a
        *a = *b
        *b = tmp
    }
}
fn main() {
    assert sizeof(Wide) == 48
    assert __offsetof(Wide, first) == 16
    assert __offsetof(Wide, second) == 32
    mut item := Wide{first: i128(-3)}
    assert item.second == u128(0)
    item.second = u128(42)
    saved := item
    item.first = i128(0)
    assert saved.first == i128(-3) && saved.second == u128(42)
    assert saved != item
    assert u128(-1) != u128(u64(0xffffffffffffffff))
    low := u128(0xffffffffffffffff)
    high := u128(1) << 64
    assert typeof(high + u64(1)).name == "u128" && typeof(1 + high).name == "u128"
    assert typeof(u64(1) << high).name == "u64" && typeof(i128(-1) >>> 1).name == "u128"
    mut x := low
    mut y := high
    swap_wide(&x, &y)
    assert x == high && y == low
    assert u128(0x1_0000_0000_0000_0000) == high
    assert u128(340282366920938463463374607431768211455) == ~u128(0)
    assert i128((-(18446744073709551615))) == -i128(low)
    assert i128(-170141183460469231731687303715884105728) == i128(1) << 127
    assert max_wide / quarter_wide == u128(3) && divided_wide == i128(quarter_wide)
    assert typeof(runtime_half).name == 'f64' && runtime_half == f64(u128(1) << 99)
    assert product_wide == f64(u128(1) << 125)
    mut steps := 0
    for i in low .. low + 3 {
        assert i == low + steps
        steps++
    }
    assert steps == 3
    mut total := i128(0)
    for i in i128(-3) .. i128(2) { total += i }
    assert total == i128(-5)
    assert low + 1 == high && high - 1 == low
    assert low * low == u128(1) - (high << 1)
    assert low < high && i128(-1) < i128(0) && i128(-1) >> 127 == i128(-1)
    assert i128(-1) >>> 127 == u128(1) && ~u128(0) == u128(-1)
    dividend := (u128(1) << 100) + 12345
    assert dividend / high == u128(1) << 36 && dividend % high == u128(12345)
    assert i128(-100) / i128(7) == i128(-14) && i128(-100) % i128(7) == i128(-2)
    assert i128(100) / i128(-7) == i128(-14) && i128(100) % i128(-7) == i128(2)
    assert (i128(1) << 127) / i128(-1) == i128(1) << 127
    assert i128(f64(-3.75)) == i128(-3) && u128(f64(high)) == high
    assert f64(i128(-2)) == -2.0 && u128(7) * 0.5 == 3.5 && 0.5 * i128(-7) == -3.5
    base := u128(1) << 100
    assert f32(base + (u128(1) << 76)) == f32(base)
    assert f32(base + (u128(1) << 76) + 1) == f32(base + (u128(1) << 77))
    assert high.str() == '18446744073709551616'
    minimum := i128(1) << 127
    assert '${minimum}' == '-170141183460469231731687303715884105728'
    assert '${high:X}' == '10000000000000000' && '${low:x}' == 'ffffffffffffffff'
    assert u128(5).bin() == '101' && u128(255).str_base(8) == '377'
    assert i128(-1).hex() == 'ffffffffffffffffffffffffffffffff'
    assert u128(15).hex_full() == '0000000000000000000000000000000f'
    text := (~u128(0)).str()
    assert text == '340282366920938463463374607431768211455'
    unsafe { assert text.str[text.len] == 0 }
    assert u64(high + u128(5)) == u64(5)
    mut values := [low, high]
    values[0] += 1
    assert values[0] == values[1]
    mut keys := map[u128]string{}
    keys[u128(1)] = 'low'
    keys[high + 1] = 'high'
    assert keys.len == 2 && keys[u128(1)] == 'low' && keys[high + 1] == 'high'
}
""")
    for kind, literal in (("i128", 1 << 127), ("i128", -(1 << 127) - 1), ("u128", 1 << 128)):
        failed = run(CFABRIC, "--lang=v", "-e",
                     f"fn main() {{ println({kind}({literal})) }}", check=False)
        assert failed.returncode and f"integer literal does not fit {kind}" in failed.stderr, failed


def test_string_layout():
    run(CFABRIC, "--lang=v", "-e", """
interface Named {
mut:
    name string
}
struct Person {
    title string
mut:
    name string
    age int
}
fn rename(mut person Named) { person.name = 'Anna' }
fn main() {
    assert sizeof(string) == 24 && sizeof('text') == 24
    assert sizeof([3]string) == 72 && sizeof(c'hello') == 6
    assert __offsetof(Person, name) == 24 && __offsetof(Person, age) == 48
    mut p := Person{title: 'Dr', name: 'Alexander', age: 20}
    rename(mut p)
    assert p.name == 'Anna' && p.name.len == 4 && p.age == 20
    mut names := [p.title, p.name]
    names << 'Chris'
    assert names.element_size == 24 && names[2] == 'Chris'
    names.drop(1)
    assert names.offset == 24 && names[0] == 'Anna'
}
""")


def test_explicit_layout():
    source = """
@[aligned: 16; size: 32]
struct Frame {
    kind u8 = 3 @[offset: 0]
mut:
    code u32 @[offset: 12]
    flag bool
}
@[packed; size: 7]
struct Wire {
    tag u8
    word u32 @[offset: 3]
}
struct Native {
    index int
    flag bool @[offset: 9]
}
struct Gap {
    tag u8 @[offset: 3]
    scale f64
}
@[size: 12]
struct Sized {
    value i32
}
fn main() {
    assert sizeof(Frame) == 32
    assert __offsetof(Frame, code) == 12 && __offsetof(Frame, flag) == 16
    mut frames := [2]Frame{}
    frames[0].code = 9
    frames[1] = Frame{7, 42, true}
    assert frames[0].kind == 3 && frames[0].code == 9
    assert frames[1].flag && frames[1].code == 42
    assert unsafe { uint(&frames[1].code) - uint(&frames[0]) } == 44
    mut names := []string{}
    $for field in Frame.fields {
        names << field.name
    }
    assert names == ['kind', 'code', 'flag']
    assert sizeof(Wire) == 7 && __offsetof(Wire, word) == 3
    assert Wire{1, 0x1234}.word == 0x1234
    assert sizeof(Native) == 16 && __offsetof(Native, flag) == 9
    assert sizeof(Gap) == 16 && __offsetof(Gap, scale) == 8
    assert sizeof(Sized) == 12
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "layout.v"
        path.write_text(source)
        run(CFABRIC, path)
        run(CFABRIC, path, env={**os.environ, "CF_NO_OPT": "1"})
        exe = Path(tmp) / "layout"
        run(CFABRIC, "-o", exe, path)
        run(exe)

    for declaration, message in (
        ("@[size: 3] struct Item { x i32 }", "at least 4"),
        ("@[aligned: 16; size: 24] struct Item { x u8 }", "multiple of 16"),
        ("@[size: 0] struct Item { x u8 }", "must be positive"),
        ("@[size: 8] struct Item {}", "non-empty"),
        ("@[size: 8] union Item { x i32 }", "non-generic V struct"),
        ("struct Item[T] { x T @[offset: 0] }", "non-generic V struct"),
        ("struct C.Item { x i32 @[offset: 0] }", "requires a V struct"),
        ("struct Item { x string; y u8 @[offset: 16] }", "primitive fields"),
        ("struct Item { x u32; y u8 @[offset: 3] }", "overlaps"),
        ("struct Item { x u32 @[offset: 1] }", "multiple of 4"),
        ("struct Item { x u8 @[offset: 2147483647] }", "layout is too large"),
        ("struct Item { x u8 @[offset] }", "non-negative decimal"),
        ("struct Item { x u8 @[offset: 0x10] }", "non-negative decimal"),
        ("struct Item { x u8 @[offset: '1'] }", "non-negative decimal"),
        ("@[size: 2147483648] struct Item { x u8 }", "non-negative decimal"),
        ("@[size: 8; size: 8] struct Item { x u8 }", "duplicate size"),
        ("struct Item { x u8 @[offset: 0; offset: 1] }", "duplicate offset"),
        ("struct Item { x u8 @[size: 8] }", "size applies to structs"),
        ("@[offset: 8] struct Item { x u8 }", "offset applies to struct fields"),
        ("@[_pack: '1'] struct Item { x u8 @[offset: 0] }", "cannot be combined"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", declaration + "\nfn main() {}", check=False)
        assert failed.returncode == 1 and message in failed.stderr, (declaration, failed)


def test_aligned_records():
    source = """
module main

@[aligned: 512]
struct Slot {
    value u64
}

@[aligned: 64]
struct Box[T] {
    value T
}

const slots = 2
struct Table {
    tag u8
    items [slots]Slot
}

__global shared_slots [slots]Slot

fn make_slot() &Slot {
    slot := Slot{value: 42}
    return &slot
}

fn address(slot &Slot) u64 {
    return u64(voidptr(slot))
}

fn main() {
    assert sizeof(Slot) == 512
    assert sizeof(Box[int]) == 64
    assert __offsetof(Table, items) == 512
    assert sizeof(Table) == 1536
    local := Slot{value: 7}
    assert address(&local) % 512 == 0
    heap := make_slot()
    assert heap.value == 42 && address(heap) % 512 == 0
    table := Table{}
    assert address(&table.items[0]) % 512 == 0
    assert address(&table.items[1]) - address(&table.items[0]) == 512
    assert unsafe { u64(voidptr(&shared_slots[0])) } % 512 == 0
    mut items := []Slot{len: 1, cap: 1}
    items << Slot{value: 9}
    assert items[1].value == 9
    unsafe {
        assert address(&items[0]) % 512 == 0
        assert address(&items[1]) - address(&items[0]) == 512
    }
    // A trailing byte array must not misalign earlier stack locals.
    values := [u64(42), 43]!
    tail := [u8(1), 2, 3]!
    assert unsafe { u64(voidptr(&values[0])) } % 8 == 0
    assert values[0] == 42 && tail[0] == 1
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "aligned.v"
        path.write_text(source)
        run(CFABRIC, path)
        run(CFABRIC, path, env={**os.environ, "CF_NO_OPT": "1"})
        exe = Path(tmp) / "aligned"
        run(CFABRIC, "-o", exe, path)
        run(exe)
    for alignment in (0, 3, 8192):
        source = f"@[aligned: {alignment}]\nstruct Slot {{ value u64 }}\nfn main() {{}}"
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and "alignment must be a power of two" in failed.stderr, failed


def test_mutable_slice_iteration():
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    draft := 'outer'
    if draft.len > 0 {
        for i, draft in [4, 5] { assert draft == i + 4 }
    }
    assert draft == 'outer'
}
""")
    duplicate = run(CFABRIC, "--lang=v", "-e",
                    "fn main() { x := 1 for _, x in [2] { println(x) } }", check=False)
    assert duplicate.returncode and "redefinition of 'x'" in duplicate.stderr
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    fixed := [1, 2, 3]!
    mut seen := []int{}
    for mut item in (fixed[1..])[..1] {
        item = 8
        seen << item
    }
    assert seen == [8] && fixed[1] == 2
    mut values := [1, 2, 3]!
    snapshot := values[..][..]
    for mut item in values[1..] { item += 10 }
    assert values[1] == 12 && snapshot == [1, 2, 3]
}
""")
    for declarations, iterable in (
        ("values := [1, 2, 3]", "(values[1..])[..1]"),
        ("values := [1, 2, 3]!", "values[1..]"),
        ("rows := [[1, 2], [3, 4]]", "rows[0][1..]"),
        ("rows := [[1, 2], [3, 4]]!", "rows[..][0][1..]"),
        ("rows := {'key': [1, 2]}", "rows['key'][1..]"),
    ):
        source = f"fn main() {{ {declarations}\nfor mut item in {iterable} {{ item = 8 }} }}"
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and "mutable iteration requires a mutable array or map" in failed.stderr, failed


def test_interface_fields():
    for required, expected in (("Readable", "does not implement 'Readable'"),
                               ("int", "implements requires an interface type")):
        source = f"""struct Empty implements {required} {{}}
interface Readable {{ read() int }}
fn main() {{}}
"""
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and expected in failed.stderr, failed
    cases = (
        ("interface Has { id int }", "struct Item { id string }", "_ = Has(Item{})", "does not implement field"),
        ("interface Has { mut: id int }", "struct Item { id int }", "_ = Has(Item{})", "does not implement field"),
        ("interface Has { id int }", "struct Item { mut: id int }",
         "mut item := Has(Item{})\nitem.id = 1", "field 'id' is immutable"),
    )
    for interface, record, body, diagnostic in cases:
        source = f"{interface}\n{record}\nfn main() {{ {body} }}"
        result = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert result.returncode and diagnostic in result.stderr, result


def test_float_alias_interface_methods():
    run(CFABRIC, "--lang=v", "-e", """
type Length = f64
type Factor = f32
interface Measurement {
    scale(n f64) f64
    parts(n int) (f64, int)
}
fn (x Length) scale(n f64) f64 { return f64(x) * n }
fn (x Length) parts(n int) (f64, int) { return f64(x), n }
fn (x Factor) scale(n f64) f64 { return f64(x) * n }
fn (x Factor) parts(n int) (f64, int) { return f64(x), n }
fn check_value(value Measurement, want f64) {
    assert value.scale(2.0) == want * 2.0
    amount, units := value.parts(7)
    assert amount == want
    assert units == 7
}
fn main() {
    check_value(Length(2.25), 2.25)
    check_value(Factor(-1.5), -1.5)
}
""")


def test_unsafe_interface_methods():
    source = """
interface Reader {
    read() int
}

interface UnsafeReader {
    @[unsafe]
    read() int
}

interface EmbeddedReader {
    UnsafeReader
}

struct Device {}
struct UnsafeDevice {}

fn (device &Device) read() int {
    return 7
}

@[unsafe]
fn (device &UnsafeDevice) read() int {
    return 8
}

fn consume(value Reader) int {
    return value.read()
}

fn main() {
    device := &Device{}
    unsafe_device := &UnsafeDevice{}
    declared := UnsafeReader(device)
    inherited := EmbeddedReader(device)
    projected := UnsafeReader(inherited)
    unsafe_reader := UnsafeReader(unsafe_device)
    BODY
}
"""
    body = """
    assert unsafe { declared.read() } == 7
    assert unsafe { inherited.read() } == 7
    assert unsafe { projected.read() } == 7
    assert unsafe { unsafe_reader.read() } == 8
    assert consume(device) == 7
"""
    run(CFABRIC, "--lang=v", "-e", source.replace("BODY", body))
    for name in ("declared", "inherited", "projected", "unsafe_reader"):
        failed = run(CFABRIC, "--lang=v", "-e", source.replace("BODY", f"println({name}.read())"), check=False)
        assert failed.returncode and "requires unsafe" in failed.stderr, failed
    for body in ("_ = Reader(unsafe_device)", "_ = unsafe { Reader(unsafe_device) }",
                 "_ = Reader(declared)", "_ = consume(unsafe_device)", "_ = consume(inherited)"):
        failed = run(CFABRIC, "--lang=v", "-e", source.replace("BODY", body), check=False)
        assert failed.returncode and "does not implement Reader.read" in failed.stderr, failed


def test_recursive_generics_and_prototypes():
    run(CFABRIC, "--lang=v", "-e", """
fn unnamed(string)
fn declared()
fn count(n int) int
type Count = int
struct Tree[T] {
    item T
    children []Tree[T]
}
fn main() {
    leaf := Tree[int]{item: 42}
    root := Tree[int]{children: [leaf]}
    assert root.children[0].item == 42
}
""")
    failed = run(CFABRIC, "--lang=v", "-e", """
struct Loop[T] { next Loop[T] }
fn main() { _ := Loop[int]{} }
""", check=False)
    assert failed.returncode and "recursive layout" in failed.stderr, failed


def test_shared_map_select_condition():
    run(CFABRIC, "--lang=v", "-e", """
fn lookup[T](shared m map[string]T, key string) T { return m[key] }
fn main() {
    shared counts := {'start': 42}
    ch := chan int{cap: 1}
    task := spawn fn (shared m map[string]int, out chan int) {
        if select { out <- lookup(shared m, 'start') {} } {
            m.delete('start')
        }
    }(shared counts, ch)
    task.wait()
    assert <-ch == 42
    ch.close()
    if select { _ := <-ch { panic('closed receive') } } {
        panic('all channels closed')
    }
    lock counts {
        counts['a'] = 1
        counts['a']++
        assert 'a' in counts && counts['a'] == 2
        counts.delete('a')
        assert counts.len == 0
    }
}
""")


def test_global_array_addresses():
    run(CFABRIC, "--lang=v", "-e", """
fn twice(x int) int { return 2 * x }
__global inner = &(unsafe {
    start := twice(3)
    [2]int{init: start + index}
})
__global values = &[1, 2]!
__global filled = &[2]int{init: index + 3}
__global choice = 1
__global selected = match choice {
    0 { &[2]int{} }
    else { &[2]int{init: 5} }
}
fn main() {
    assert values[1] == 2
    assert filled[1] == 4
    assert selected[1] == 5
    assert inner[1] == 7
}
""")


def test_symbolic_enum_imports():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        helper = root / "helper"
        helper.mkdir()
        (root / "values.h").write_text("enum { CF_LOW = 3, CF_HIGH = 8 };\n")
        (helper / "helper.v").write_text("""
module helper
const bias = 2
pub enum Bound {
    low = C.CF_LOW
    high = C.CF_HIGH
}
pub comptime fn total(n int) int {
    mut sum := bias
    for i in 1 .. n + 1 { sum += i }
    return sum
}
""")
        source = root / "values_test.c.v"
        source.write_text("""
import helper { total }
#include "@DIR/values.h"
const bias = 99
enum Marker as u8 {
    small = C.CF_LOW + 254
    folded = if C.CF_HIGH > 0 { helper.total(3) } else { 0 }
    shifted = i8(-1) >>> int(C.CF_HIGH)
    selected = total(2)
}
fn test_values() {
    assert helper.bias == 2
    assert int(helper.Bound.high) == 8
    assert int(Marker.small) == 1
    assert int(Marker.folded) == 8
    assert int(Marker.shifted) == 0
    assert int(Marker.selected) == 5
}
""")
        run(CFABRIC, source)
        main = root / "main.v"
        main.write_text('import helper\n#include "@DIR/values.h"\nfn main() { println(helper.bias) }\n')
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "constant 'bias' is private" in failed.stderr, failed


def test_translated_array_initializers():
    run(CFABRIC, "--lang=v", "-e", r"""
@[translated]
module main
type Label = [4]i8
struct Header {
    label Label
    bytes &[2]u8
}
fn main() {
    h := Header{c'a\0b', c'é'}
    assert h.label[0] == 97
    assert h.label[1] == 0 && h.label[2] == 98 && h.label[3] == 0
    assert h.bytes[0] == 195 && h.bytes[1] == 169
}
""")


def test_interface_map_and_generic_result():
    run(CFABRIC, "--lang=v", "-e", """
interface Named { name() string }
interface Tagged {
    Named
    tag() int
}
struct Entry { text string }
fn (e Entry) name() string { return e.text }
fn (e Entry) tag() int { return 7 }
fn make() (int, map[string]Tagged) {
    return 7, {'key': Tagged(Entry{'value'})}
}
fn forward() (int, map[string]Named) { return make() }
fn apply[T](produce fn () T, consume fn (T) int) int {
    v := produce()
    return consume(v)
}
fn main() {
    n, m := forward()
    assert n == 7
    assert m['key'].name() == 'value'
    assert apply(fn () !int { return 42 }, fn (v !int) int { return v or { 0 } }) == 42
    assert apply(fn () !int { return error('failed') }, fn (v !int) int { return v or { 3 } }) == 3
}
""")


def test_named_sum_variants():
    run(CFABRIC, "--lang=v", "-e", """
type Event = Start(int) | Stop(int) | Idle
type Outcome[T] = Found(T) | Missing
fn number(e Event) int {
    return match e {
        Event.Start(n) { n }
        Event.Stop(n) { -n }
        Event.Idle { 0 }
    }
}
fn fallback[T](value Outcome[T], other T) T {
    return match value {
        Outcome.Found(item) { item }
        Outcome.Missing { other }
    }
}
fn main() {
    assert Event.Start(7) != Event.Stop(7)
    assert Event.Start(7) !is Event.Stop
    assert number(Event.Stop(7)) == -7
    assert number(Event.Idle) == 0
    assert Event.Start(7).type_name() == 'Event.Start'
    assert Event.Stop(7).str() == 'Event.Stop(7)'
    assert Event.Idle.str() == 'Event.Idle'
    assert fallback(Outcome[int].Found(42), 0) == 42
    assert fallback(Outcome[string].Missing, 'empty') == 'empty'
    mut names := []string{}
    $for v in Event.variants {
        names << typeof(v.typ).name
    }
    assert names == ['Event.Start', 'Event.Stop', 'Event.Idle']
}
""")
    for source, diagnostic in (
        ("type Bad = Item(int) | Item(string)\nfn main() {}", "duplicate named variant"),
        ("type Value = Item(int) | Empty\nfn main() { _ = Value.Item('bad') }", "expected int"),
        ("type Value = Item(int) | Empty\nfn main() { match Value.Empty { Value.Empty(x) {} else {} } }",
         "expected a single variant with a payload"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed


def test_sum_types():
    run(CFABRIC, "--lang=v", "-e", """
struct Reading {
    count int
}
struct Updated {
    padding int
    count int
}
type Event = Reading | Updated
fn replace(mut events []Event) bool {
    events[0] = Updated{99, 12}
    return false
}
fn current(event Event) &Reading {
    saved := voidptr(&event)
    if event is Reading {
        assert saved == voidptr(&event)
        return &event
    }
    panic('expected Reading')
}
fn main() {
    mut events := [Event(Reading{4})]
    original := current(events[0])
    if events[0] !is Reading || replace(mut events) || events[0].count != 12 {
        assert false
    }
    assert original.count == 4
}
""")
    run(CFABRIC, "--lang=v", "-e", """
type Tree = int | []Tree
fn main() {
    items := [Tree(1), Tree(2)]
    mut nodes := []Tree{}
    nodes << items
    assert nodes.len == 1 && (nodes[0] as []Tree).len == 2
    nodes << ...items
    assert nodes.len == 3 && (nodes[2] as int) == 2
    mut forest := map[string]map[string][]Tree{}
    forest['a']['b'] << [Tree(3), Tree(4)]
    assert forest['a']['b'].len == 1
}
""")
    run(CFABRIC, "--lang=v", "-e", """
struct Wide {
    pad string
mut:
    value int
}
struct Small {
mut:
    value int
}
type Mixed = Small | Wide | bool
type Recursive = int | &Recursive
type Data = []int | int
fn extend(data Data) Data {
    if data is []int {
        mut values := &data
        values << 9
        return Data(values)
    }
    return data
}
fn is_small(item Mixed) bool {
    return match item {
        Small, Wide { item is Small }
        bool { false }
    }
}
fn bump(mut item Mixed) int {
    match mut item {
        Small, Wide { item.value += 1 }
        bool { return 0 }
    }
    return match item {
        Small, Wide { item.value }
        bool { 0 }
    }
}
fn main() {
    updated := extend(Data([3]))
    assert (updated as []int) == [3, 9]
    original := Recursive(7)
    ref := Recursive(&original)
    assert ref is &Recursive
    assert *(ref as &Recursive) == original
    mut first := Mixed(Small{1})
    mut second := Mixed(Wide{'pad', 3})
    assert is_small(first) && !is_small(second)
    assert bump(mut first) == 2
    assert bump(mut second) == 4
    assert (second as Wide).pad == 'pad'
}
""")
    cases = (
        ("type Choice[T] = T | string\nfn main() { _ := Choice[int](false) }",
         "'bool' is not a variant of 'Choice[int]'"),
        ("fn main() { value := Answer(false) }", "'bool' is not a variant of 'Answer'"),
        ("const value = Answer(false)\nfn main() {}", "'bool' is not a variant of 'Answer'"),
        ("fn main() { value := Answer(1); match value { int {} } }", "match must cover every variant"),
        ("fn main() { value := Answer(1); match value { int {} int {} else {} } }", "duplicate match case"),
        (
            "struct Small { value int }\nstruct Wide { value string }\n"
            "type Mixed = Small | Wide\nfn main() { item := Mixed(Small{1}); println(item.value) }",
            "'value' is not a common field of 'Mixed'",
        ),
    )
    for source, diagnostic in cases:
        result = run(CFABRIC, "--lang=v", "-e", "type Answer = int | string\n" + source, check=False)
        assert result.returncode and diagnostic in result.stderr, result
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "sum-types"
        run(CFABRIC, "-o", binary, EXAMPLES / "sum_types_test.v")
        run(binary)


def test_interpolation():
    # The cast inside the interpolation is the only use of floating point.
    for cast in ("f32", "f64"):
        run(CFABRIC, "--lang=v", "-e", """
fn main() {
    n := 2
    assert '${CAST(n)}' == '2.0'
}
""".replace("CAST", cast))
    run(CFABRIC, "--lang=v", "-e", """
struct RefItem { n int }
type RefChoice = RefItem | int
fn ref_of[T](a &T) &T { return a }
fn main() {
    item := RefItem{3}
    choice := RefChoice(0)
    assert '${&choice}' == '&RefChoice(0)'
    assert '${ref_of(&item)}'.starts_with('&RefItem{')
    a := 65
    assert '${&a:p}'.len > 0
    null_char := &char(unsafe { nil })
    assert '${null_char}' == '0'
    zero := 0.0
    inf := 1.0 / zero
    assert '[${inf:08.2f}] [${-inf:-08.2f}]' == '[    +inf] [-inf    ]'
    mut letter := rune(0)
    letter = a
    assert letter == `A`
    b := 233
    assert '[${a:1c}][${a:4c}][${b:-4c}][${b:04c}]' == '[A][   A][é   ][   é]'
}
""")
    source = EXAMPLES / "interpolation_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "interpolation"
        run(CFABRIC, "-o", binary, source)
        run(binary)
    args = "fn main() { println('arguments: ${arguments().len}') }"
    assert run(CFABRIC, "--lang=v", "-e", args).stdout == "arguments: 1\n"

    aggregate = """
type Pair = [2]int
type Custom = []int

fn (value Custom) str() string { return 'custom' }

fn main() {
    assert '${[]int{}}' == '[]'
    assert '${[true, false]}' == '[true, false]'
    assert '${[[1.25, 2.5], [3.75]]}' == '[[1.25, 2.5], [3.75]]'
    assert [`é`, `a`].str() == '[`é`, `a`]'
    assert [['first'], ['second']].str() == "[['first'], ['second']]"
    present := ?Pair([1, 2]!)
    assert present.str() == 'Option(Pair([1, 2]))'
    assert ?int(none).str() == 'Option(none)'
    println(present)
    println(Custom([42]))
}
"""
    expected = "Option(Pair([1, 2]))\ncustom\n"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        assert run(CFABRIC, "--lang=v", "-e", aggregate, env=env).stdout == expected


def test_record_display():
    source = r"""
struct Chain {
    next &Chain = unsafe { nil }
}
@[autostr: allowrecurse]
struct LongerChain {
    next &LongerChain = unsafe { nil }
}
struct Folder {
mut:
    children []Folder
}
struct CText {
    first charptr
    second charptr
}
struct Leaf { n int }
struct Branch {
    leaf ?&Leaf
    rows [1]?Leaf
}
struct Pair {
    left &Leaf = unsafe { nil }
    right &Leaf = unsafe { nil }
}
struct Node { child Pair }
struct WithCount { count Count }
type Count = int
type Choice = Count | string
type NumberOrText = int | string
type NumberAlias = NumberOrText
type AliasLeaf = Leaf
struct WithAlias { leaf AliasLeaf }
type PairAlias = (int, string)
fn pair() (int, string) { return 7, 'text' }

fn main() {
    chain := Chain{next: &Chain{next: &Chain{}}}
    longer := LongerChain{next: &LongerChain{next: &LongerChain{}}}
    assert chain.str().contains('&<circular>')
    assert !longer.str().contains('<circular>')
    mut folder := Folder{}
    folder.children << Folder{}
    folder.children << Folder{}
    assert folder.str().contains('children: [<circular>, <circular>]')
    strings := CText{first: c'hello', second: charptr(0)}
    assert strings.str().contains('first: C"hello"')
    assert strings.str().contains('second: C""')
    mut n, text := pair()
    n++
    text += '!'
    assert n == 8 && text == 'text!'
    leaf := Leaf{n: 2}
    value := Pair{right: &leaf}
    println(Node{child: value})
    println(WithCount{count: Count(6)})
    println(Choice(Count(7)))
    println(Choice('hi'))
    direct := unsafe { &NumberAlias(NumberOrText(int(0))) }
    if direct is int { println(direct) }
    mut items := [unsafe { &NumberAlias(NumberOrText(int(5))) }]
    for mut item in items {
        if mut item is int { println(item) }
    }
    println('${AliasLeaf(leaf)}')
    println(WithAlias{AliasLeaf(leaf)})
    println(PairAlias(pair()).str())
    ptr := unsafe { &Leaf(nil) }
    optional := ?&Leaf(ptr)
    assert optional != none
    println(optional)
    println(?&Leaf(none))
    println(?&Leaf(&leaf))
    println(Branch{rows: [?Leaf(leaf)]!})
}
"""
    expected = """Node{
    child: Pair{
        left: &nil
        right: &Leaf{
            n: 2
        }
    }
}
WithCount{
    count: Count(6)
}
Choice(Count(7))
Choice('hi')
0
NumberAlias(NumberOrText(5))
AliasLeaf(Leaf{
    n: 2
})
WithAlias{
    leaf: AliasLeaf(Leaf{
    n: 2
})
}
PairAlias((7, 'text'))
&nil
&Option(&nil)
&Option(Leaf{
    n: 2
})
Branch{
    leaf: &Option(none)
    rows: [Option(Leaf{
    n: 2
})]
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        assert run(CFABRIC, "--lang=v", "-e", source, env=env).stdout == expected


def test_process_library_compatibility():
    run(CFABRIC, "--lang=v", "-e", """
enum PipeKind as u8 {
    input
    output
}

struct Process {
    fds [2]int
}

const outside_method = @METHOD

fn (process Process) read(kind PipeKind) string {
    return '${@METHOD} fd ${process.fds[kind]}'
}

fn Process.label() string {
    return @METHOD
}

fn main() {
    assert outside_method == ''
    assert @METHOD == 'main'
    assert Process.label() == 'Process.label'
    process := Process{fds: [3, 5]!}
    assert process.read(.output) == 'Process.read fd 5'
}
""")
    if os.name == "posix":
        run(CFABRIC, "--lang=v", "-e", """
fn main() {
    assert u64(C.FIONREAD) != 0
    entries := unsafe { &&char(voidptr(C.environ)) }
    assert entries != unsafe { nil }
    mut found := false
    for i := 0; ; i++ {
        entry := unsafe { entries[i] }
        if entry == 0 { break }
        if unsafe { cstring_to_vstring(entry) } == 'CFABRIC_TEST_ENVIRON=probe' {
            found = true
            break
        }
    }
    assert found
}
""", env={**os.environ, "CFABRIC_TEST_ENVIRON": "probe"})


def test_exit_callbacks():
    failed = run(CFABRIC, "--lang=v", "-e",
                 "fn main() { panic(error_with_code('callback failed', 42)) }", check=False)
    assert failed.returncode == 1 and failed.stderr == "V panic: callback failed; code: 42\n", failed
    source = EXAMPLES / "exit_callbacks.v"
    expected = "main second second first"
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "exit-callbacks"
        run(CFABRIC, "-o", exe, source)
        for args in ((CFABRIC, source), (exe,)):
            assert run(*args).stdout == expected
            explicit = run(*args, "exit", check=False)
            assert explicit.returncode == 7 and explicit.stdout == expected, explicit


def test_array_sort():
    source = EXAMPLES / "array_sort_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "array-sort"
        run(CFABRIC, "-o", exe, source)
        run(exe)
    for declaration, expr, diagnostic in (
        ("values := [1]", "", "requires a mutable array"),
        ("mut values := [1]", "a == b", "requires a '<' or '>' comparison"),
        ("mut values := [1]", "a < a", "must compare 'a' and 'b'"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", f"fn main() {{ {declaration}\nvalues.sort({expr}) }}", check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed
    for expr, diagnostic in (
        ("sorted(|x, y| 1)", "expected bool"),
        ("sorted_with_compare(|x, y| true)", "expected int"),
        ("sorted(|x, x| x < 0)", "duplicate comparator parameter"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", f"fn main() {{ values := [2, 1]\n_ = values.{expr} }}", check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed


def test_string_search():
    source = EXAMPLES / "string_search_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "string-search"
        run(CFABRIC, "-o", exe, source)
        run(exe)
        builtin = Path(tmp) / "builtin"
        builtin.mkdir()
        builtin_source = builtin / "string.v"
        builtin_source.write_text(
            """module builtin
import unrelated
pub const sample_space = internal_space
const internal_space = 36 + adjustment
const adjustment = 6
enum ByteClass as u8 {
    space
    unknown
}
fn classify_byte(value u8, class ByteClass) bool {
    return class == .space && value == internal_space
}
pub fn (value u8) is_space() bool { return classify_byte(value, .space) }
pub fn (value string) to_lower_ascii() string { return value }
pub fn (value string) to_upper_ascii() string {
    unsafe {
        mut out := malloc_string_buffer(value.len + 1)
        for i in 0 .. value.len {
            out[i] = value.str[i]
        }
        out[value.len - 1] = 90
        out[value.len] = 0
        return tos(out, value.len)
    }
}
pub fn (value string) repeat(count int) string {
    mut result := ''
    for _ in 0 .. count {
        result += value
    }
    return result
}
pub fn (value string) first_bytes() []u8 {
    return [value[0], value[1]]
}
pub fn unrelated_function() { unsupported_statement() }
pub fn builtin_magnitude(x i32) i32 { return C.abs(x) }
"""
        )
        (builtin / "math.c.v").write_text("module builtin\nfn C.abs(x i32) i32\n")
        (builtin / "cfns.c.v").write_text("""
module builtin
$if false {
    fn C.strlen() int
} $else $if true {
    $if true {
        fn C.strlen(&char) u64
        fn C.write(i32, voidptr, uint) C.ptrdiff_t
    }
}
$if unknown_flag {
    fn C.unused() int
}
""")
        env = {**os.environ, "VLIBROOT": tmp}
        program = """
const probe = sample_space
fn main() {
    assert probe == 42
    assert builtin_magnitude(-17) == 17
    assert u8(probe).is_space() && !u8(32).is_space() && u8(49).is_digit()
    assert C.strlen(c'clock') == u64(5)
    $if !windows {
        assert C.write(-1, c'x', u64(1)) == i64(-1)
    }
}
"""
        run(CFABRIC, "--lang=v", "-e", program, env=env)
        failed = run(CFABRIC, "--lang=v", "-e", program.replace("probe == 42", "probe == internal_space"),
                     env=env, check=False)
        assert failed.returncode and "unknown variable 'internal_space'" in failed.stderr, failed
        failed = run(CFABRIC, "--lang=v", "-o", builtin_source, "-e", program, env=env, check=False)
        assert failed.returncode and "is an input file" in failed.stderr, failed
        cases = Path(tmp) / "vlib_case.v"
        cases.write_text("""
fn main() {
    mut raw := [u8(97), 0, 98, 0]!
    text := unsafe { tos(&raw[0], 3) }
    lower := text.to_lower_ascii()
    upper := text.to_upper_ascii()
    assert lower.len == 3 && lower[2] == 98
    assert upper.len == 3 && upper[0] == 97 && upper[1] == 0 && upper[2] == 90
    assert unsafe { upper.str[3] } == 0
    repeated := text.repeat(2)
    assert repeated.len == 6 && repeated[1] == 0 && repeated[4] == 0 && repeated[5] == 98
    assert unsafe { repeated.str[6] } == 0
    assert text.repeat(0).len == 0
    bytes := text.first_bytes()
    assert bytes.len == 2 && bytes[0] == 97 && bytes[1] == 0
}
""")
        for case_env in (env, {**env, "CF_NO_OPT": "1"}):
            run(CFABRIC, cases, env=case_env)
        run(CFABRIC, "-o", exe, cases, env=env)
        run(exe)
        failed = run(CFABRIC, "--lang=v", "-e", "fn main() { _ = 'ab'.repeat(1073741824) }",
                     env=env, check=False)
        assert failed.returncode and "V string is too long" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "fn main() { text := 'a'\nprintln(text[..2]) }", check=False)
    assert failed.returncode and "slice out of range" in failed.stderr, failed
    cases = (
        ("_ = c'hello'.vstring_with_len(3)", "vstring_with_len requires unsafe"),
        ("_ = unsafe { c'hello'.vstring_with_len(-1) }", "negative V string length"),
        ("_ = unsafe { malloc_noscan(1).vstring_with_len(2) }", "V string length exceeds buffer size"),
        ("bytes := [u8(65)]!\n_ = unsafe { (&bytes[0]).vstring() }", "V string has no terminator within its buffer"),
        ("text := 'hello'\ntext.free()", "string.free requires unsafe"),
        ("_ = unsafe { tos(nil, 0) }", "nil V string buffer"),
        ("mut bytes := [u8(65)]!\n_ = unsafe { tos(&bytes[0], 2) }", "V string length exceeds buffer size"),
        ("_ = unsafe { memdup_noscan(nil, 1) }", "nil memory copy source"),
        ("_ = unsafe { memdup(nil, 1) }", "nil memory copy source"),
        ("_ = memdup(voidptr(0), 0)", "memdup requires unsafe"),
        ("bytes := [u8(65)]\n_ = unsafe { memdup_noscan(bytes.data, 2) }", "memory copy length exceeds buffer size"),
        ("bytes := [u8(65)]\n_ = vmemset(bytes.data, 0, 1)", "vmemset requires unsafe"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemset(bytes.data, 0, 2) }", "memory fill length exceeds buffer size"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemset(bytes.data, 0, -1) }", "negative byte count"),
        ("_ = vmemcmp(c'a', c'b', 1)", "vmemcmp requires unsafe"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemcmp(bytes.data, c'AB', 2) }", "memory compare length exceeds buffer size"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemcmp(c'AB', bytes.data, 2) }", "memory compare length exceeds buffer size"),
        ("_ = unsafe { vmemcmp(c'a', c'b', -1) }", "negative byte count"),
    )
    for action, diagnostic in cases:
        failed = run(CFABRIC, "--lang=v", "-e", f"fn main() {{ {action} }}", check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed
    for action, diagnostic in (
        ("_ = __addr(pointer)", "__addr requires an unsafe block"),
        ("pointer += 1", "byte pointer arithmetic requires unsafe"),
        ("unsafe { pointer += 1.5 }", "byte pointer offset must be an integer"),
        ("unsafe { pointer *= 2 }", "byte pointer arithmetic requires addition or subtraction"),
    ):
        failed = run(
            CFABRIC, "--lang=v", "-e",
            f"fn main() {{ bytes := [u8(65)]\nmut pointer := unsafe {{ &u8(bytes.data) }}\n{action} }}",
            check=False,
        )
        assert failed.returncode and diagnostic in failed.stderr, failed
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut stack := [5]u8{}
    borrowed := unsafe { utf32_to_str_no_malloc(65, mut &stack[0]) }
    unsafe { borrowed.free() }
    assert borrowed == 'A' && stack[0] == 65
    literal := 'literal'
    unsafe { literal.free() }
    assert literal == 'literal'
    mut raw := unsafe { malloc_noscan(2) }
    adopted := unsafe {
        raw[0] = 66
        raw[1] = 0
        raw.vstring_with_len(1)
    }
    assert adopted == 'B'
    unsafe { adopted.free() }
    assert adopted.len == 0
    mut exact := [u8(67), 68]!
    copied := unsafe { tos(&exact[0], 2) }
    exact[0] = 69
    assert copied == 'CD' && copied.len == 2
    assert unsafe { copied.str[2] } == 0
}
""")


def test_array_fields():
    run(CFABRIC, "--lang=v", "-e", """
@[heap]
struct Large {
    data [1048576]int
    marker int = 42
}
fn make_large() &Large {
    item := Large{}
    return &item
}
fn main() {
    a := make_large()
    b := Large{marker: 7}
    assert a.data[1048575] == 0 && b.data[0] == 0
    assert a.marker == 42 && b.marker == 7
}
""")
    run(CFABRIC, "--lang=v", "-e", """
type NumbersRef = &[]int
struct NumberList {
mut:
    values NumbersRef
}
fn add_number(mut list NumberList) { list.values << 31 }
fn slice_prefix(n int) ![]int {
    a := [1, 2]!
    return a[..n]!
}
fn main() {
    mut shared_numbers := []int{}
    mut list := NumberList{values: &shared_numbers}
    add_number(mut list)
    assert shared_numbers == [31]
    mut source := [1, 2, 3]!
    middle := source[1..3]!
    source[1] = 9
    assert middle == [2, 3]
    snapshot := source[1..]
    source[1..][0] += 1
    (source[..2])[0] = 4
    assert source == [4, 10, 3]!
    assert snapshot == [9, 3]
    matrix := [[1, 2], [3, 4]]
    mut rows := matrix[1..]
    rows[0][0] = 7
    assert matrix[1][0] == 3
    assert (slice_prefix(4) or { [-1] }) == [-1]
    assert (source[1..3] or { panic(err) }) == [10, 3]
    assert (source[2..1] or { [-1] }) == [-1]
    assert ('abc'[..4] or { 'missing' }) == 'missing'
    mut numbers := [1, 2]
    for i in 0 .. 3 {
        numbers[i] or { break }
        assert i < 2
    }
    first := &numbers[0] or { panic(err) }
    other := &numbers[3] or { first }
    assert *other == 1
    addresses := numbers.map(&it)
    numbers[0] = 9
    assert *addresses[0] == 9 && *addresses[1] == 2
    entries := [['a']]
    selected := 0
    text := if selected >= 0 {
        entry := entries[selected]
        [if selected == 0 { entry[0] } else { '' }, entry[0]].join(' | ')
    } else { '' }
    assert text == 'a | a'
    nested := if selected == 0 {
        if true { text } else { '' }.all_after(' | ')
    } else { '' }
    assert nested == 'a'
    assert [0, -3, 2, 1]!.count(it % 2) == 2
    assert [0.0, -0.5, 2.0].count(it) == 2
    count := if true { if false { 2 } else { 3 } + 4 } else { 0 }
    assert count == 7
}
""")
    source = EXAMPLES / "array_fields_test.v"
    fixed = EXAMPLES / "fixed_arrays_test.v"
    buffers = EXAMPLES / "mutable_arrays_test.v"
    initializers = EXAMPLES / "array_initializer_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
        run(CFABRIC, fixed, env=env)
        run(CFABRIC, EXAMPLES / "callbacks_test.v", env=env)
        run(CFABRIC, buffers, env=env)
        run(CFABRIC, initializers, env=env)
        run(CFABRIC, "--lang=v", "-e", """
interface Named {
    name() string
}
struct Item {
mut:
    n int
}
fn (i Item) name() string { return 'item${i.n}' }
type Choice = Item | string
fn optional_choice() ?Choice { return Choice(Item{12}) }
fn update_choice(mut choice Choice) &Item {
    if choice is Item {
        choice.n = 11
        return &choice
    }
    panic("missing item")
}
fn maybe(items ?[]Item) ?[]Named { return items }
fn change(mut needle Item, items []Named) []Named {
    needle.n = 9
    return items
}
struct Mapper {
    callback fn (int) int
}
fn twice(n int) int { return n * 2 }
fn (mut i Item) identity() &Item { return unsafe { i } }
fn base(mut a []i64) &[]i64 { return &a }
fn grow(mut a []i64) i64 {
    for i in 0 .. 64 { a << i64(i) }
    return 42
}
fn main() {
    mut selected := Choice(Item{3})
    current := update_choice(mut selected)
    assert (optional_choice() as Item).n == 12
    assert current.n == 11 && (selected as Item).n == 11
    projected := &(selected as Item)
    if mut selected is Item { selected.n = 13 }
    assert projected.n == 13
    mut a := []i64{cap: 1}
    mut receiver := Item{1}
    alias := receiver.identity()
    receiver.n = 5
    assert alias.n == 5
    a << 1
    (*base(mut a))[0] = grow(mut a)
    assert a.len == 65 && a[0] == 42
    (*base(mut a)) << 43
    assert a.last() == 43
    items := [Item{1}, Item{2}]
    rows := [][]Named([items, []Item{}])
    assert rows[0].map(it.name()) == ['item1', 'item2']
    assert rows[1].len == 0
    named := maybe(items) or { panic('missing items') }
    assert maybe(none) == none
    mut needle := Item{1}
    assert needle in change(mut needle, named)
    _ = change(mut &receiver, named)
    assert alias.n == 9
    assert needle !in named
    mut choices := []Choice(items)
    choices << 'extra'
    assert items.len == 2 && choices.len == 3
    callbacks := [Mapper{callback: twice}].map(it.callback)
    assert callbacks[0](21) == 42
    words := ['one', 'two']
    word := 'two'
    ref := &word
    assert ref in words
    mut item := Item{4}
    unsafe {
        ptr := &(&item.n)[0]
        *ptr += 3
    }
    assert item.n == 7
}
""", env=env)
        run(CFABRIC, "--lang=v", "-e", """
fn row(n int) [2]int { return [n, n + 1] }
fn pair() (int, ?[2]int) { return 7, row(1) }
fn converted() (int, ?[]int) { return pair() }
fn set_first(mut values []int) { values[0] = 9 }
fn main() {
    mut fixed := row(3)
    mut dynamic := []int{}
    dynamic = fixed
    set_first(mut fixed)
    assert fixed == [9, 4]!
    mut captured := [4, 5]!
    change := fn [mut captured] () { captured[1] = 8 }
    change()
    mut inserted := [6]
    inserted.insert(1, captured)
    inserted.prepend(fixed)
    assert inserted == [9, 4, 6, 4, 8]
    assert dynamic == [3, 4]
    dynamic << 5
    assert [2]int(dynamic) == [3, 4]!
    assert [3, 4].to_fixed_size() == [3, 4]!
    assert (dynamic.get(1) or { -1 }) == 4
    assert (dynamic.get(-1) or { -1 }) == -1
    n, values := converted()
    assert n == 7
    assert (values or { []int{} }) == [1, 2]
}
""", env=env)
        run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut entries := {'row': [1, 2]!}
    mut retained := voidptr(0)
    for _, mut row in &entries {
        retained = voidptr(row)
    }
    unsafe { (&int(retained))[1] = 9 }
    assert entries['row'][1] == 9
    entries['row'] = [3, 4]!
    unsafe { assert (&int(retained))[0] == 3 }
    mut values := [5, 6]
    groups := [&values]
    mut refs := []&int{}
    for group in &groups {
        for item in group { refs << item }
    }
    unsafe { *refs[0] = 7 }
    assert values[0] == 7
}
""", env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "array-fields"
        run(CFABRIC, "-o", exe, source)
        run(exe)
        run(CFABRIC, "-o", exe, fixed)
        run(exe)
        run(CFABRIC, "-o", exe, EXAMPLES / "callbacks_test.v")
        run(exe)
        run(CFABRIC, "-o", exe, buffers)
        run(exe)
        run(CFABRIC, "-o", exe, initializers)
        run(exe)

    failed = run(CFABRIC, "--lang=v", "-e", """
fn escape() &int {
    numbers := [4, 8]
    reference := &numbers[0]
    return reference
}
fn main() { escape() }
""", check=False)
    assert failed.returncode and "a local array element reference can only be dereferenced" in failed.stderr, failed

    run(
        CFABRIC, "--lang=v", "-e",
        "struct Table { rows [][]string }\nfn create() Table { return Table{rows: [['x']]} }\n"
        "fn main() { assert create().rows[0][0] == 'x' }",
    )
    failed = run(
        CFABRIC, "--lang=v", "-e", "type First = Second\ntype Second = []First\nfn main() {}",
        check=False,
    )
    assert failed.returncode and "circular type alias" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", """
struct Table { rows []int }
fn append_row(mut table Table) { table.rows << 1 }
fn main() {}
""", check=False)
    assert failed.returncode and "field 'rows' is immutable" in failed.stderr, failed
    run(
        CFABRIC, "--lang=v", "-e",
        "fn replace(mut values []int) { values = [1] }\n"
        "fn main() { mut values := [0, 0]\nreplace(mut values)\nassert values == [1] }",
    )
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut first := []int{}
    first << 1
    before := first
    mut second := first
    second << 2
    first << 3
    assert before.len == 1 && before[0] == 1
    assert second.len == 2 && second[1] == 2
    assert first.len == 2 && first[1] == 3
}
""")
    run(CFABRIC, "--lang=v", "-e", """
@[has_globals; translated]
module main
type RowLabel = string
fn row_label(text string) &RowLabel { return &RowLabel(text) }
struct TranslatedRow {
    Data [2]u8
}

__global empty_row &TranslatedRow = 0

fn main() {
    row := TranslatedRow{Data: [u8(4), 5]!}
    assert row.Data[1] == 5
    label := row_label('abc')
    assert *label == 'abc' && label.len == 3
    assert bool(0.5) && bool(f32(-0.5)) && !bool(-0.0)
    b := u8(200)
    assert b + b > 300
    assert isnil(empty_row)
    p := &u8(c'abc')
    assert p[1] == 98
}
""")
    run(CFABRIC, "--lang=v", "-e", """
struct Seed {
    rng u64 = 0x9e3779b97f4a7c15
    max u64 = 18446744073709551615
}

fn main() {
    seed := Seed{}
    assert seed.rng == u64(0x9e3779b97f4a7c15)
    assert seed.max == u64(0xffffffffffffffff)
}
""")
    run(CFABRIC, "--lang=v", "-e", """
struct LambdaCounter {
mut:
    value int
}

struct LambdaHooks {
    add fn (int, int) int
    increment fn (mut LambdaCounter)
}

fn apply_pair(f fn (int, int) int, n int) int {
    return f(n, 3)
}

fn main() {
    x := 'outside'
    data := [1, 2, 3]
    assert data.map(|x| [3, 4].map(|y| x + y)).str() == '[[4, 5], [5, 6], [6, 7]]'
    assert data.filter(|x| [2, 4].any(|y| x == y)) == [2]
    assert data.count(|x| x > 1) == 2
    assert '123'.bytes().all(|x| x.is_digit())
    assert [4, 5]!.map(|x| x + 1) == [5, 6]!
    assert data.map(|x| apply_pair(|x, y| x + y, x)) == [4, 5, 6]
    assert x == 'outside'
    assert apply_pair(|| 7, 9) == 7
    assert apply_pair(|n| if n > 0 { n } else { 0 }, 5) == 5
    hooks := LambdaHooks{
        add: |a, b| a + b
        increment: |mut c| unsafe { c.value++ }
    }
    mut counter := LambdaCounter{}
    hooks.increment(mut counter)
    assert hooks.add(counter.value, 5) == 6
}
""")
    run(CFABRIC, "--lang=v", "-e", r"""
fn main() {
    assert typeof(_likely_(false)).name == 'bool'
    assert typeof(_unlikely_(true)).name == 'bool'
    fixed := [u16(4), 5]!
    assert typeof(fixed.first()).name == 'u16'
    assert typeof(fixed.last()).name == 'u16'
    mut words := ['hello']
    assert typeof(words.pop()).name == 'string'
    assert typeof(words.pop_left()).name == 'string'
    assert words.len == 1
}
""")
    for source, diagnostic in (
        ("fn main() { values := [1]\nvalues << 2 }", "cannot append to immutable"),
        ("fn main() { mut values := [1]!\nvalues << 2 }", "cannot append to a fixed array"),
        ("fn main() { mut values := [1]\nvalues << [2, 3]! }", "expected int, got [2]int"),
        ("fn main() { mut values := [u8(1)]\nvalues << [2, 3] }", "expected u8, got []int"),
        ("fn main() { values := [1]\nvalues.clear() }", "clear requires a mutable dynamic array"),
        ("fn main() { values := [1]\n_ = values.pop() }", "pop requires a mutable dynamic array"),
        ("fn main() { mut values := []int{}\n_ = values.pop() }", "array.pop: array is empty"),
        ("fn main() { mut values := []int{}\nvalues.delete_last() }", "array.delete_last: array is empty"),
        ("fn main() { values := []int{}\n_ = values.first() }", "array.first: array is empty"),
        ("fn main() { values := []int{}\n_ = values.last() }", "array.last: array is empty"),
        ("fn main() { values := [1]\nvalues.trim(0) }", "trim requires a mutable dynamic array"),
        ("fn main() { mut values := [1]\nvalues.trim(-1) }", "array.trim: negative length"),
        (
            "fn main() { mut bytes := [u8(1), 2]\nview := unsafe { bytes[..] }\nbytes.trim(view.len - 3) }",
            "array.trim: negative length",
        ),
        ("fn main() { values := [1]\nvalues.ensure_cap(8) }", "ensure_cap requires a mutable dynamic array"),
        ("fn main() { _ = [1].filter(it + 1) }", "expected bool, got int"),
        ("fn main() { _ = [1].filter(|x| x + 1) }", "expected bool, got int"),
        ("fn apply(f fn (int) int) {}\nfn main() { apply(|x, y| x + y) }", "too many lambda parameters"),
        ("struct Seed { rng u64 = -1 }\nfn main() {}", "negative usize default"),
        (
            "fn take_number(value u8) {}\nfn main() { value := 256\ntake_number(value) }",
            "expected u8, got int",
        ),
        ("fn main() { _ = voidptr(0).vbytes(0) }", "vbytes requires unsafe"),
        ("fn main() { mut pointer := unsafe { &u8(nil) }\npointer = nil }", "nil requires unsafe"),
        ("fn main() { _ = unsafe { voidptr(nil).vbytes(-1) } }", "negative vbytes length"),
        ("fn main() { _ = unsafe { voidptr(nil).vbytes(1) } }", "nil vbytes buffer"),
        (
            "fn main() { mut bytes := [u8(1)]!\n_ = unsafe { (&bytes[0]).vbytes(2) } }",
            "vbytes length exceeds buffer size",
        ),
        (
            "fn predicate(i int) bool { return i > 0 }\n"
            "fn factory(n int) fn (int) bool { return predicate }\n"
            "fn main() { _ = [1].filter(factory(it)) }",
            "a filter callback expression cannot refer to 'it'",
        ),
        ("fn main() { mut values := [1]\nvalues.flags.set(.nogrow)\nvalues.ensure_cap(8) }", "array cannot grow"),
        ("fn main() { mut values := [1]\nvalues.flags += .noslices }", "array flags support only bitwise operations"),
        ("fn main() { mut values := [1]!\nvalues.flags |= .noslices }", "assigning array flags requires a mutable dynamic array"),
        ("fn main() { mut values := [1]\nvalues.flags.set(.nogrow)\nvalues.grow_cap(1) }", "array cannot grow"),
        ("fn main() { mut values := [1]\nvalues.grow_cap(2147483647) }", "array capacity is too large"),
        ("fn main() { mut values := [1]\nvalues.free() }", "array.free requires unsafe"),
        ("fn main() { values := [1]\nvalues.free() }", "array.free requires unsafe"),
        ("fn main() { mut values := []int{}\nvalues.flags.set(.nogrow)\nvalues << 1 }", "array cannot grow"),
        ("fn main() { values := [1]\nvalues.flags.clear(.noslices) }", "changing array flags requires a mutable array"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn change(mut values []int) { values[0] = 2 }\nfn main() { values := [1]\nchange(mut values[..]) }",
        check=False,
    )
    assert failed.returncode and "mut argument must be a mutable variable" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e", "fn main() { mut values := [1]\nvalues[1] = 2 }", check=False,
    )
    assert failed.returncode and "index out of range" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e", "fn main() { bytes := []u8{cap: -1}\nassert bytes.len == 0 }", check=False,
    )
    assert failed.returncode and "negative array length or capacity" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "fn main() { a := []int{cap: 2, init: 1} }", check=False)
    assert failed.returncode and "array init requires len" in failed.stderr, failed
    read = "fn read(bytes &[]u8) u8 { return bytes[0] }\n"
    run(CFABRIC, "--lang=v", "-e", read + "fn main() { bytes := [u8(42)]!\nassert read(&bytes) == 42 }")
    failed = run(
        CFABRIC, "--lang=v", "-e",
        read + "fn main() { ptr := unsafe { &[]u8(voidptr(0)) }\nprintln(read(ptr)) }",
        check=False,
    )
    assert failed.returncode and "nil array reference" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn main() { mut bytes := [u8(1)]\n_ = *bytes }",
        check=False,
    )
    assert failed.returncode and "dereferencing requires a typed reference" in failed.stderr, failed
    for action, diagnostic in (
        ("bytes.len = 1", "assigning an array length requires unsafe"),
        ("unsafe { bytes.len += 1 }", "array length out of capacity"),
        ("unsafe { bytes.len = -1 }", "array length out of capacity"),
        ("bytes.push_many(bytes.data, 1)", "push_many requires unsafe"),
        ("bytes.flags.set(.nogrow)\nunsafe { bytes.push_many(bytes.data, 1) }", "array cannot grow"),
    ):
        failed = run(
            CFABRIC, "--lang=v", "-e", f"fn main() {{ mut bytes := [u8(1)]\n{action} }}",
            check=False,
        )
        assert failed.returncode and diagnostic in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn main() { mut bytes := [5]u8{}\n_ = unsafe { utf32_to_str_no_malloc(65, mut &bytes[1]) } }",
        check=False,
    )
    assert failed.returncode and "UTF-8 output buffer is too small" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn read(bytes &u8) {}\nfn main() { text := 'a'\nread(&text) }",
        check=False,
    )
    assert failed.returncode and "expected &u8, got &string" in failed.stderr, failed
    for comparison in ("pointer == 1", "pointer == number"):
        failed = run(
            CFABRIC, "--lang=v", "-e",
            f"fn compare(pointer voidptr, number int) bool {{ return {comparison} }}\nfn main() {{}}",
            check=False,
        )
        assert failed.returncode and "expected voidptr, got int" in failed.stderr, failed
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut bytes := []u8{cap: 8}
    seed := [u8(1), 2]
    unsafe {
        bytes.push_many(seed.data, seed.len)
        ptr := &u8(bytes.data)
        ptr[2] = 3
        ptr[3] = 4
        bytes.push_many(ptr + 1, 3)
    }
    assert bytes == [u8(1), 2, 2, 3, 4]
}
""")
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut bytes := []u8{cap: 8}
    bytes << u8(1)
    view := unsafe { bytes[..] }
    unsafe { bytes.free() }
    assert bytes.data == 0 && bytes.len == 0 && bytes.cap == 0
    bytes << u8(2)
    assert bytes[0] == 2 && view.len == 1 && view[0] == 1
}
""")
    run(CFABRIC, "--lang=v", "-e", """
type Action = fn (int) int
fn (a Action) apply(n int) int { return a(n) }
fn twice(n int) int { return n * 2 }
struct Header { prefix int }
struct Handler {
    Header
    Action
}
interface Callable { apply(n int) int }
interface Extended { Callable }
fn invoke(c Callable) int { return c.apply(21) }
fn forward(c Extended) int { return invoke(c) }
fn main() {
    handler := Handler{Header: Header{7}, Action: twice}
    assert forward(handler) == 42
}
""")
    failed = run(
        CFABRIC, "--lang=v", "-e", """
interface IntReader { read() int }
interface TextReader { read() string }
interface Conflicting { IntReader; TextReader }
fn main() {}
""", check=False,
    )
    assert failed.returncode and "conflicting signatures for interface method 'read'" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn accept(values [2]int) {}\nfn main() { accept([1, 2, 3]!) }",
        check=False,
    )
    assert failed.returncode and "expected [2]int, got [3]int" in failed.stderr, failed
    for outside in ("256", "-1"):
        failed = run(CFABRIC, "--lang=v", "-e",
                     f"const table = [u8(0), {outside}]!\nfn main() {{}}", check=False)
        assert failed.returncode and "constant array element overflows u8" in failed.stderr, failed
    for bounds in ("-1..1", "2..1", "1..4"):
        failed = run(
            CFABRIC, "--lang=v", "-e", f"fn main() {{ println([1, 2, 3][{bounds}].len) }}", check=False
        )
        assert failed.returncode == 1 and "slice out of range" in failed.stderr, failed


def test_record_table_growth():
    # Cross several allocation blocks and exercise type IDs above one byte.
    declarations = "\n".join(f"struct Data{i} {{ value int = {i} }}" for i in range(300))
    source = declarations + """
struct Pair {
    first Data0
    last Data299
}
fn get_last(pair Pair) ?Data299 { return pair.last }
fn main() {
    pair := Pair{}
    last := get_last(pair) or { panic('missing record') }
    assert pair.first.value == 0 && last.value == 299
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_function_syntax_and_dispatch():
    run(CFABRIC, "--lang=v", "-e", """
struct Item { n int }
type Alias = Item
type Second = Alias
fn Item.from(n int) Item { return Item{n} }
fn build[T](n int) Item { return T.from(n) }
fn match() int { return 7 }
type Action = fn (n int) ?
fn invoke(action Action) ? { action(3)? }
fn add(a int
    b int) int { return a + b }
fn main() {
    assert build[Alias](7).n == 7
    assert Second.from(7).n == 7
    assert [1, 2].map(Second.from).map(it.n) == [1, 2]
    items := [1, 2].map(Alias.from)
    assert items.map(it.n) == [1, 2]
    assert match() + 1 == 8
    assert match (2) { 2 { true } else { false } }
    assert add(2
        3) == 5
    sub := fn (a int
        b int) int { return a - b }
    assert sub(10
        4) == 6
    invoke(fn (n int) ? { assert n == 3 }) or { panic('missing') }
}
""")
    invalid = run(CFABRIC, "--lang=v", "-e",
                  "fn add(a int, b int) int { return a + b }\nfn main() { assert add(2 3) == 5 }",
                  check=False)
    assert invalid.returncode and "between arguments" in invalid.stderr, invalid


def test_variadic_functions():
    source = EXAMPLES / "variadic_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "variadic"
        run(CFABRIC, "-o", exe, source)
        run(exe)

    run(CFABRIC, "--lang=v", "-e", """
fn parts(head int, rest ...int) []int {
    assert head == 3
    return rest.clone()
}
fn rows(head []int, rest ...int) {
    assert head == [1, 2]
    assert rest == [3, 5]
}
fn supplied(mut calls []int) []int {
    calls << 1
    return [3, 5, 7]
}
fn main() {
    mut calls := []int{}
    assert parts(...supplied(mut calls)) == [5, 7]
    assert calls.len == 1
    assert parts(...[3]).len == 0
    assert parts(...[3, 5, 7]!) == [5, 7]
    rows(...[[1, 2], [3, 5]])
    assert parts(3
        5
        7) == [5, 7]
}
""")
    cases = (
        ("fn first(x int, xs ...int) {}\nfn main() { first(...[]int{}) }", "too few elements in argument spread"),
        ("fn f(values ...int, last int) {}\nfn main() {}", "variadic parameter must be last"),
        ("fn f(values ...int) {}\nfn main() { f(1, ...[2]) }", "spread must supply all variadic arguments"),
    )
    for source, diagnostic in cases:
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed


def test_option_pointers():
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "option-pointers"
        run(CFABRIC, "-o", exe, EXAMPLES / "option_pointers_test.v")
        run(exe)

    declarations = """\
struct Token { letter ?rune }
struct Holder {
mut:
    items []Token
}
fn whole(field &?rune) {}
fn payload(field &rune) {}
fn absent() ?&rune { return none }
"""
    cases = (
        ("field := &token.letter\n*field = none", "assignment through a pointer requires unsafe"),
        ("whole(absent())", "expected &?rune, got ?&rune"),
        ("whole(&token.letter?)", "expected &?rune, got &rune"),
        ("field := &token.letter?\nwhole(field)", "expected &?rune, got &rune"),
        ("whole(token.letter)", "expected &?rune, got ?rune"),
        ("payload(&token.letter)", "expected &rune, got &?rune"),
        ("if _ := &(token.letter) {}", "an if guard requires an option or result"),
        ("if token.letter != none { _ = &token.letter }", "cannot take the address of a narrowed option field"),
        ("items := [token]\nif items[0].letter != none { _ = &items[0].letter }",
         "cannot take the address of a narrowed option field"),
        ("mut items := [&Token{letter: `é`}]\nif items[0].letter != none { _ = &items[0].letter }",
         "cannot take the address of a narrowed option field"),
        ("mut items := [token]\n_ = &items[0].letter", "address of mutable array elements requires unsafe"),
        ("mut items := [token]\n_ = &(items)[0].letter", "address of mutable array elements requires unsafe"),
        ("mut holder := Holder{items: [token]}\n_ = &holder.items[0].letter",
         "address of mutable array elements requires unsafe"),
        ("mut holder := Holder{items: [token]}\n_ = &(holder.items)[0].letter",
         "address of mutable array elements requires unsafe"),
        ("fixed := [token]!\n_ = &fixed[0].letter", "address of fixed array elements requires unsafe"),
        ("entries := {'key': token}\n_ = &entries['key'].letter", "address of map values requires unsafe"),
    )
    for body, diagnostic in cases:
        source = f"{declarations}\nfn main() {{\ntoken := Token{{letter: `é`}}\n{body}\n}}\n"
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed


def test_wide_calls():
    parameters = [f"p{i} int" for i in range(125)]
    arguments = [str(i) for i in range(125)]
    parameters[65] = "mut state Counter"
    arguments[65] = "mut state"
    signature = ", ".join(parameters)
    args = ", ".join(arguments)
    source = f"""
struct Counter {{
mut:
    value int
}}

@[noinline]
fn wide({signature}) ![]int {{
    state.value++
    return [p0, p7, p8, p64, state.value, p124]
}}

fn main() {{
    mut state := Counter{{}}
    direct := wide({args}) or {{ panic(err.msg()) }}
    assert direct[0] == 0 && direct[1] == 7 && direct[2] == 8
    assert direct[3] == 64 && direct[4] == 1 && direct[5] == 124
    callback := wide
    indirect := callback({args}) or {{ panic(err.msg()) }}
    assert indirect[3] == 64 && indirect[4] == 2 && indirect[5] == 124
    assert state.value == 2
}}
"""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        program = root / "wide.v"
        program.write_text(source)
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            run(CFABRIC, EXAMPLES / "wide_calls_test.v", env=env)
            run(CFABRIC, program, env=env)
        exe = root / "wide"
        run(CFABRIC, "-o", exe, program)
        run(exe)
        run(CFABRIC, "--os=linux", "--arch=x64", "-c", "-o", root / "wide-x64.o", program)

    failed = run(
        CFABRIC, "--lang=v", "-e", source.replace("mut state, 66", "state, 66"), check=False
    )
    assert failed.returncode and "mutable parameter requires a mut argument" in failed.stderr, failed
    too_many = f"fn wide({signature}, extra int) ![]int {{ return []int{{}} }}\n"
    failed = run(CFABRIC, "--lang=v", "-e", "struct Counter {}\n" + too_many + "fn main() {}", check=False)
    assert failed.returncode and "too many parameters with implicit return storage" in failed.stderr, failed


def test_unbuffered_select():
    run(CFABRIC, "--lang=v", "-e", """
type Number = int
fn as_numbers(ch chan Number) chan int { return ch }
fn send_number(out chan int) { out <- 42 }
fn main() {
    drained := chan int{cap: 2}
    drained <- 42
    drained.close()
    mut events := 0
    for select {
        value := <-drained { assert value == 42 }
    } {
        events++
        assert events <= 1
    }
    assert events == 1
    for select {
        _ := <-drained { panic('unexpected value') }
        else { panic('closed channel') }
    } {}
    aliases := chan Number{cap: 1}
    send_number(as_numbers(aliases))
    assert <-aliases == 42
    a := chan int{}
    b := chan int{}
    worker := spawn send_number(b)
    select {
        x := <-a { panic('wrong arm') }
        y := <-b { assert y == 42 }
        2000000000 { panic('timed out') }
    }
    worker.wait()
    ready := chan int{cap: 1}
    ready <- 17
    mut values := [0]
    select {
        values[99] = <-a { panic('wrong arm') }
        values[0] = <-ready {}
        else { panic('not ready') }
    }
    assert values == [17]
    a.close()
    select {
        x := <-a { assert x == 0 }
        y := <-b { panic('unexpected value') }
    }
}
""")


def test_index_operators():
    run(CFABRIC, "--lang=v", "-e", """
struct Indexed[T] {
mut:
    values []T
}
fn (b Indexed[T]) [] (i int) T { return b.values[i] }
fn (mut b Indexed[T]) []= (i int, value T) { b.values[i] = value }
fn next(mut calls []int) int {
    calls[0]++
    return 0
}
fn main() {
    mut calls := [0]
    mut b := Indexed[string]{values: ['first']}
    b[0] = 'updated'
    b[next(mut calls)] += '!'
    assert calls == [1]
    assert b[0] == 'updated!'
}
""")


def test_unsafe_field_defaults():
    run(CFABRIC, "--lang=v", "-e", """
struct Defaults {
    value int = unsafe { answer() }
    maybe ?int = unsafe { none }
    label &char = c'abc'
}
fn answer() int { return 42 }
fn as_chars(s string) &char { return s.str }
fn main() {
    d := Defaults{}
    assert unsafe { as_chars('abc')[1] } == 98
    assert d.value == 42
    assert d.maybe == none
    assert unsafe { *d.label } == 97
    assert unsafe { d.label[1] } == 98
    mut storage := [4]u8{}
    unsafe {
        mut chars := &char(&storage[0])
        chars[2] = 65
        assert storage[2] == 65
    }
}
""")


def test_reference_and_shared_calls():
    run(CFABRIC, "--lang=v", "-e", """
struct Counter {
mut:
    calls []fn (mut &Counter, int)
    total int
}
fn add(mut c &Counter, n int) { c.total += n }
fn update(shared c Counter, n int) { lock c { c.total += n } }
fn read(shared c Counter) int { rlock c { return c.total } }
struct Wrapper[T] { item T }
fn (w &Wrapper[T]) str() string { return 'item=${w.item}' }
fn write_byte(mut ptr voidptr) {
    unsafe { *(&u8(ptr)) = 42 }
}
fn main() {
    mut c := Counter{}
    c.calls << add
    c.calls[0](mut c, 3)
    assert c.total == 3 && c.calls.len == 1
    shared other := Counter{}
    update(shared other, 7)
    assert read(shared other) == 7
    empty := unsafe { &Wrapper[int](nil) }
    assert empty.str() == '&nil'
    full := &Wrapper[int]{item: 42}
    assert full.str() == 'item=42'
    mut bytes := [u8(0)]
    mut ptr := voidptr(bytes.data)
    write_byte(mut ptr)
    assert bytes[0] == 42
    assert 300 + u8(120) == 420
    assert i8(100) + 1000 == 1100
}
""")
    run(CFABRIC, "--lang=v", "-e", """
@[translated]
module main
struct Item { value int }
fn main() {
    item := Item{42}
    ptr := &(&Item(voidptr(&item)))[0]
    assert ptr.value == 42
}
""")


def test_mutable_struct_parameter_rebinding():
    run(CFABRIC, "--lang=v", "-e", """
@[heap]
struct Box {
mut:
    n int
}
fn choose(mut box Box, next &Box) &Box {
    box = next
    box.n++
    return box
}
fn assign(mut box Box, value Box) { box = value }
fn main() {
    mut first := Box{n: 1}
    other := &Box{n: 2}
    selected := choose(mut first, other)
    assert first.n == 1 && other.n == 3 && selected.n == 3
    assign(mut first, Box{n: 42})
    assert first.n == 42
}
""")


def test_mutable_parameter_captures():
    source = """
fn appender(mut values []int) fn (int) int {
    return fn [mut values] (n int) int {
        values << n
        return values.len
    }
}
fn forward(mut values []int) fn (int) int { return appender(mut values) }
fn make_appender() fn (int) int {
    mut values := [0]
    return forward(mut values)
}
@[heap]
struct Box {
    n int
}
fn switcher(mut current &Box) fn (&Box) {
    return fn [mut current] (next &Box) { current = next }
}
fn main() {
    mut values := []int{}
    a := appender(mut values)
    b := appender(mut values)
    assert a(2) == 1 && b(3) == 2 && values == [2, 3]
    local := fn [mut values] () { values << 4 }
    local()
    assert values.len == 2
    escaped := make_appender()
    for i in 0 .. 10 { assert escaped(i) == i + 2 }
    mut current := &Box{n: 1}
    change := switcher(mut current)
    change(&Box{n: 7})
    assert current.n == 7
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)


def test_callback_parameter_compatibility():
    run(CFABRIC, "--lang=v", "-e", """
type Transform = fn (string) string
type MaybeTransform = Transform | int
type Dispatch = map[string]fn (Dispatch) int
fn wrap(cb fn (Transform) string) string { return cb(identity) }
fn identity(x string) string { return x }
fn apply(cb fn (string) string) string { return cb('ok') }
struct Holder {
    cb ?fn (voidptr) bool
    numbers ?[]int
}
fn ready(h &Holder) bool { return h.cb != none }
fn main() {
    mut handlers := Dispatch(map[string]fn (Dispatch) int{})
    handlers['size'] = fn (all Dispatch) int { return all.len }
    assert unsafe { handlers['size'](handlers) } == 1
    assert wrap(apply) == 'ok'
    label := 'done'
    assert apply(fn [label] () string { return label }) == 'done'
    assert wrap(fn () string { return 'unused' }) == 'unused'
    variant := MaybeTransform(Transform(identity))
    if variant is Transform {
        assert variant('ok') == 'ok'
    } else { panic('missing callback') }
    maybe := ?Transform(identity)
    if maybe != none { assert maybe('ok') == 'ok' }
    h := Holder{cb: ready, numbers: [42]}
    if h.cb != none && h.numbers != none {
        assert h.cb(&h)
        assert h.numbers[0] == 42
    } else { panic('missing fields') }
    check := h.cb or { panic('missing') }
    assert check(&h)
    assert ready == check && check == ready
    callbacks := [identity]
    named := {'identity': identity}
    assert typeof(callbacks).name == '[]fn (string) string'
    assert typeof(named).name == 'map[string]fn (string) string'
}
""")
    bad = run(CFABRIC, "--lang=v", "-e", """
fn accept(cb fn (int) int) int { return cb(1) }
fn size(x string) int { return x.len }
fn main() { accept(size) }
""", check=False)
    assert bad.returncode and 'expected function' in bad.stderr, bad


def test_optional_interface_method():
    run(CFABRIC, "--lang=v", "-e", """
interface Sequence[T] {
mut:
    next() ?T
}
struct Countdown {
mut:
    remaining int
}
fn (mut c Countdown) next() ?int {
    if c.remaining == 0 { return none }
    c.remaining--
    return c.remaining
}
fn collect(seq Sequence[int]) []int {
    mut items := []int{}
    for item in seq { items << item }
    return items
}
fn main() {
    assert collect(Countdown{3}) == [2, 1, 0]
}
""")
    run(CFABRIC, "--lang=v", "-e", """
interface Runner {
    run() ?
    count() int
}
struct Task {
__global:
    value int
}
fn (t Task) run() ? { return }
fn (t Task) count() int { return t.value }
fn main() {
    mut task := Task{}
    task.value = 42
    runner := Runner(task)
    runner.run() or { panic('failed') }
    assert runner.count() == 42
}
""")


def test_generic_receivers_and_closure_storage():
    run(CFABRIC, "--lang=v", "-e", """
struct Cell[T] {
    item T
}
fn (c Cell[T]) pair[T, U](other U) string {
    return '${c.item}:${other}'
}
fn main() {
    cell := Cell[int]{item: 42}
    assert cell.pair[int, string]('v') == '42:v'
    assert typeof(cell.pair[int, bool](true)).name == 'string'
    mut rows := [2][2][]int{}
    base := 2
    mut i := 0
    for next := fn [base] (x int) int { return x + base }; i < 2; i++ {
        rows[i][0] << next(i)
    }
    assert rows[0][0] == [2]
    assert rows[1][0] == [3]
    assert rows[1][1].len == 0
    mut sum := fn (n int) int { return 0 }
    sum = fn [base, sum] (n int) int {
        if n == 0 { return base }
        return n + sum(n - 1)
    }
    assert sum(4) == 12
}
""")


def test_option_result_handler_scopes():
    run(CFABRIC, "--lang=v", "-e", """
fn pair(missing bool) ?(?int, ?int) {
    if missing { return none, none }
    return 3, none
}
fn maybe(ok bool) !int {
    if !ok { return error('unavailable') }
    return 1
}
fn failed(ok bool) bool {
    if ok { maybe(true) } else { maybe(false) }
        or { return err.msg() == 'unavailable' }
    return false
}
fn main() {
    err := 'outer'
    a, b := pair(true) or {
        assert err == 'outer'
        7, 8
    }
    assert a? == 7 && b? == 8
    assert failed(false) && !failed(true)
}
""")


def test_generic_struct_literals():
    run(CFABRIC, "--lang=v", "-e", """
struct Pair[A, B] {
    left A
    right B
}
struct Batch[T] {
    items []T
}
fn retained[T](group &Batch[T]) &Batch[T] { return group }
fn from_pair[A, B](pair Pair[B, A], right A) B { return pair.left }
fn batch_first[T](group Batch[T]) T { return group.items[0] }
fn field_pair[T](args T) string { return '${args.left} ${args.right}' }
type Selection[T] = T | int | string
type Group[T] = int | Batch[T]
fn group_first[T](group Group[T]) T {
    return match group {
        int { 0 }
        Batch[T] { group.items[0] }
    }
}
fn select_value[T](v Selection[T]) Selection[T] { return v }
fn option_names[T](mut x ?T) string {
    before := typeof(x).name
    if x != none { return before + ' ' + typeof(x).name }
    return before
}
fn initial[T](items []T) T { return items[0] }
fn option_item[T](items []?T) T { return items[0] or { panic("missing") } }
fn format_default[T](x T) string { return '${x:_}' }
fn wrap[T](x T) string {
    pair := Pair{right: 2, left: x}
    return '${pair.left} ${pair.right}'
}
fn main() {
    values := [1, 2]
    assert batch_first(items: [2, 1]) == 2
    saved := retained(items: [3])
    assert saved.items[0] == 3
    assert from_pair(left: 7, 'tag') == 7
    assert field_pair(left: 5, right: 'items') == '5 items'
    assert group_first(Batch{[0.5]}) == 0.5
    assert select_value(4) == Selection[int](4)
    assert select_value(true) == Selection[bool](true)
    assert initial(values.reverse()) == 2
    assert wrap([1, 2]!.map(it * 2)) == '[2, 4] 2'
    assert initial(values.repeat(2)) == 1
    assert initial(if values.len > 0 { values.reverse() } else { []int{} }) == 2
    assert initial(match values.len { 2 { values.clone() } else { []int{} } }) == 1
    assert option_item([?int(3)]) == 3
    assert wrap('ok') == 'ok 2'
    assert typeof[[]Pair[int, Pair[string, int]]]().name == '[]Pair[int, Pair[string, int]]'
    assert typeof[?fn (int) int]().name == '?fn (int) int'
    assert format_default('ok') == 'ok'
    mut item := ?int(1)
    assert option_names(mut item) == '?&int &int'
    n := -42
    assert '${n:o} ${n:08o} ${n:5o}' == '-52 -0000052   -52'
    assert '${u64(42):o}' == '52'
    assert wrap(1) == '1 2'
    batch := Batch{[1, 2]}
    assert typeof(batch).name == 'Batch[int]'
    assert batch.items[1] == 2
}
""")
    declarations = """
struct Config {
    name string @[required]
    count int = 42
}
type ConfigAlias = Config
struct User { count int }
struct Holder[T] { value T }
struct Reference { value &int }
struct Wrong { name int }
fn make[T]() T { return T{} }
fn optional[T]() ?T { return ?T{} }
fn wrap[T]() Holder[T] { return Holder[T]{} }
"""
    required = "field 'Config.name' must be initialized"
    reference = "reference field 'Reference.value' must be initialized"
    for expr, message in (
        ("make[Config]()", required),
        ("make[ConfigAlias]()", required),
        ("optional[Config]()", required),
        ("?Config{}", required),
        ("wrap[Config]()", required),
        ("make[Reference]()", reference),
        ("optional[Reference]()", reference),
        ("Reference{}", reference),
    ):
        source = declarations + f"fn main() {{ _ = make[User]()\n_ = {expr} }}"
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode == 1 and message in failed.stderr, failed

    run(CFABRIC, "--lang=v", "-e", declarations + """
struct Pointers {
    bytes byteptr
    text charptr
    value &int = unsafe { nil }
}
fn main() {
    _ = make[Pointers]()
    _ = wrap[&int]()
    _ = $zero(Reference)
    ptr := $new(int)
    assert *ptr == 0
    assert $zero(typeof(ptr).pointee_type) == 0
    opt := ?int(42)
    assert *$new(typeof(opt).payload_type) == 0
    assert $zero(typeof[[]int]()).len == 0
}
""")

    for fields, message in (
        ("count: 9", required),
        ("name: 'a', name: 'b'", "duplicate field"),
        ("name: 1", "expected string, got int"),
        ("...base, missing: 1", "unknown field 'missing'"),
        ("...base, count: 'bad'", "expected int, got string"),
        ("...Wrong{}, count: 3", "expected Config, got Wrong"),
    ):
        source = declarations + f"""
fn update[T](base T) T {{ return T{{{fields}}} }}
fn main() {{ _ = update(Config{{name: 'ok'}}) }}
"""
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode == 1 and message in failed.stderr, failed


def test_generic_constraints():
    constrained = """
interface Named { name string }
struct User { name string }
struct Missing { age int }
fn label[T Named](x T) string { return x.name }
"""
    run(CFABRIC, "--lang=v", "-e", constrained + "fn main() { assert label(User{'a'}) == 'a' }")
    failed = run(CFABRIC, "--lang=v", "-e", constrained + "fn main() { _ = label(Missing{1}) }", check=False)
    assert failed.returncode and "does not satisfy constraint 'Named'" in failed.stderr, failed
    cyclic = "type Loop[T] = Loop[T]\nfn main() { _ := Loop[int]{} }"
    failed = run(CFABRIC, "--lang=v", "-e", cyclic, check=False)
    assert failed.returncode and "circular type alias 'Loop[int]'" in failed.stderr, failed
    mismatch = """type Mapper[T] = fn (T) T
fn call(f Mapper[int]) int { return f[string](1) }
fn main() { _ = call(fn (x int) int { return x }) }
"""
    failed = run(CFABRIC, "--lang=v", "-e", mismatch, check=False)
    assert failed.returncode and "type arguments do not match callback" in failed.stderr, failed
    declarations = """
type Number = int | f64
type Count = int
struct Box[T Number] { value T }
fn identity[T Number](value T) T { return value }
"""
    for body, actual in (
        ("identity[string]('text')", "string"),
        ("identity[Count](Count(1))", "Count"),
        ("identity[Number](Number(1))", "Number"),
        ("assert Box[string]{value: 'text'}.value == 'text'", "string"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", declarations + f"fn main() {{ {body} }}", check=False)
        assert failed.returncode and f"type '{actual}' does not satisfy constraint 'Number'" in failed.stderr, failed


def test_comparison_methods():
    escaping = """
struct Counter { mut: n int }
fn (mut c Counter) bump() int { c.n++ return c.n }
fn get() fn () int {
    mut c := Counter{2}
    return c.bump
}
fn main() { _ = get() }
"""
    failed = run(CFABRIC, "--lang=v", "-e", escaping, check=False)
    assert failed.returncode and "mutable local receiver cannot escape" in failed.stderr, failed
    source = EXAMPLES / "comparison_methods_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "comparison-methods"
        run(CFABRIC, "-o", exe, source)
        run(exe)

    for declaration in (
        "fn (a Time) == (b Time) int { return 0 }",
        "fn (a &Time) == (b Time) bool { return true }",
        "fn (a Time) < (b &Time) bool { return true }",
    ):
        failed = run(CFABRIC, "--lang=v", "-e", f"struct Time {{}}\n{declaration}\nfn main() {{}}", check=False)
        assert failed.returncode and "a comparison method requires two operands of the same type" in failed.stderr, failed


def test_match_evaluation_order():
    source = """
@[has_globals]
module main

__global trace int

fn stamp(tag int, value int) [2]int {
    trace = trace * 10 + tag
    return [value, 0]!
}

fn main() {
    result := match stamp(1, 2) {
        stamp(2, 1), stamp(3, 2), stamp(4, 3) { true }
        else { false }
    }
    assert result
    assert trace == 123
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)


def test_mutable_maps():
    run(CFABRIC, "--lang=v", "-e", """
struct Table {
mut:
    version int
    values map[int]int
}
fn reader(values map[int]int) fn () map[int]int {
    return fn [values] () map[int]int { return values }
}
fn main() {
    mut local := {1: 7}
    read := reader(local)
    local[1] = 8
    assert read()[1] == 8
    mut returned := read()
    returned[1] = 9
    assert local[1] == 9 && read()[1] == 9
    mut table := Table{}
    mut saved := []Table{}
    saved << table
    saved << Table{values: table.values.clone()}
    table.version++
    for i in 0 .. 40 { table.values[i] = i * 2 }
    assert saved[0].version == 0 && saved[0].values.len == 40
    assert saved[0].values[35] == 70 && saved[1].values.len == 0
    table.values.delete(35)
    assert 35 !in saved[0].values
}
""")
    source = EXAMPLES / "mutable_maps_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "mutable-maps"
        run(CFABRIC, "-o", exe, source)
        run(exe)

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "const data = {'key': 1}\nfn main() { for _, mut value in data { value = 2 } }",
        check=False,
    )
    assert failed.returncode and "mutable iteration requires a mutable array or map" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "fn main() { data := map[string]int{}\ndata['key'] = 2 }", check=False)
    assert failed.returncode and "cannot assign to immutable" in failed.stderr, failed


def test_map_key_types():
    source = """
const zeroes = {0.0: 1, -0.0: 2}
const preset = {[[1, 2]!, [3, 4]!]!: 17, [[5, 6]!, [7, 8]!]!: 22}

fn change(mut key [2]int) int {
    key[0] = 3
    return 8
}

fn saved_keys() map[[2]int]int {
    mut key := [1, 2]!
    mut result := map[[2]int]int{}
    result[key] = change(mut key)
    result[key] = 9
    key[0] = 5
    return result
}

fn gather[T](items ...T) []T {
    return items
}

fn main() {
    assert preset[[[1, 2]!, [3, 4]!]!] == 17
    mut keys := saved_keys()
    assert keys[[1, 2]!] == 8
    assert keys[[3, 2]!] == 9
    for key, _ in keys {
        mut edit := key
        edit[0] = 4
    }
    keys.delete([3, 2]!)
    assert [3, 2]! !in keys
    assert [1, 2]! in keys
    remaining := keys.values()
    assert gather(...remaining) == [8]
    assert gather(7, 8) == [7, 8]

    positive := f64(0)
    negative := -positive
    unordered := positive / positive
    assert positive == negative
    assert zeroes.len == 2 && zeroes[positive] == 1 && zeroes[negative] == 2
    mut floats := map[f64]int{positive: 4, negative: 5}
    floats[unordered] = 6
    assert unordered in floats && floats[unordered] == 6
    assert floats[positive] == 4 && floats[negative] == 5
    assert floats == {unordered: 6, negative: 5, positive: 4}
    floats.delete(negative)
    assert negative !in floats && positive in floats
    bits := map[[1]f32]int{[f32(positive)]!: 7, [f32(negative)]!: 8}
    assert bits.len == 2 && bits[[f32(negative)]!] == 8
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)


def test_map_references():
    source = """
type TableRef = &map[string]int
const fixed_ref = &map[string]int{'a': 12}
const inferred_ref = &{'b': 13}
__global initial_ref = &{'c': 14}

fn new_table() TableRef {
    mut table := map[string]int{'first': 3}
    return TableRef(&table)
}

fn main() {
    assert (*fixed_ref)['a'] == 12
    assert (*inferred_ref)['b'] == 13
    assert (*initial_ref)['c'] == 14
    reference := new_table()
    assert 'first' in reference
    (*reference)['first'] += 2
    unsafe {
        reference['first'] += 1
        assert reference['first'] == 6
    }
    for _, value in reference {
        assert unsafe { *value } == 6
    }

    mut table := {'old': 1}
    view := &table
    table = {'new': 2, 'extra': 3}
    assert view.len == 2 && 'new' in view && 'old' !in view

    mut outer := map[string]map[string][]int{}
    ((outer['branch']))['leaf'] << 4
    (outer['branch'])['leaf'] << 5
    assert outer['branch']['leaf'] == [4, 5]

    list := &map[string][]int{}
    unsafe {
        list['key'] << 6
        assert list['key'] == [6]
    }

    mut optional := {'key': ?int(41)}
    mut options := &optional
    for _, mut value in options {
        value = ?int(42)
    }
    println(optional['key'])
    for _, mut value in optional {
        value = ?int(43)
    }
    println(optional['key'])
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        assert run(CFABRIC, "--lang=v", "-e", source, env=env).stdout == "Option(41)\nOption(43)\n"


def test_untyped_array_views():
    source = """
type Words = []u16
fn C.memcmp(voidptr, &char, u64) int

fn write_file_array(path string, buffer array) ! {
    assert path == 'output'
    assert buffer.len == 2 && buffer.cap == 2 && buffer.element_size == 2
    unsafe {
        assert C.memcmp(buffer.data, c'ABCD', uint(buffer.len * buffer.element_size)) == 0
    }
}

fn capacity(buffer array) int {
    assert buffer.len == 0 && buffer.element_size == 1
    return buffer.cap
}

fn main() {
    words := Words([u16(0), 0x4241, 0x4443])
    write_file_array('output', words[1..])!
    assert capacity([]u8{cap: 17}) == 17
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "array-view.v"
        path.write_text(source)
        run(CFABRIC, path)
        exe = Path(tmp) / "array-view"
        run(CFABRIC, "-o", exe, path)
        run(exe)

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn escape() array { return [1, 2] }\nfn main() {}",
        check=False,
    )
    assert failed.returncode and "an untyped array view cannot be returned" in failed.stderr, failed


def test_array_type_growth():
    fields = "\n".join(f"    length_{n} [{n}]u8" for n in range(1, 385))
    source = f"""
struct Layout {{
{fields}
}}

const first = [1]u8{{init: u8(7)}}
const last = [384]u8{{init: u8(21)}}

fn endpoints(values [384]u8) int {{
    return int(values[0]) + int(values[383])
}}

fn main() {{
    assert int(sizeof(Layout)) == 384 * 385 / 2
    assert first[0] == 7 && endpoints(last) == 42
    assert last[382..].len == 2 && last[382..][1] == 21
}}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "array_types.v"
        path.write_text(source)
        exe = Path(tmp) / "array-types"
        run(CFABRIC, path)
        run(CFABRIC, "-o", exe, path)
        run(exe)


def test_large_record_fields():
    steps = "\n".join("total += if total >= 0 { 1 } else { 0 }" for _ in range(540))
    run(CFABRIC, "--lang=v", "-e",
        f"fn main() {{ mut total := 0\n{steps}\nassert total == 540 }}")
    blocks = "\n".join(f"if total >= 0 {{ x := {i} total += x }}" for i in range(540))
    run(CFABRIC, "--lang=v", "-e",
        f"fn main() {{ mut total := 0\n{blocks}\nassert total == {sum(range(540))} }}")
    fields = "\n".join(f"    field_{i} int = {i}" for i in range(300))
    positional = ", ".join(str(i + 1) for i in range(300))
    source = f"""
struct Wide {{
mut:
{fields}
}}

struct Wrapper {{
    child Wide
{fields}
}}

const table = [Wrapper{{child: Wide{{{positional}}}, field_299: 700}}]

fn main() {{
    original := Wrapper{{child: Wide{{field_299: 400}}, field_299: 500}}
    mut child := original.child
    child.field_299 = 600
    assert child.field_299 == 600 && original.child.field_299 == 400
    assert original.field_299 == 500 && original.child.field_255 == 255
    assert table[0].field_299 == 700 && table[0].child.field_299 == 300
}}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "wide.v"
        path.write_text(source)
        exe = Path(tmp) / "wide"
        run(CFABRIC, path)
        run(CFABRIC, "-o", exe, path)
        run(exe)


def test_native_batches():
    checks = "\n    assert value == 7" * 28
    functions = "\n".join(
        f"fn check_{i}(value int) int {{{checks}\n    return echo_value(value)\n}}"
        for i in range(260)
    )
    calls = "\n".join(f"    assert check_{i}(7) == 7" for i in range(260))
    with tempfile.TemporaryDirectory() as tmp:
        path, exe = Path(tmp) / "batches.v", Path(tmp) / "batches"
        path.write_text(
            '#include <stdio.h>\n#include <stdlib.h>\nfn C.abs(int) int\nfn C.fileno(&C.FILE) int\n'
            "fn echo_value(value int) int {\n"
            "    assert C.fileno(C.stdin) == 0 && C.fileno(C.stdout) == 1 && C.fileno(C.stderr) == 2\n"
            "    assert C.fileno(&C.FILE(voidptr(C.stdin))) == 0\n"
            "    assert C.abs(value > 0) == 1 && C.abs(value < 0) == 0\n"
            f"    return C.abs(value)\n}}\n{functions}\n"
            f"fn main() {{\n{calls}\n    println(7)\n}}\n"
        )
        assert run(CFABRIC, path).stdout == "7\n"
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == "7\n"


def test_named_initializers():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "shapes").mkdir()
        (root / "shapes" / "shapes.v").write_text("""
module shapes

pub type Words = [2]int
pub type Rows = [][]int
pub type Voltage = f64
pub type Counts = map[string]int
""")
        source, exe = root / "main.v", root / "named-initializers"
        source.write_text("""
import shapes

const preset = shapes.Words{init: index + 2}

fn reference() &shapes.Words {
    return &shapes.Words{init: index + 3}
}

fn main() {
    assert typeof(shapes.Words{}).name == 'shapes.Words'
    assert preset == [2, 3]!
    matrix := shapes.Rows{len: 2, init: []int{len: index + 1}}
    assert matrix == [[0], [0, 0]]
    assert shapes.Voltage{} == shapes.Voltage(0.0)
    mut counts := shapes.Counts{}
    counts['ready'] = 1
    assert counts['ready'] == 1

    fixed := reference()
    dynamic := &[]int{len: 2, init: index}
    assert fixed.len == 2 && dynamic.len == 2
    assert unsafe { fixed[1] } == 4
    assert unsafe { dynamic[1] } == 1
    assert [2]int(preset) == [2, 3]!
}
""")
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            run(CFABRIC, source, env=env)
        run(CFABRIC, "-o", exe, source)
        run(exe)


def test_module_initializers():
    run(CFABRIC, "--lang=v", "-e", """
fn init(n int) int {
    assert n == 41
    return n + 1
}
fn main() { assert init(41) == 42 }
""")
    source = r"""
@[has_globals]
module main

const alphabet = '09a'.bytes()
const binary = '\x00é\xff'.bytes()
const raw = r'\n'.bytes()
const empty = ''.bytes()
const options = ['run', 'version']
const usage = "Usage [${options.join('|')}]"
const preface = 'PRI * HTTP/2.0'
const prefix = preface[..4]
const absent = &Config(unsafe { nil })

struct Config { value int }
type Handler = fn (int) int
__global handlers = map[string]Handler{}

fn twice(n int) int { return n * 2 }
fn init() { handlers['twice'] = twice }
fn main() {
    assert alphabet.len == 3 && alphabet[2] == 97
    assert binary == [u8(0), 195, 169, 255]
    assert raw == [u8(92), 110] && empty.len == 0
    assert prefix == 'PRI ' && absent == nil
    handle := handlers['twice'] or { panic('missing callback') }
    assert handle(21) == 42
    handlers.delete('twice')
    assert handlers.len == 0
    println(usage)
}
"""
    expected = "Usage [run|version]\n"
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == expected
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        exe = Path(tmp) / "app"
        main.write_text(source)
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == expected


def test_v_binary_strings_and_defaults():
    run(CFABRIC, "--lang=v", "-e", """
struct Label {
    text string
}
fn main() {
    text := 'hello'
    p := &(text[1])
    assert *p == u8(101) && p == unsafe { text.str + 1 }
    items := [text]
    q := &items[0][u128(2)]
    assert *q == u8(108)
    label := Label{text: text}
    r := &label.text[i128(4)]
    assert *r == u8(111)
    end := unsafe { &text[text.len] }
    assert *end == 0
}
""")
    failed = run(CFABRIC, "--lang=v", "-e",
                 "fn main() { s := 'abc'; n := u128(1) << 64; p := &s[n]; println(*p) }", check=False)
    assert failed.returncode == 1 and "index out of range" in failed.stderr, failed
    source = r"""
@[has_globals]
module main

const packed = '\x00é' + 'a\x00z'
const names = ['one', 'two']
const count = names.len
const states = {'on': State.on, 'off': .off}
enum State { off on }
@[flag]
enum Modes { read write }
type Handler = fn (int) int

struct Packet {
    data string
}

struct Defaults {
    name string = 'num${count}'
    process Handler = twice
    missing Handler = nil
    flags Modes = ~Modes.zero()
}

__global message string
fn twice(x int) int { return x * 2 }
fn identity(text string) string { return text }
fn binary_text() string { return [u8(97), 0, 98].bytestr() }
fn binary_result() !string { return binary_text() }
@[direct_array_access]
fn sum_bytes(text string) int {
    mut total := 0
    for i in 0 .. text.len { total += int(text[i]) }
    return total
}
fn last(text string) u8 { return text[text.len - 1] }
fn lengths(a string, b string) int { return a.len + b.len }
fn copy_char(p &char) string { return string{str: &u8(p), len: 1}.clone() }
fn set_message() { message = 'joined' }
fn main() {
    labels := {
        State.on: 'yes'
        .off: 'no'
    }
    assert labels[.off] == 'no'
    assert [State.off .on] == [State.off, State.on]
    assert packed.len == 6 && last(packed) == 122
    assert identity(packed).len == 6
    assert binary_text() == 'a\x00b'
    assert (binary_result() or { '' }).len == 3
    assert sum_bytes('ab') == 195
    assert sum_bytes(binary_text()) == 195
    packet := Packet{binary_text()}
    snapshot := packet
    assert snapshot.data.len == 3 && snapshot.data[2] == 98
    mut found := map[string]int{}
    key := unsafe { 'token:123'.str.vstring_literal_with_len(5) }
    found[key] = 42
    assert found['token'] == 42 && 'token:123' !in found
    assert last('ab') == 98 && lengths('abc', '\x00') == 4
    assert lengths('\x00', packed) == 7
    status := 200
    frame := ':status\x00${status}\x00'
    assert frame == ':status\x00200\x00' && frame.len == 12
    assert frame.split('\x00') == [':status', '200', '']
    assert binary_text().split('\x00') == ['a', 'b']
    assert 'a\x00:b\x00:c'.split('\x00:') == ['a', 'b', 'c']
    assert 'x${packed}~'.len == 8
    words := ['one', 'a\x00z']
    assert last(words[1]) == 122 && words[1] != 'a'
    assert states['off'] == .off
    opts := Defaults{}
    assert opts.name == 'num2' && opts.process(21) == 42
    assert opts.missing == nil && nil != opts.process
    assert opts.flags.has(.read) && opts.flags.has(.write)
    mut buf := [8]char{}
    buf[0] = 90
    assert copy_char(&buf[0]) == 'Z'
    assert message == ''
    mut workers := []thread{}
    workers << spawn set_message()
    workers.wait()
    assert message == 'joined'
    message = ''
    t := spawn set_message()
    t.wait()
    assert message == 'joined'
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        exe = Path(tmp) / "app"
        main.write_text(source)
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            run(CFABRIC, main, env=env)
        run(CFABRIC, "-o", exe, main)
        run(exe)


def test_v_recursive_collections_and_spawn():
    run(CFABRIC, "--lang=v", "-e", """
struct Batch {
    items []int
}
fn first(batch &Batch) int { return batch.items[0] }
fn same(batch &Batch, expected &Batch) bool {
    return voidptr(batch) == voidptr(expected) && batch.items[0] == 42
}
fn (mut batch Batch) check(expected &Batch) {
    job := spawn same(batch, expected)
    matched := job.wait()
    assert matched
    assert same(batch, expected)
}
fn main() {
    mut batch := Batch{items: [42]}
    batch.check(&batch)
    batches := [batch, Batch{items: [17]}]
    jobs := batches.map(spawn first(&it))
    values := jobs.wait()
    assert values == [42, 17]
}
""")
    run(CFABRIC, "--lang=v", "-e", """
type Message = int | string
fn read_message(msg Message) int {
    return match msg {
        int { msg }
        string { msg.len }
    }
}
fn main() {
    a := spawn read_message(Message(37))
    b := spawn read_message(Message('hello'))
    assert a.wait() == 37
    assert b.wait() == 5
}
""")
    source = """
struct Tree {
    label string
    children []Tree
}

fn make_tree() Tree {
    return Tree{label: 'parent', children: [Tree{label: 'child'}]}
}

fn read_tree(tree Tree) string { return tree.children[0].label }
fn populate[T](field &T) { unsafe { replace_children(mut *field) } }
fn replace_children[T](mut children T) {
    children.clear()
    children << Tree{label: 'child'}
}
struct Cache {
mut:
    values []int
}
fn init_cache() &Cache {
    mut cache := unsafe { &Cache(vcalloc_heap(int(sizeof(Cache)))) }
    cache.values = [1, 2]
    return cache
}
fn lookup(values map[string]int, key string) !int { return values[key]! }
fn wrapped(values map[string]int, key string) !int {
    return lookup(values, key) or { error('missing') }
}
fn at(values []int, index int) !int { return values[index]! }
fn milliseconds(nanos u64) i64 { return nanos / 1000000 }

fn gather(items ...Tree) string {
    mut result := ''
    for item in &items { result += item.label }
    return result
}

@[heap]
struct Worker {
mut:
    name string
}

struct PlainWorker {
mut:
    value int
}
fn worker_append(mut items []int) {
    items[0]++
    items << 7
}
fn update_plain(mut worker PlainWorker) { worker.value = 42 }
interface Updatable {
mut:
    increment()
}
fn (mut worker PlainWorker) increment() { worker.value++ }
fn update_box(mut worker Updatable) { worker.increment() }
fn rename(mut worker Worker) { worker.name = 'changed' }
fn (mut w Worker) dispatch() {
    task := spawn w.task('dispatch')
    assert task.wait() == 'dispatch!'
    next := spawn rename(mut w)
    next.wait()
}

fn (mut w Worker) task(arg string) string {
    w.name = arg
    return w.name + '!'
}

fn twice[T](x T) T { return x + x }

fn main() {
    base := 40
    add := fn [base] (n int) int { return base + n }
    first := spawn add(2)
    second := spawn fn [base] () int { return base + 3 }()
    third := spawn twice[int](22)
    assert first.wait() == 42
    assert second.wait() == 43
    assert third.wait() == 44
    ops := {'add': add}
    indexed := unsafe { spawn ops['add'](5) }
    assert indexed.wait() == 45
    mut handles := []thread int{len: 2}
    handles << go add(6)
    assert handles.wait() == [0, 0, 46]
    mut fixed := [2]thread int{}
    fixed[1] = spawn add(7)
    assert fixed.wait() == [0, 47]
    ch := chan int{cap: 1}
    ch <- 42
    ch.close()
    if got := <-ch {
        assert got == 42
    } else {
        assert false
    }
    if _ := <-ch { assert false }
    fallback := <-ch or {
        assert err.msg() == 'channel closed'
        assert err !is none
        -1
    }
    assert fallback == -1
    continued := 4
        - 1
    assert continued == 3
    channels := [2]chan int{}
    channels[0].close()
    assert channels[0].closed && !channels[1].closed
    channels[1].close()
    mut trees := {'root': make_tree()}
    mut tree := Tree{}
    populate(&tree.children)
    assert read_tree(tree) == 'child'
    mut cache := init_cache()
    cache.values << 3
    assert cache.values == [1, 2, 3]
    saved := trees.move()
    assert trees.len == 0
    trees['other'] = make_tree()
    assert saved.len == 1 && 'other' !in saved
    assert saved['root'] == make_tree()
    assert saved['root'] != Tree{label: 'parent'}
    assert gather(...saved['root'].children) == 'child'
    assert gather(label: 'only') == 'only'
    task := spawn read_tree(make_tree())
    assert task.wait() == 'child'
    type := 'text/plain'
    assert type.starts_with('text/')
    assert milliseconds(2000000) == 2
    mut list := ['a', 'b', 'c']
    assert list.repeat(2) == ['a', 'b', 'c', 'a', 'b', 'c']
    assert list.repeat(0).len == 0
    assert list[u64(1)..i64(3)] == ['b', 'c']
    list#[i64(-1)] = 'last'
    assert list#[i64(-1)] == 'last'
    assert (list#[u64(1) << 63] or { 'missing' }) == 'missing'
    assert list#[..u64(1) << 63].len == 3
    list[2] = 'c'
    assert []int{}.repeat(3).len == 0
    assert list.reverse() == ['c', 'b', 'a']
    list.reverse_in_place()
    assert list == ['c', 'b', 'a']
    assert (lookup({'a': 42}, 'a') or { 0 }) == 42
    assert (lookup({'a': 42}, 'b') or { -1 }) == -1
    assert (wrapped({'a': 42}, 'b') or { assert err.msg() == 'missing'; -1 }) == -1
    assert (at([42], 1) or { -1 }) == -1
    mut worker := &Worker{}
    mut pending := [2]
    append_task := spawn worker_append(mut pending)
    append_task.wait()
    assert pending == [3, 7]
    mut plain := &PlainWorker{}
    update := spawn update_plain(mut plain)
    update.wait()
    assert plain.value == 42
    boxed := spawn update_box(mut plain)
    boxed.wait()
    assert plain.value == 43
    direct := spawn rename(mut worker)
    direct.wait()
    assert worker.name == 'changed'
    saved_task := spawn worker.task('saved')
    assert saved_task == saved_task
    assert saved_task.wait() == 'saved!'
    t := spawn worker.task('hello')
    assert t.wait() == 'hello!'
    assert worker.name == 'hello'
    worker.dispatch()
    assert worker.name == 'changed'
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        main = Path(tmp) / "main.v"
        exe = Path(tmp) / "app"
        main.write_text(source)
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            run(CFABRIC, main, env=env)
        run(CFABRIC, "-o", exe, main)
        run(exe)


def test_v_comptime_execution():
    forward = """
module main
$comptime(check())
fn check() { assert answer == 42 }
const answer = 42
fn below[T](values []T, limit T) int {
    mut n := 0
    for n < values.len {
        if values[n] >= limit { return n }
        n = n + 1
    }
    return n
}
fn main() {}
"""
    run(CFABRIC, "--lang=v", "-e", forward.replace("fn main() {}",
        "fn main() { assert $comptime(below([2, 4, 6], 5)) == 2 }"))
    failed = run(CFABRIC, "--lang=v", "-e", forward.replace("== 42", "== 41"), check=False)
    assert failed.returncode and "compile-time assertion failed" in failed.stderr, failed
    source = """
comptime fn word(n int) type {
    if n < 5 { return u32 }
    return u64
}
type Small = $word(4)
struct Numbers { large $word(8) }
comptime fn sum(n int) int {
    if n == 0 { return 0 }
    return n + sum(n - 1)
}
comptime fn tail[T](a []T) T { return a[a.len - 1] }
comptime fn invert(n u8) int {
    mut local := n
    local = ~local
    return int(local)
}
fn square(x int) int { return x * x }
fn as_text(x int) string { return x.str() }
enum Values {
    first = sum(6)
    second = invert(128)
}
const total = $comptime {
    n := 5
    sum(n) + $square(3)
}
const computed = sum(5)
fn main() {
    assert sizeof(Small) == 4
    assert sizeof(Numbers) == 8
    assert computed == 15
    assert int(Values.first) == 21
    assert int(Values.second) == 127
    assert total == 24
    assert $tail[string](['first', 'last']) == 'last'
    assert $comptime(as_text(square(6))) == '36'
    n := 3
    assert $comptime { n := 7 n * 6 } == 42
    assert n == 3
    assert $sum(7) + $square(2) == 32
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    for code, error in [
        ("comptime fn loop(n int) int { return loop(n) } fn main() { _ = $loop(0) }",
         "nesting limit exceeded"),
        ("comptime fn first(a []int) int { return a[1] } fn main() { _ = $first([1]) }",
         "invalid compile-time array index"),
        ("fn main() { _ = $comptime { x := 1 x + 1 } println(x) }", "unknown variable"),
    ]:
        failed = run(CFABRIC, "--lang=v", "-e", code, check=False)
        assert failed.returncode and error in failed.stderr, failed


def test_v_capture_modifiers():
    run(CFABRIC, "--lang=v", "-e", """
struct CaptureCounter {
mut:
    value int
}
fn main() {
    atomic n := 3
    shared counter := CaptureCounter{}
    fn [atomic n, shared counter] () {
        n++
        lock counter { counter.value = n }
    }()
    assert n == 3
    rlock counter { assert counter.value == 4 }
}
""")


def test_v_logical_locations():
    run(CFABRIC, "--lang=v", "-e", """
struct Generated {}
#line 14 "model/input.v"
fn (g Generated) where_from() string {
    return @LOCATION
}
fn main() {
    assert Generated{}.where_from() == 'model/input.v:15, main.Generated{}.where_from'
    #line 50
    assert @FILE_LINE == 'input.v:50'
    assert @COLUMN == '12'
    #line 8 "${unparsed"
    assert '${@FILE}!' == r'${unparsed!'
    assert @LINE == '9'
    assert @BUILD_DATE.len == 10 && @BUILD_TIME.len == 8
    assert @BUILD_TIMESTAMP.i64() > 0 && @PLATFORM.len > 0
}
""")


def test_v_comptime_values():
    source = """
$match @MOD {
    'main' { const active = true }
    $else { const active = false }
}
const target = @OS
const answer = 42
const route = 'GET /users'
const resource = route[5..]
struct EmptyMarker {}
struct Label { title string }
fn main() {
    windows := @OS != 'windows'
    $if windows { assert !windows } $else { assert windows }
    assert 'ÄB'.to_lower() == 'äb'
    segment := resource.to_upper()
    allowed := segment in ['USERS', 'POSTS']
    $if allowed && 'SER' in segment && segment[0..2] == 'US' {
        assert resource == 'users'
    } $else { missing() }
    assert active
    assert target == @OS
    $if clang {
        assert @CCOMPILER == 'clang'
        assert sizeof(EmptyMarker) == 0
    } $else $if gcc {
        assert @CCOMPILER == 'gcc'
        assert sizeof(EmptyMarker) == 0
    } $else {
        assert @CCOMPILER !in ['clang', 'gcc']
    }
    $if @FN != 'main' || $d('disabled', false) { missing() }
    $if c_std == 'gnu11' { assert true } $else { missing() }
    value := answer
    alias := value
    $if alias >= 42 && alias != 43 { assert true } $else { missing() }
    label := 'title'
    other := label
    choice := $match other {
        'other' { missing() }
        'name', 'title' { 1 }
        $else { 0 }
    }
    assert choice == 1
    $match 42 {
        alias { assert true }
        value { missing() }
    }
    obj := Label{'ok'}
    text := obj.title
    assert text == 'ok'
    $for field in Label.fields {
        $if field.name == label && field.is_array == false {
            $match field.name {
                'title' { assert obj.$(field.name) == 'ok' }
                $else { missing() }
            }
        } $else { missing() }
    }
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_v_comptime_mutable_borrow():
    source = """
fn populate[T](mut value T) {
    $if T is $array {
        value << 42
    } $else $if T is $map {
        value['answer'] = 42
    } $else {
        missing()
    }
}
fn main() {
    mut items := []int{}
    populate(mut &items)
    assert items == [42]
    mut entries := map[string]int{}
    populate(mut &entries)
    assert entries['answer'] == 42
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_v_comptime_field_conditions():
    source = """
struct Item { code int }
enum Color {
    red = 1
    blue = 2
}
struct Row {
    item Item
    tags map[string]int
    opt ?int
    color Color
}
fn init_row[T](mut row T) {
    $for field in T.fields {
        $if field.is_struct {
            assert field.is_struct
            row.$(field.name) = Item{7}
        } $else $if field is $map {
            assert field.is_map
            row.$(field.name) = {'x': 2}
        } $else $if field is $option {
            assert field.is_option
        } $else $if field.is_enum {
            row.$(field.name) = 2
        } $else { missing() }
    }
    $if row.item.code in [$int, string] && row.opt is ?int {
        assert row.item.code == 7
    } $else { missing() }
}
fn check_ref[T](value T) bool {
    $if int is T.pointee_type { return true }
    return false
}
fn main() {
    mut row := Row{}
    init_row(mut row)
    assert row.tags['x'] == 2
    assert row.color == .blue
    x := 1
    assert check_ref(&x)
    assert !check_ref(x)
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    ordinary = "enum Color { red } struct Row { mut: color Color } fn main() { mut row := Row{} row.color = 1 }"
    failed = run(CFABRIC, "--lang=v", "-e", ordinary, check=False)
    assert failed.returncode and "expected Color, got int" in failed.stderr, failed
    for declaration, assignment, error in [
        ("mut x := Item{}", "x.code = 1", "field 'code' is immutable"),
        ("x := Item{}", "x.$(f.name) = 1", "cannot assign to immutable"),
        ("mut x := Other{}", "x.$(f.name) = 1", "field 'code' is immutable"),
    ]:
        invalid = f"""
struct Item {{ code int }}
struct Other {{ code int }}
fn main() {{
    {declaration}
    $for f in Item.fields {{ {assignment} }}
}}
"""
        failed = run(CFABRIC, "--lang=v", "-e", invalid, check=False)
        assert failed.returncode and error in failed.stderr, failed


def test_v_comptime_option_unwrap():
    source = """
struct Row { mut: number ?int }
fn increment[T](mut n T) {
    $if T is int { n++ }
}
fn update[T](mut row T) {
    $for field in T.fields {
        $if field.is_option {
            increment(mut row.$(field.name)?)
        }
    }
}
fn collect[T](row T) []int {
    mut out := []int{}
    $for field in T.fields {
        $if field.is_option {
            value := row.$(field.name)
            out << value?
            out << row.$(field.name)?
        }
    }
    return out
}
fn propagate(row Row) ?int {
    $for f in Row.fields {
        n := row.$(f.name)?
        return n
    }
    return 0
}
fn main() {
    assert collect(Row{7}) == [7, 7]
    assert (propagate(Row{}) or { -1 }) == -1
    mut row := Row{}
    update(mut row)
    update(mut row)
    assert row.number? == 2
    $for field in Row.fields {
        $if field.typ is $option {
            increment(mut row.$(field.name)?)
        }
    }
    assert row.number? == 3
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    failed = run(CFABRIC, "--lang=v", "-e", source.replace("Row{7}", "Row{}"), check=False)
    assert failed.returncode and "option not set" in failed.stderr, failed


def test_v_comptime_captures():
    source = """
struct Row {
mut:
    a int
    b int
}
fn (row Row) first() int { return row.a }
fn (row Row) second() int { return row.b }
fn main() {
    row := &Row{1, 2}
    $for field in Row.fields {
        inc := fn [row, field] () {
            (*row).$(field.name) += 1
        }
        inc()
    }
    assert row.a == 2 && row.b == 3
    mut seen := []int{}
    $for method in Row.methods {
        read := fn [method, row] () int { return row.$method() }
        bound := row.$(method.name)
        assert read() == bound()
        seen << read()
    }
    assert seen == [2, 3]
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    for captures, message in [("mut field", "cannot capture immutable"), ("field, field", "duplicate closure capture")]:
        invalid = source.replace("row, field]", f"row, {captures}]")
        failed = run(CFABRIC, "--lang=v", "-e", invalid, check=False)
        assert failed.returncode and message in failed.stderr, failed


def test_v_comptime_method_guards():
    source = """
struct App {}
struct Header { tag int }
struct Context { mut: n int }
struct Custom {
    Header
    Context
}
type Callback = fn (int) int
fn (app App) apply(n int) int { return n * 2 }
fn (app App) bump(mut ctx Context) { ctx.n++ }
fn (app App) add(mut ctx &Context) { ctx.n += 10 }
fn main() {
    app := App{}
    mut ctx := Custom{tag: 99}
    mut p := &ctx.Context
    $for method in App.methods {
        $if method is Callback {
            assert app.$method(21) == 42
        } $else {
            if method.name == 'bump' {
                app.$method(mut ctx)
                app.$method(mut p)
            } else {
                app.$method(mut p)
            }
        }
    }
    assert ctx.tag == 99
    assert ctx.n == 12
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_v_comptime_method_arity():
    source = """
struct App {}
fn (app App) zero() int { return 1 }
fn (app App) one(n int) int { return n }
fn (app App) optional(n ?int) int { return n or { 3 } }
fn collect[T](app T, enabled bool, args []int) []int {
    mut seen := []int{}
    $for method in T.methods {
        if enabled && method.params.len > 0 {
            seen << app.$method(...args)
        } else {
            seen << app.$method()
        }
        seen << -1
    }
    return seen
}
fn main() {
    assert collect(App{}, true, [2]) == [1, -1, 2, -1, 2, -1]
    assert collect(App{}, false, [2]) == [1, -1, -1, 3, -1]
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_v_comptime_method_spread():
    source = """struct App {}
struct Context { mut: text string }
fn (app App) record(mut ctx Context, name string, n int) {
    ctx.text = '${name}:${n}'
}
fn (app App) plain() string { return 'plain' }
fn dispatch[T](app T, mut ctx Context, args []string) {
    $for method in T.methods {
        $if method.name == 'record' {
            assert method.location.ends_with(':3:13')
            app.$method(mut ctx, ...args[1..]) or { assert false }
        } $else {
            assert app.$method(...[]string{}) == 'plain'
        }
    }
}
fn main() {
    mut ctx := Context{}
    app := App{}
    name := 'plain'
    assert app.$name() == 'plain'
    dispatch(app, mut ctx, ['unused', 'value', '42'])
    assert ctx.text == 'value:42'
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    failed = run(CFABRIC, "--lang=v", "-e", source.replace(", '42'", ""), check=False)
    assert failed.returncode and "too few elements" in failed.stderr, failed


def test_v_comptime_metadata():
    source = """
enum Color { red = 3 green = 5 }
type Choice = int | string
struct Example {
    choice Choice
    id i32
}
fn (e Example) add(n int, label string) int { return n + label.len }
fn (e Example) reset() {}
fn main() {
    mut colors := []EnumData{}
    $for c in Color.values {
        colors << c
        assert typeof(c).name == 'EnumData'
    }
    assert colors[0].name == 'red'
    assert colors[1].value == 5
    mut variants := 0
    $for field in Example.fields {
        data := field
        assert data.name == field.name
        $if field.typ is $sumtype {
            $for variant in field.typ.variants { variants++ }
        }
    }
    assert variants == 2
    example := Example{}
    assert typeof(example.id).name == 'i32'
    mut names := []string{}
    $for method in Example.methods {
        $if 1 != method.return_type && method.return_type == 8 {
            assert method.return_type == typeof[int]().idx
            assert method.args.len == 2
            assert method.params[1].name == 'label'
            $for param in method.params {
                names << param.name
                $if param.typ is string { assert param.typ == 21 }
            }
        } $else {
            assert method.name == 'reset'
            assert method.return_type == 1
        }
    }
    assert names == ['n', 'label']
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_v_comptime_attribute_guards():
    source = """
@[attribute]
struct Route { name string }
@[attribute]
struct Other {}
struct Handler {}
fn (h Handler) execute() string { return 'done' }
struct Config {
    number int @[Other]
    handler Handler @[Route: 'route']
    text string @['Route']
}
fn call[T](handler T) string { return handler.execute() }
fn collect[T](value T) []string {
    mut found := []string{}
    $for field in T.fields {
        $for attr in field.attributes {
            $if attr.has_arg {
                assert field.name == 'handler'
            } $else {
                assert field.name != 'handler'
            }
            $if attr is Route && field.name == 'handler' {
                found << attr.name
                found << call(value.$(field.name))
                copy := attr
                assert copy.name == 'Route'
            }
            $if attr !is Route || field.typ !is Handler {
                assert field.name != 'handler'
            } $else {
                found << attr.name
            }
            $if field.typ is Handler { assert attr.name == 'Route' }
        }
    }
    return found
}
fn main() {
    assert collect(Config{}) == ['route', 'done', 'route']
    mut seen := []string{}
    $for attr in endpoint.attributes {
        $if attr is Endpoint && attr.count == 10 {
            seen << attr.name
            metadata := attr
            assert metadata.name == 'Endpoint'
            assert metadata.arg == attr.name
        }
    }
    assert seen == ['index', 'detail']
}
@[attribute: 'fn'; repeatable]
struct Endpoint {
    name string
    count int
}
@[Endpoint('index', count: 010); Endpoint('detail', 10)]
fn endpoint() {}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_v_reflected_arguments():
    source = """
struct Options {
mut:
    limit int
    name string
}

type WordAlias = string
type BothWords = WordAlias | string
type NestedValues = int | []NestedValues
type NullableName = string | charptr
type DepthChoice = Options | &Options | &&Options
type Choice = string | int | i32
type Sequence = int | []int
fn fill(mut seq Sequence) {
    if mut seq is []int {
        seq.clear()
        seq << 42
    }
}
type Buffer = []u8
type Alias = Options
interface Named { title() string }
fn (o Options) title() string { return o.name }
fn get_name(o Named) string { return o.title() }
fn generic_name[T](x T) string { return T.name }
fn increment[T](mut x T) { x++ }
fn set_float[T](mut x T) { x = T(1.5) }
fn change[T](mut value T) {
    idx := value.type_idx()
    $for v in T.variants {
        if mut value is v {
            assert idx == v.typ
            $if v.typ is int { increment(mut value) }
        }
    }
}
fn reset[T](value T) T {
    $for v in T.variants {
        if value is v { return T(v) }
    }
    return value
}
fn copy_bytes(b Buffer) []u8 { return b }
fn assign[T](mut target T) {
    $if T is string { target = 'name' }
    $else $if T is int { target = 42 }
}

fn inspect[T](mut opts T) map[string]string {
    mut result := map[string]string{}
    $for field in T.fields {
        assign(mut opts.$(field.name))
        result[field.name] = typeof(field).name
        assert result[field.name] == typeof(field).name
    }
    return result
}

fn classify[T](value T) string {
    $for variant in T.variants {
        if value is variant { return variant.name }
    }
    return 'unknown'
}

fn main() {
    assert Choice{} == Choice('')
    assert Choice(WordAlias('x')) is WordAlias
    assert BothWords('x') !is WordAlias
    assert BothWords(WordAlias('x')) !is string
    assert NullableName(unsafe { nil }) is charptr
    original := Options{}
    ptr := &original
    assert DepthChoice(ptr) is &Options
    assert DepthChoice(&ptr) is &&Options
    number := 23
    assert Choice(&number) == Choice(23)
    nested := NestedValues([1, 2])
    assert (nested as []NestedValues)[1] == NestedValues(2)
    assert Sequence{} == Sequence(0)
    assert *$new(Sequence) == Sequence(0)
    assert typeof[Sequence]().variant_types == [typeof[int]().idx, typeof[[]int]().idx]
    items := &[10, 20]
    assert (Sequence(items) as []int)[1] == 20
    fixed_items := &[10, 20]!
    assert (*fixed_items)[0] == 10
    mut opts := Options{}
    types := inspect(mut opts)
    assert types['limit'] == 'int' && types['name'] == 'string'
    assert opts.limit == 42 && opts.name.str() == 'name'
    assert classify(Choice(1)) == 'int'
    assert classify(Choice(i32(4))) == 'i32'
    mut seq := Sequence([]int{})
    fill(mut seq)
    assert seq as []int == [42]
    assert classify(reset(Choice(i32(9)))) == 'i32'
    mut choice := Choice(1)
    mut num := 0.0
    set_float(mut num)
    assert num == 1.5
    change(mut choice)
    if choice is int { assert choice == 2 }
    s := Choice('abc')
    if s is string { assert generic_name(s) == 'string' }
    assert generic_name(Alias(opts).title()) == 'string'
    assert get_name(Alias(opts)) == 'name'
    assert classify(Choice('abc')) == 'string'
    assert copy_bytes(Buffer([u8(1), 2])) == [u8(1), 2]
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_constant_initialization():
    source = """
struct Config {
    name string
    width int
    height int
}

type Validator = fn (u8) bool
struct Rule {
    ch rune
    check Validator = unsafe { nil }
}
fn valid(c u8) bool { return c == 42 }
const rules = [Rule{`w`, valid}]

const config = Config{...defaults, name: 'updated', height: 30}
const defaults = Config{name: 'original', width: 70, height: 20}
const saved = capture()
const copy = saved
const dependency = prepare()
const chunk = (128 * (1024 + 1)) - (1 << 7)
const words = [['desktop', 'help'], []string{}, ['version']]
const glyphs = []string{len: 3, init: rune(0x2580 + index).str()}
struct Glyph {
    rows [3]u8
    width int
}
const bitmaps = [Glyph{[1, 2, 3]!, 4}, Glyph{[5, 6, 255]!, 8}]!
const selections = [Config{words[0][1], time_units[1][0], 10}]
const magic = u32(0xf000)
const missing = $if autofree || freestanding || syscalls { 2 } $else $if windows { 2 } $else { int(C.ENOENT) }
const seconds_per_hour = 60 * seconds_per_minute
const hour = seconds_per_hour
const seconds_per_minute = 60
const seconds_per_day = 24 * hour
const time_units = [[seconds_per_minute, seconds_per_hour]!, [seconds_per_day, 1]!]!
const comma_free_units = [
    seconds_per_minute
    /* A comment between elements. */
    seconds_per_hour
]!
const negative_hour = i64(-seconds_per_hour)
const selected = $if native { seconds_per_hour } $else { 0 }
const reciprocal_2_23rd = 1.0 / f64(u32(1) << 23)
const reciprocal_2_52nd = 1.0 / f64(u64(1) << 52)
const half = 1.0 / 2.0
const rounded = f32(16777216) + half * 2.0
const widened = f32(16777216) + f64(1.0)

fn prepare() int {
    print('prepare ')
    return 40
}

fn capture() int {
    print('capture ')
    return dependency + 2
}

fn init() {
    print('init ')
}

fn main() {
    assert config.name == 'updated' && config.width == 70 && config.height == 30
    assert defaults.name == 'original' && defaults.height == 20
    assert copy == 42 && saved == 42 && dependency == 40 && chunk == 131072
    assert rules[0].check(42) && !rules[0].check(1)
    assert words[0][1] == 'help' && words[1].len == 0 && words[2][0] == 'version'
    assert glyphs.len == 3 && glyphs[0] == '▀' && glyphs[2] == '▂'
    bitmap := &bitmaps[1]
    assert bitmap.rows[0] == 5 && bitmap.rows[2] == 255 && bitmap.width == 8
    assert selections[0].name == 'help' && selections[0].width == 86400
    assert int(magic) == 61440
    assert missing == 2 && C.O_RDONLY == 0
    assert C.SIG_ERR != C.SIG_DFL && C.SIG_IGN != C.SIG_ERR
    assert C.ETIMEDOUT > 0
    assert f64(C.FLT_EPSILON) == reciprocal_2_23rd
    assert C.DBL_EPSILON == reciprocal_2_52nd
    assert (C.LOCK_EX | C.LOCK_NB) != C.LOCK_SH && C.LOCK_UN != C.LOCK_EX
    assert time_units[0][0] == 60 && time_units[0][1] == 3600 && time_units[1][0] == 86400
    assert comma_free_units[0] == 60 && comma_free_units[1] == 3600
    local_units := [
        [1, 2]!,
        [3
         4]!
    ]!
    assert local_units[0][1] == 2 && local_units[1][0] == 3
    assert negative_hour == i64(-3600) && selected == 3600
    assert reciprocal_2_23rd * f64(u32(1) << 23) == 1.0
    assert reciprocal_2_52nd * f64(u64(1) << 52) == 1.0
    assert f64(u64(1) << 63) == 9223372036854775808.0
    assert rounded == f32(16777216) && widened == f64(16777217)
    println(saved)
}
"""
    expected = "prepare capture init 42\n"
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == expected
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "constants.v"
        exe = Path(tmp) / "constants"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == expected
        run(CFABRIC, "-o", exe, EXAMPLES / "runtime_collection_constants_test.v")
        run(exe)

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        dep = root / "dep"
        dep.mkdir()
        (dep / "dep.v").write_text("""
@[has_globals]
module dep
__global state int
fn init() { state = 42 }
pub fn answer() int { return state }
""")
        main = root / "main.v"
        main.write_text("""
import dep
const answer = dep.answer()
fn main() { assert answer == 42 }
""")
        run(CFABRIC, main)

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "const start = make()\nfn make() int { return start }\nfn main() {}",
        check=False,
    )
    assert failed.returncode == 1 and "circular constant initialization" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "const start = next + 1\nconst next = start\nfn main() {}",
        check=False,
    )
    assert failed.returncode == 1 and "circular reference in constant 'start'" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "const invalid = 1.0 / 0.0\nfn main() {}", check=False)
    assert failed.returncode == 1 and "division by zero in constant expression" in failed.stderr, failed


def test_program_arguments():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "main.v"
        main.write_text("""
import launch
fn main() {
    assert arguments().len == 3
    flags := launch.args[1..]
    assert flags.len == 2 && flags[0] == 'hello there'
    assert flags[1] == ''
    println(flags[0])
}
""")
        mod = root / "launch"
        mod.mkdir()
        (mod / "args.v").write_text("module launch\n@[markused]\npub const args = arguments()\n")
        argv = ("hello there", "")
        assert run(CFABRIC, main, *argv).stdout == "hello there\n"
        exe = root / "app"
        run(CFABRIC, "-o", exe, main)
        assert run(exe, *argv).stdout == "hello there\n"

    marked = run(CFABRIC, "--netlist", "--lang=v", "-e", """
const borrowed = arguments()
@[markused]
const args = borrowed
fn main() {}
""")
    assert "GLOB_ADDR" in marked.stderr, marked


def test_voidptr_argument_storage():
    run(CFABRIC, "--lang=v", "-e", """
fn read(args ...voidptr) {
    unsafe {
        assert *(&int(args[0])) == -3
        assert *(&f64(args[1])) == 1.5
        assert *(&string(args[2])) == 'text'
        words := &usize(args[2])
        assert words[1] == 4 && words[2] == 1
        assert *(&int(args[3])) == 8
    }
}
fn main() {
    x := 8
    read(i8(-3), f32(1.5), 'text', &x)
}
""")


def test_inline_fields_and_reference_membership():
    run(CFABRIC, "--lang=v", "-e", r"""
/* disabled
//*/
struct Sample {
    pub mut count int
    label string
}
fn pending(x int) int
@[noalloc: strict]
fn positive(x int) bool { return x > 0 }
fn main() {
    mut s := Sample{label: 'ab\
        cd'}
    s.count++
    assert s.label == 'abcd'
    a := [1, 2]
    p := &a
    assert s.count in p
    assert 3 !in p
    assert positive(s.count)
    assert typeof[!string]().name == '!string'
}
""")


def test_union_interface_display():
    run(CFABRIC, "--lang=v", "-e", """
interface Value {}
struct Item {}
union Slot {
    number f64
    value Value
}
fn main() {
    live := Slot{value: Item{}}
    assert live.str().contains('value: Value(Item{})')
    inactive := Slot{number: 2.0}
    assert inactive.str().contains('value: unknown interface value')
}
""")


def test_borrowed_map_result():
    run(CFABRIC, "--lang=v", "-e", """
struct Table {
mut:
    data map[string]int
}
fn (mut t Table) view() !map[string]int {
    mut borrowed := unsafe { t.data }
    return borrowed
}
fn (mut t Table) add() ! {
    mut tab := unsafe { t.view()! }
    tab['key'] = 42
}
fn main() {
    mut table := Table{}
    table.add()!
    assert table.data['key'] == 42
    unsafe {
        ptr := &table.data
        found := &(*ptr)['key'] or { panic('missing') }
        assert *found == 42
    }
}
""")


def test_constant_array_links():
    source = """
struct Link {
    n int
    prev &Link = unsafe { nil }
}
const nodes = [Link{9, unsafe { nil }}, Link{4, unsafe { &nodes[0] }}, Link{6, unsafe { &nodes[1] }}]!
fn main() {
    assert nodes[2].prev.n == 4
    assert nodes[2].prev.prev.n == 9
    assert nodes[2].prev == &nodes[1]
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    failed = run(CFABRIC, "--lang=v", "-e", source.replace("&nodes[0]", "&nodes[3]"), check=False)
    assert failed.returncode and "constant array index out of bounds" in failed.stderr, failed


def test_fixed_matrix_storage():
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut rows := [[1, 2]!, [3, 4]!]!
    unsafe {
        ptr := &int(&rows)
        assert ptr[2] == 3
        rows[1][0] = 9
        assert ptr[2] == 9
        rows[1] = [10, 11]!
        assert ptr[3] == 11
    }
}
""")


def test_pointer_inference_and_comparisons():
    run(CFABRIC, "--lang=v", "-e", """
fn C.strlen(&i8) uint
fn C.strlen(&char) usize
fn change[T](mut item T) {
    assert T.name == 'int'
    item = T(42)
}
fn missing[T](value T) bool {
    return value == nil
}
fn main() {
    mut n := 1
    mut ptr := &n
    change(mut ptr)
    assert n == 42
    assert missing(?&int(none))
    assert !missing(?&int(ptr))
    assert C.strlen(c'abc') == 3
}
""")


def test_instrumentation_attributes():
    run(CFABRIC, "--lang=v", "-e", """
@[noalloc; nosuspend]
fn C.strlen(&char) usize
fn main() { assert C.strlen(c'hello') == 5 }
""")
    failed = run(CFABRIC, "--lang=v", "-e", "@[nosuspend]\nfn main() {}", check=False)
    assert failed.returncode and "nosuspend is currently supported on C declarations" in failed.stderr, failed
    source = """
@[no_profile; no_trace]
fn quiet(value int) int {
    if value > 0 { return value + 1 }
    return 0
}

@[noinline]
fn counted(value int) int {
    return quiet(value)
}

fn main() {
    assert counted(41) == 42
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    if platform.machine() not in ("arm64", "aarch64"):
        return
    with tempfile.TemporaryDirectory() as tmp:
        profile = Path(tmp) / "v.cfprof"
        run(CFABRIC, f"--profile-gen={profile}", "--lang=v", "-e", source)
        counters = profile.read_text()
        assert "CORE counted 1\n" in counters, counters
        assert " quiet " not in counters, counters


def test_conditional_functions():
    source = """
struct Receiver {
    value int
}

@[if hooks ?]
fn hook(value int) { println(value) }

@[if hooks ?]
fn (r Receiver) hook(value int) { println(r.value + value) }

fn receiver() Receiver {
    println('receiver')
    return Receiver{20}
}

fn argument() int {
    println('argument')
    return 2
}

fn main() {
    hook(argument())
    receiver().hook(argument())
    callback := hook
    callback(9)
    println('done')
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "done\n"
    enabled = run(CFABRIC, "-Dhooks", "--lang=v", "-e", source)
    assert enabled.stdout == "argument\n2\nreceiver\nargument\n22\n9\ndone\n"
    failed = run(CFABRIC, "--lang=v", "-e",
                 "@[if hooks ?]\nfn hook(value int) {}\nfn main() { hook('x') }",
                 check=False)
    assert failed.returncode and "expected int, got string" in failed.stderr, failed


def test_noreturn_functions():
    source = """
struct ExitStatus {
    code int
}

@[noreturn]
fn C._Exit(int)

@[noreturn]
fn (status ExitStatus) stop() {
    C._Exit(status.code)
}

@[noreturn]
fn stop_forever() {
    for {}
}

fn fail() !int {
    return error('unavailable')
}

fn recoverable(ok bool) int {
    return if ok {
        42
    } else {
        fail() or { ExitStatus{23}.stop() }
    }
}

fn required_result() int {
    status := ExitStatus{23}
    status.stop()
}

fn main() {
    assert recoverable(true) == 42
    required_result()
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        result = run(CFABRIC, "--lang=v", "-e", source, check=False, env=env)
        assert result.returncode == 23 and result.stderr == "", result
        branch = source.replace("    required_result()\n", "    recoverable(false)\n")
        result = run(CFABRIC, "--lang=v", "-e", branch, check=False, env=env)
        assert result.returncode == 23 and result.stderr == "", result

    for body, diagnostic in (
        ("if flag { exit(1) }", "can reach the end"),
        ("for { break }", "can reach the end"),
        ("return", "functions cannot return"),
    ):
        invalid = f"@[noreturn]\nfn stop(flag bool) {{ {body} }}\nfn main() {{}}"
        result = run(CFABRIC, "--lang=v", "-e", invalid, check=False)
        assert result.returncode and diagnostic in result.stderr, result


def test_native_object_cache():
    with tempfile.TemporaryDirectory(prefix="cf v ") as tmp:
        root = Path(tmp)
        source = root / "probe.v"
        helper = root / "value.c"
        header = root / "my value.h"
        cache = root / "cache"
        exe = root / "app"
        env = {**os.environ, "CF_V_CACHE": str(cache), "CF_LINK_TRACE": "1"}
        helper.write_text('#include "my value.h"\nint read_value(void) { return VALUE + ADD; }\n')
        header.write_text("#define VALUE 40\n")
        source.write_text("""#flag -DADD=2
#flag -I "@DIR/optional"
#flag "@DIR/value.c"
fn C.read_value() int
fn main() { println(C.read_value()) }
""")

        def build(answer, event):
            result = run(CFABRIC, "-o", exe, source, env=env)
            assert f"[v cache] {event}" in result.stderr, result
            assert run(exe).stdout == f"{answer}\n"

        build(42, "miss")
        build(42, "hit")
        assert "[v cache] hit" in run(CFABRIC, source, env=env).stderr
        entry, = cache.iterdir()
        entry.write_bytes(entry.read_bytes()[:-1])
        build(42, "miss")
        header.write_text("#define VALUE 44\n")
        build(46, "miss")
        source.write_text(source.read_text().replace("ADD=2", "ADD=3"))
        build(47, "miss")
        helper.write_text(helper.read_text().replace("VALUE +", "VALUE -"))
        build(41, "miss")
        build(41, "hit")
        for setting in ("0", str(helper)):
            result = run(CFABRIC, "-o", exe, source, env={**env, "CF_V_CACHE": setting})
            assert "[v cache]" not in result.stderr, result
            assert run(exe).stdout == "41\n"
        header.unlink()
        failed = run(CFABRIC, "-o", exe, source, check=False, env=env)
        assert failed.returncode and "my value.h" in failed.stderr, failed
        assert run(exe).stdout == "41\n"


def test_header_bridge_cache():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "probe.c.v"
        header = root / "my header.h"
        exe = root / "app"
        env = {**os.environ, "CF_V_CACHE": str(root / "cache"), "CF_LINK_TRACE": "1"}
        log = root / "cc.log"
        cc = root / "cc"
        cc.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$CC_LOG"\nexec "$REAL_CC" "$@"\n')
        cc.chmod(0o755)
        env.update(CC_LOG=str(log), REAL_CC=shutil.which("cc"),
                   PATH=str(root) + os.pathsep + os.environ["PATH"])
        header.write_text("#define BASE 40\n")
        source.write_text("""#include "@DIR/my header.h"
#define VALUE() (BASE + EXTRA)
fn C.VALUE() int
fn main() { println(C.VALUE()) }
""")

        def build(answer, event, extra=2):
            result = run(CFABRIC, f"-DEXTRA={extra}", "-o", exe, source, env=env)
            assert any(f"[v cache] {event}" in line and "headers_0.c" in line
                       for line in result.stderr.splitlines()), result
            assert run(exe).stdout == f"{answer}\n"

        build(42, "miss")
        build(42, "hit")
        header.write_text("#define BASE 41\n")
        build(43, "miss")
        build(44, "miss", extra=3)
        source.write_text(source.read_text().replace("BASE +", "BASE -"))
        build(39, "miss")
        build(39, "hit")
        assert "-Wl,-r" not in log.read_text()
        obj = root / "probe.o"
        run(CFABRIC, "-DEXTRA=2", "-c", "-o", obj, source, env=env)
        assert "-Wl,-r" in log.read_text()
        run("cc", obj, "-o", exe, "-lm")
        assert run(exe).stdout == "39\n"


def test_source_linker_inputs():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "main.v"
        (root / "c helper.c").write_text("int answer(void) { return ANSWER; }\n")
        main.write_text("""
#flag windows @VMODROOT/missing.o
#flag -DANSWER=42
#flag "@VMODROOT/c helper.o"
#flag -lm
fn C.answer() int

fn main() {
    assert arguments()[1] == 'argument'
    println(C.answer())
    exit(7)
}
""")
        exe = root / "app"
        direct = run(CFABRIC, main, "argument", check=False)
        assert direct.returncode == 7 and direct.stdout == "42\n", direct
        linked = run(CFABRIC, "-o", exe, main)
        assert "duplicate libraries: '-lm'" not in linked.stderr, linked
        hosted = run(exe, "argument", check=False)
        assert hosted.returncode == 7 and hosted.stdout == "42\n", hosted

        if sys.platform == "darwin":
            (root / "helper.m").write_text(
                "#ifndef __OBJC__\n#error Expected Objective-C\n#endif\nint answer(void) { return ANSWER; }\n")
            main.write_text(main.read_text().replace("c helper.o", "helper.m"))
            direct = run(CFABRIC, main, "argument", check=False)
            assert direct.returncode == 7 and direct.stdout == "42\n", direct

        headers = root / "include dir"
        headers.mkdir()
        (headers / "dep.h").write_text("int source_dep(void);\n")
        dep = root / "dep.c"
        dep.write_text("int source_dep(void) { return 38; }\n")
        obj = root / "dep.o"
        library = root / "libcfabric_v_flag_probe.a"
        run("cc", "-fPIC", "-c", "-o", obj, dep)
        run("ar", "rcs", library, obj)
        binding = """
#flag -I "@DIR/include dir" -DDELTA=4
#flag -L@DIR -l cfabric_v_flag_probe
#include "dep.h"
#define CF_ANSWER() (source_dep() + DELTA)
fn C.CF_ANSWER() int

@[export: 'cf_flag_answer']
fn answer() int { return C.CF_ANSWER() }
"""
        main.write_text(binding + "\nfn main() { assert answer() == 42 }\n")
        run(CFABRIC, main)
        run(CFABRIC, "-o", exe, main)
        run(exe)

        main.write_text(binding)
        shared = root / ("libflag_probe.dylib" if sys.platform == "darwin" else "libflag_probe.so")
        run(CFABRIC, "-shared", "-o", shared, main)
        consumer = root / "client.c"
        consumer.write_text("int cf_flag_answer(void);\nint main(void) { return cf_flag_answer() != 42; }\n")
        run("cc", "-o", exe, consumer, shared)
        run(exe)

        (root / "cfabric_v_flag_probe.pc").write_text("""
Name: CFabric V flag probe
Description: private library and compile flags
Version: 2.0
Cflags: -I"${pcfiledir}/include dir" -DDELTA=4
Libs: -L"${pcfiledir}"
Libs.private: -lcfabric_v_flag_probe
""")
        packages = """
$if $pkgconfig('cfabric_v_flag_probe >= 3.0') {
    #include "@DIR/missing.h"
} $else $if $pkgconfig('cfabric_v_flag_probe') {
    #pkgconfig --cflags cfabric_v_flag_probe
    #pkgconfig --static --libs cfabric_v_flag_probe
} $else {
    #include "@DIR/missing.h"
}
#pkgconfig cfabric_v_missing_package
"""
        pkg_binding = packages + binding[binding.index('#include'):]
        env = {**os.environ, "PKG_CONFIG_PATH": str(root), "PKG_CONFIG_LIBDIR": str(root)}
        main.write_text(pkg_binding + "\nfn main() { assert answer() == 42 }\n")
        run(CFABRIC, main, env=env)
        # A library specified first must also satisfy a later object's references.
        helper = root / "caller.c"
        helper.write_text("int source_dep(void); int caller(void) { return source_dep(); }\n")
        run("cc", "-fPIC", "-c", "-o", root / "caller.o", helper)
        main.write_text(packages + """
#flag @DIR/caller.o
fn C.caller() int
fn main() { assert C.caller() == 38 }
""")
        run(CFABRIC, "-o", exe, main, env=env)
        run(exe)
        main.write_text(pkg_binding)
        run(CFABRIC, "-shared", "-o", shared, main, env=env)
        run("cc", "-o", exe, consumer, shared)
        run(exe)


def test_global_array_storage():
    source = """
@[has_globals]
module main

fn C.memset(dest voidptr, value int, length usize) voidptr
__global buffer = [16]u64{}
__global inline_rows = [[1, 2], [3, 4]]!
__global initialized = []int{len: 3, init: index + 10}
__global empty_numbers = []int{}
fn append_number(mut numbers []int) { numbers << 23 }
fn write_buffer(mut numbers [16]u64) { numbers[4] = 33 }
fn global_buffer() &[16]u64 { return &buffer }
fn pick(numbers ...&[]int) &[]int { return numbers[1] }
fn picked() &[]int {
    a := [1, 2]!
    b := [3, 4]!
    return pick(a, b)
}
struct State {
mut:
    nums []int
    names map[int]string
}
__global state = State{}


fn buffer_ptr() voidptr {
    return unsafe { voidptr(&buffer[0]) }
}

fn main() {
    assert buffer.len == 16 && buffer[0] == 0
    length := buffer.len / 2
    C.memset(buffer_ptr(), 1, length)
    assert int(buffer[0]) == 0x0101010101010101 && buffer[1] == 0
    assert buffer[1..3].len == 2
    assert inline_rows[1] == [3, 4]
    assert initialized == [10, 11, 12]
    initialized[1] += 5
    buffer[2] = 17
    assert initialized[1] == 16 && buffer[2] == 17
    append_number(mut empty_numbers)
    assert empty_numbers == [23]
    empty_numbers = [42]
    append_number(mut empty_numbers)
    assert empty_numbers == [42, 23]
    kept := picked()
    ptr := global_buffer()
    write_buffer(mut buffer)
    assert buffer[4] == 33
    assert ptr[4] == 33
    assert *kept == [3, 4]
    buffer = [16]u64{}
    assert buffer[4] == 0
    mut pairs := {'one': 1, 'two': 2}
    pairs['one'], pairs['two'] = pairs['two'], pairs['one']
    assert pairs['one'] == 2 && pairs['two'] == 1
    state.nums << 4
    state.names[4] = 'four'
    assert state.nums[0] == 4
    assert state.names[4] == 'four'
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path, exe = root / "globals.v", root / "globals"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        run(exe)

    dynamic = EXAMPLES / "global_arrays_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, dynamic, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "global-arrays"
        run(CFABRIC, "-o", exe, dynamic)
        run(exe)


def test_scalar_global_storage():
    source = """
@[has_globals]
module main

fn C.pthread_self() voidptr

const anchor = make_anchor()
__global (
    count i64 = 40
    ready bool
    thread_id = current_thread()
)

fn make_anchor() int { return 1 }
fn current_thread() u64 { return u64(C.pthread_self()) }
fn read_id(value &u64) u64 { return *value }
fn init() {
    assert thread_id == current_thread()
    count += anchor
    ready = true
}

fn main() {
    assert ready && count == 41
    before := &count
    assert *before == 41 && read_id(&thread_id) == current_thread()
    count++
    assert count == 42 && *before == 42
    println(count)
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "42\n"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path, exe = root / "globals.v", root / "globals"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == "42\n"


def test_runtime_struct_global_storage():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "state").mkdir()
        (root / "state" / "state.v").write_text("""
@[has_globals]
module state

struct State {
    value int
}

struct Defaults {
    items []int = make_items()
}

__global shared_state = State{value: load_value()}
__global defaults Defaults
__global from_function = make_items()

fn load_value() int {
    return 17
}

fn make_items() []int {
    mut items := []int{cap: 2}
    items << 20
    items << 5
    return items
}

pub fn value() int {
    return shared_state.value + defaults.items[0] + from_function[1]
}
""")
        path, exe = root / "main.v", root / "globals"
        path.write_text("""
module main

import state

fn main() {
    assert state.value() == 42
}
""")
        run(CFABRIC, path)
        run(CFABRIC, "-o", exe, path)
        run(exe)


def test_c_imports():
    source = """
fn C.strlen(text &char) uint
@[trusted]
fn C.strcmp(&char, &char) int
fn C.getenv(&char) &char

fn main() {
    assert C.strlen(c'hello') == 5
    assert C.strcmp(c'hello', c'hello') == 0
    assert C.getenv(c'CFABRIC_V_MISSING_ENV_FOR_TEST') == unsafe { nil }
}
"""
    env = os.environ.copy()
    env.pop("CFABRIC_V_MISSING_ENV_FOR_TEST", None)
    run(CFABRIC, "--lang=v", "-e", source, env=env)
    variadic = r"""
fn C.printf(&char, ...voidptr) int
fn main() {
    C.printf(c'%s %d %.1f\n', c'V', u8(7), f32(1.5))
}
"""
    assert run(CFABRIC, "--lang=v", "-e", variadic).stdout == "V 7 1.5\n"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        provider = root / "typed.c"
        provider.write_text(
            "#include <stdint.h>\n"
            "static unsigned short word = 42;\n"
            "unsigned short *borrow_word(void) { return &word; }\n"
            "int read_word(unsigned short *value) { return *value; }\n"
            "typedef struct { int value; } Box;\n"
            "Box *borrow_box(void) { static Box box = {42}; return &box; }\n"
            "int read_box(Box *value) { return value->value; }\n"
            "int64_t wide_delta(int64_t value) { return value + 25; }\n"
            "int sum11(int a, int b, int c, int d, int e, int f, int g, int h, int i, int j, int k) {\n"
            "    return a + 2*b + 3*c + 4*d + 5*e + 6*f + 7*g + 8*h + 9*i + 10*j + 11*k;\n"
            "}\n"
        )
        (root / "typed.h").write_text(
            '/* read_word(value) is supplied by another object. */\n'
            'static const char *description = "wide_delta(x)";\n'
            "#define sum11(...) (-1)\n#define header_only(x) ((x) + 1)\n"
            "typedef struct { int value; } Box;\n#define BOX_VALUE(box) ((box)->value)\n"
        )
        main = root / "typed.v"
        main.write_text("""
fn C.borrow_word() &u16
fn C.read_word(value &u16) int
@[typedef]
struct C.Box {}
fn C.borrow_box() &C.Box
fn C.read_box(value &C.Box) int
type C.WideWord = i64
type C.WideDelta = C.WideWord
fn C.wide_delta(C.WideDelta) C.WideWord

#include "@DIR/typed.h"
fn C.sum11(int, int, int, int, int, int, int, int, int, int, int) int
@[c_extern]
fn C.sum11(int, int, int, int, int, int, int, int, int, int, int) int
fn C.header_only(int) int
fn C.BOX_VALUE(&C.Box) int

const big_negative = i64(-9_000_000_000)

fn main() {
    assert C.read_word(C.borrow_word()) == 42
    assert C.read_box(C.borrow_box()) == 42
    assert C.BOX_VALUE(C.borrow_box()) == 42
    wide := C.wide_delta(C.WideWord(big_negative))
    assert wide == i64(-8_999_999_975)
    assert wide < -1 && wide - 25 == big_negative
    assert -wide == i64(8_999_999_975)
    assert i64(-9_223_372_036_854_775_808) >> 62 == -2
    assert int(C.wide_delta(17)) == 42
    assert C.sum11(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11) == 506
    assert C.header_only(41) == 42
}
""")
        obj, exe = root / "typed.o", root / "typed"
        run("cc", "-c", "-o", obj, provider)
        run(CFABRIC, "-o", exe, main, obj)
        run(exe)
        main.write_text(variadic)
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == "V 7 1.5\n"

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn C.read_word(&u16) int\nfn main() { assert C.read_word(c'x') == 0 }",
        check=False,
    )
    assert failed.returncode and "expected &u16, got &char" in failed.stderr, failed
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "imports.v"
        path.write_text(source)
        exe = Path(tmp) / "imports"
        run(CFABRIC, "-o", exe, path)
        run(exe, env=env)
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn C.strlen(&char) usize\nfn C.strlen(&char) int\nfn main() {}\n",
        check=False,
    )
    assert failed.returncode and "conflicting C ABI signatures for 'strlen'" in failed.stderr, failed
    pages = run(CFABRIC, "--lang=v", "-e", """
fn C.sysconf(i32) i64
fn main() {
    size := C.sysconf(C._SC_PAGESIZE)
    assert size > 0 && (size & (size - 1)) == 0
    assert int(size) > 0
}
""")
    assert pages.stdout == ""


def test_c_headers():
    if hasattr(os, "O_NOFOLLOW"):
        run(CFABRIC, "--lang=v", "-e", f"fn main() {{ assert C.O_NOFOLLOW == {os.O_NOFOLLOW} }}")
    if sys.platform == "darwin":
        run(CFABRIC, "--lang=v", "-e", """
module main
#include <time.h>
struct C.timespec {
    tv_sec i64
    tv_nsec i64
}
fn C.nanosleep(req &C.timespec, rem &C.timespec) i32
fn main() {
    delay := C.timespec{}
    assert C.nanosleep(&delay, unsafe { nil }) == 0
}
""")
        run(CFABRIC, "--lang=v", "-e", """
fn main() {
    info := C.stat{st_flags: u32(0x40000000), st_gen: u32(7)}
    assert info.st_flags & u32(0x40000000) != 0 && info.st_gen == 7
}
""")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "helper.h").write_text(
            '#ifndef HELPER_H\n#define HELPER_H\n#include "nested.h"\n'
            '#define shared_value nested_value\n#endif\n'
        )
        (root / "nested.h").write_text(
            '#include "helper.h"\n'
            'static int nested_value /* signature */ (void) { return 42; }\n'
            'static int nested_byte(const unsigned char *p) { return *p; }\n'
        )
        (root / "helper.c.v").write_text('module main\n#include "@DIR/helper.h"\n')
        (root / "bindings.c.v").write_text(
            "module main\n#include <stdint.h>\nfn C.shared_value() int\nfn C.nested_byte(&u8) int\n"
        )
        (root / "main.v").write_text(
            "module main\nfn main() {\n    assert C.shared_value() == 42\n"
            "    assert C.nested_byte('A'.str) == 65\n}\n"
        )
        run(CFABRIC, root / "main.v")

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        bindings = root / "binding.c.v"
        bindings.write_text("""
module main

$if windows {
    #insert "@DIR/missing.h"
} $else {
    #include <stdint.h>
    #include <sys/socket.h>
    #include windows <missing-windows-header.h>
    #include macos "@DIR/poll helper.h"
    #include linux "@DIR/poll helper.h"
    $if !macos && !linux {
        #include "@DIR/poll helper.h"
    }
    #insert "@DIR/pointer delta.h"
    fn C.header_delta(i16) i16
    fn C.header_mode(u16) u16
    fn C.header_wide(C.ptrdiff_t) C.ptrdiff_t
    fn C.header_socket() int
    @[markused]
    fn C.header_ticks() u64
    pub const C.HEADER_DELTA i16
    pub const C.HEADER_OFFSET C.ptrdiff_t
}

enum SocketKind {
    datagram = C.SOCK_DGRAM
    stream = C.SOCK_STREAM
}

@[export: 'poll_probe']
fn poll_probe(value i16) i16 {
    return C.header_delta(value)
}

@[export: 'mode_probe']
fn mode_probe(value u16) u16 {
    return C.header_mode(value)
}

@[export: 'wide_probe']
fn wide_probe(value i64) i64 {
    return C.header_wide(value)
}

@[params]
struct HeaderOptions {
    offset i16 = C.HEADER_DELTA
    wide i64 = C.HEADER_OFFSET
}

@[export: 'default_probe']
fn default_probe() i64 {
    options := HeaderOptions{}
    return options.wide + i64(options.offset)
}
""")
        (root / "poll helper.h").write_text("""
enum { HEADER_DELTA = 7 };
static inline int16_t header_delta(int16_t input) { return input - HEADER_DELTA; }
static inline uint16_t header_mode(uint16_t input) { return input | 0x8000; }
static inline uint64_t header_ticks(void) { static uint64_t ticks; return ++ticks; }
static inline int32_t header_socket(void) { return SOCK_DGRAM; }
""")
        (root / "pointer delta.h").write_text(
            "#include <stddef.h>\n"
            "static inline void *header_alloc(void) { return malloc(1); }\n"
            "#define HEADER_OFFSET INT64_C(0x100000000)\n"
            "static inline ptrdiff_t header_wide(ptrdiff_t input) { return input - HEADER_OFFSET; }"
        )
        (root / "macros.c.v").write_text(r"""
module main

#define INCREMENT(value) \
    ((value) + 1)

fn C.INCREMENT(input int) int

fn macro_probe(value int) int {
    return C.INCREMENT(value)
}
""")
        main = root / "main.v"
        main.write_text("""
module main

const initial_tick = C.header_ticks()

fn main() {
    assert C.header_ticks() == u64(2) && initial_tick == u64(1)
    assert C.header_ticks() == u64(3) && initial_tick == u64(1)
    assert poll_probe(i16(-11)) == -18
    assert poll_probe(i8(-128)) == -135
    assert poll_probe(u8(255)) == 248
    assert mode_probe(u8(255)) == 33023
    assert mode_probe(u16(511)) == 33279
    assert mode_probe(u16(u32(0x10200))) == 33280
    assert u16(-1) == 65535
    assert wide_probe(1) == i64(-4_294_967_295)
    assert poll_probe(C.HEADER_DELTA) == 0
    assert wide_probe(C.HEADER_OFFSET) == 0
    assert macro_probe(41) == 42
    assert int(SocketKind.datagram) == C.header_socket()
    assert default_probe() == i64(4_294_967_303)
    assert HeaderOptions{offset: i16(2)}.offset == 2
    println(poll_probe(i16(9)))
}
""")
        assert run(CFABRIC, root).stdout == "2\n"
        exe = root / "app"
        run(CFABRIC, "-o", exe, root)
        assert run(exe).stdout == "2\n"

        obj = root / "bindings.o"
        archive = root / "libbindings.a"
        shared = root / ("libbindings.dylib" if sys.platform == "darwin" else "libbindings.so")
        run(CFABRIC, "-c", "-o", obj, bindings)
        run("ar", "rcs", archive, obj)
        run(CFABRIC, "-shared", "-o", shared, bindings)
        client = root / "client.c"
        client.write_text("""
#include <stdint.h>

int16_t poll_probe(int16_t input);
uint16_t mode_probe(uint16_t input);
int64_t wide_probe(int64_t input);
int64_t default_probe(void);

int main(void) {
    return poll_probe(-11) != -18 || poll_probe(9) != 2 || mode_probe(511) != 33279 ||
        wide_probe(1) != -INT64_C(4294967295) || default_probe() != INT64_C(4294967303);
}
""")
        for library in (archive, shared):
            run("cc", "-o", exe, client, library)
            run(exe)


def test_c_extern_globals_and_renames():
    if sys.platform != "win32":
        # @[c_extern] __global C.name Type binds an object defined elsewhere
        # (here libc's environ); loads go through its real address.
        src = "@[c_extern]\n__global C.environ &&char\nfn main() { println(C.environ != 0) }\n"
        assert run(CFABRIC, "--lang=v", "-e", src).stdout == "true\n"
    if sys.platform != "win32":
        # A C function declared returning string yields a V string built
        # from the returned bytes; null maps to the empty string.
        src = (
            "fn C.getenv(charptr) string\n"
            "fn main() { println(C.getenv(c\"PATH\") != \"\") println(C.getenv(c\"NO_SUCH_VAR_XYZ_123\") == \"\") }\n"
        )
        assert run(CFABRIC, "--lang=v", "-e", src).stdout == "true\ntrue\n"
    # @[c: 'puts'] binds the V-side declaration to a differently named C symbol.
    src = "@[c: 'puts']\nfn C.my_puts(&char) int\nfn main() { _ = C.my_puts(c'hi') println('done') }\n"
    assert run(CFABRIC, "--lang=v", "-e", src).stdout == "hi\ndone\n"
    # A constant array of C strings with the trailing unchecked marker.
    src = "const names = [c'alpha', c'beta']!\nfn main() { println(names.len) println(names[0] != 0) }\n"
    assert run(CFABRIC, "--lang=v", "-e", src).stdout == "2\ntrue\n"
    # @[markused] on a __global block, and typed entries without initializers.
    src = "@[markused]\n__global (\n\ta int\n\tb = 2\n)\nfn main() { println(a + b) }\n"
    assert run(CFABRIC, "--lang=v", "-e", src).stdout == "2\n"
    # volatile record fields (plain and C records) parse and keep their flag.
    src = "struct SecretByte { mut: volatile value u8 }\nfn main() { mut b := SecretByte{} b.value = 7 println(b.value) }\n"
    assert run(CFABRIC, "--lang=v", "-e", src).stdout == "7\n"
    # A C record with no host header definition cannot be probed; lay it out
    # locally from its V-side field declarations instead of dying.
    src = (
        "struct C.point { pub: x i32 y i32 }\n"
        "fn main() { p := C.point{x: 3, y: 4} println(p.x + p.y) }\n"
    )
    assert run(CFABRIC, "--lang=v", "-e", src).stdout == "7\n"
    # A field default naming an imported global is evaluated per
    # construction, and a const derived from a literal-initialized
    # global folds to its initializer value.
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "mem").mkdir()
        (root / "mem" / "mem.v").write_text(
            "module mem\npub __global (\n\tpage_size = u64(4096)\n)\n"
        )
        (root / "main.v").write_text(
            "module main\nimport mem\n"
            "const chunk = page_size / 2\n"
            "struct S { mut: data_end u64 = page_size }\n"
            "fn main() { s := S{} println(s.data_end) println(chunk) }\n"
        )
        assert run(CFABRIC, root).stdout == "4096\n2048\n"


def test_c_global_initializers():
    if sys.platform == "win32":
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "config.h").write_text("""
struct Config { int value; };
#define CONFIG_INITIALIZER {41}
static inline int step_config(struct Config *config) { return ++config->value; }
""")
        source = root / "globals.c.v"
        source.write_text("""
@[has_globals]
module main

#flag -lpthread
@[typedef]
struct C.pthread_mutex_t {}
@[cinit]
__global mutex C.pthread_mutex_t = C.PTHREAD_MUTEX_INITIALIZER
fn C.pthread_mutex_lock(&C.pthread_mutex_t) int
fn C.pthread_mutex_unlock(&C.pthread_mutex_t) int

#include "@DIR/config.h"
struct C.Config {}
@[cinit]
__global config C.Config = C.CONFIG_INITIALIZER
fn C.step_config(&C.Config) int

fn main() {
    assert C.pthread_mutex_lock(&mutex) == 0
    assert C.step_config(&config) == 42
    assert C.step_config(&config) == 43
    assert C.pthread_mutex_unlock(&mutex) == 0
}
""")
        run(CFABRIC, source)
        exe = root / "cinit"
        run(CFABRIC, "-o", exe, source)
        run(exe)


def test_darwin_x64_filesystem_abi():
    if sys.platform != "darwin":
        return
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "files.v"
        obj = Path(tmp) / "files.o"
        src.write_text("""
fn C.stat(&char, voidptr) int
fn C.opendir(&char) voidptr
fn C.readdir(voidptr) voidptr
fn C.closedir(voidptr) int
fn main() {
    mut buf := [256]u8{}
    assert C.stat(c'.', &buf[0]) == 0
    d := C.opendir(c'.')
    assert C.readdir(d) != unsafe { nil }
    assert C.closedir(d) == 0
}
""")
        run(CFABRIC, "--arch=x64", "-c", "-o", obj, src)
        imports = set(run("nm", "-u", obj).stdout.split())
        assert {"_stat$INODE64", "_opendir$INODE64", "_readdir$INODE64", "_closedir"} <= imports, imports


def test_c_record_storage():
    if sys.platform == "win32":
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "layout.h").write_text("""
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
struct Embedded { uint8_t prefix; pthread_mutex_t mutex; uint32_t tail; atomic_uintptr_t flag; };
struct SignedFields { int64_t wide; int32_t narrow; };
#define CF_NATIVE_NEGATIVE (-9000000000LL)
enum ProbeValues { CF_NATIVE_ANSWER = 42 };
static int32_t read_narrow(const void *value) {
    return ((const struct SignedFields *)value)->narrow;
}
static int correct_layout(void *address, pthread_mutex_t *mutex, size_t size) {
    struct Embedded *value = address;
    return &value->mutex == mutex && size == sizeof(*value) && value->prefix == 7 && value->tail == 42;
}
static uintptr_t update_flag(atomic_uintptr_t *flag) {
    atomic_init(flag, 41);
    return atomic_fetch_add(flag, 1) + 1;
}
""")
        source = root / "layout.c.v"
        source.write_text("""
#flag -lpthread
#include "@DIR/layout.h"
@[typedef]
pub struct C.pthread_mutex_t {}
@[typedef]
pub struct C.atomic_uintptr_t {}
fn C.correct_layout(voidptr, &C.pthread_mutex_t, usize) int
fn C.update_flag(&C.atomic_uintptr_t) usize
fn C.pthread_mutex_init(&C.pthread_mutex_t, voidptr) int
fn C.pthread_mutex_lock(&C.pthread_mutex_t) int
fn C.pthread_mutex_unlock(&C.pthread_mutex_t) int
fn C.pthread_mutex_destroy(&C.pthread_mutex_t) int
fn C.read_narrow(voidptr) int

struct C.SignedFields {
    wide i64
    narrow i32
}
struct NativeFields {
    wide i64
    narrow i32
}
const native_answer = C.CF_NATIVE_ANSWER

struct Embedded {
    prefix u8 = 7
    mutex C.pthread_mutex_t
    tail u32 = 42
    flag C.atomic_uintptr_t
}

fn main() {
    value := Embedded{}
    signed := C.SignedFields{wide: u64(42), narrow: u64(17)}
    assert signed.wide == i64(42) && signed.narrow == 17
    assert C.read_narrow(voidptr(&signed)) == 17
    native := NativeFields{wide: i64(42), narrow: 23}
    assert C.read_narrow(voidptr(&native)) == 23
    assert native_answer == 42 && C.CF_NATIVE_NEGATIVE == i64(-9000000000)
    unsafe {
        mutex := &value.mutex
        assert C.correct_layout(&value, mutex, usize(sizeof(Embedded))) == 1
        assert C.pthread_mutex_init(mutex, nil) == 0
        assert C.pthread_mutex_lock(mutex) == 0
        assert C.pthread_mutex_unlock(mutex) == 0
        assert C.pthread_mutex_destroy(mutex) == 0
        assert C.update_flag(&value.flag) == usize(42)
    }
}
""")
        run(CFABRIC, source)
        exe = root / "layout"
        run(CFABRIC, "-o", exe, source)
        run(exe)

        (root / "layout_probe.h").write_text("""
#pragma once
#include <stdint.h>
typedef struct { uint64_t hidden; uint32_t count; } CFTestRecord;
struct CFLink { struct CFLink *next; int value; };
static CFTestRecord *touch_record(CFTestRecord *record) {
    if (record->hidden != 0) return 0;
    record->count = 431;
    return record;
}
""")
        opaque = root / "opaque"
        opaque.mkdir()
        (opaque / "opaque.c.v").write_text("""
module opaque
#include "@DIR/../layout_probe.h"
@[typedef]
pub struct C.CFTestRecord {}
pub fn record_size() int {
    return sizeof(C.CFTestRecord)
}
""")
        probe = root / "probe.c.v"
        probe.write_text("""
import opaque

#include "@DIR/layout_probe.h"
@[typedef]
struct C.CFTestRecord {
    count u32
}
fn C.touch_record(&C.CFTestRecord) &C.CFTestRecord
type Link = C.CFLink
struct C.CFLink {
    next &Link
    value int
}
struct Envelope {
    payload C.CFTestRecord
}
fn main() {
    link := Link{next: unsafe { nil }, value: 9}
    assert link.value == 9 && link.next == unsafe { nil }
    mut envelope := Envelope{}
    assert sizeof(C.CFTestRecord) == 16 && opaque.record_size() == 16
    address := unsafe { C.touch_record(&envelope.payload) }
    assert address != unsafe { nil }
    assert address.count == 431 && envelope.payload.count == 431
}
""")
        run(CFABRIC, probe)

        for fixture in ("poll_records.c.v", "clock_records.c.v"):
            source = EXAMPLES / fixture
            run(CFABRIC, source)
            exe = root / source.stem
            run(CFABRIC, "-o", exe, source)
            run(exe)


def test_channel_handoff():
    if sys.platform == "win32":
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "handoff.h").write_text("""
#include <pthread.h>
#include <stdlib.h>
static pthread_t worker;
static void (*receive)(void);
static void *run_reader(void *arg) { (void)arg; receive(); return 0; }
static void start_reader(void (*callback)(void)) {
    receive = callback;
    if (pthread_create(&worker, 0, run_reader, 0)) abort();
}
static void join_reader(void) { if (pthread_join(worker, 0)) abort(); }
""")
        source = root / "handoff.c.v"
        source.write_text("""
#include "@DIR/handoff.h"
fn C.start_reader(fn())
fn C.join_reader()
__global handoff = ?chan int(none)
__global received int
fn reader() {
    queue := handoff or { panic('missing channel') }
    buffer := chan int{cap: 1}
    item := <-queue
    buffer <- item
    received = <-buffer
}
fn main() {
    queue := chan int{}
    handoff = queue
    C.start_reader(reader)
    buffer := chan int{cap: 1}
    buffer <- 42
    item := <-buffer
    queue <- item
    C.join_reader()
    assert received == 42 && queue.len == 0
}
""")
        exe = root / "handoff"
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            run(CFABRIC, "-o", exe, source, env=env)
            run(exe)


def test_c_callbacks():
    failed = run(CFABRIC, "--lang=v", "-e", """
fn C.atexit(handler fn ()) int

fn main() {
    value := 42
    callback := fn [value] () { println(value) }
    C.atexit(callback)
}
""", check=False)
    assert failed.returncode == 1 and "cannot cross the C callback ABI" in failed.stderr, failed
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        bindings = root / "bindings.c.v"
        bindings.write_text("""
module main

fn C.invoke_event(EventHandler, i32) i32
fn C.capture_signal(i32)
fn C.caught_signal() i32
fn C.signal_number() i32
fn C.raise(i32) i32

#flag -I @DIR
#include <callbacks.h>
#define SET_HANDLER(sig, handler) signal((sig), (void (*)(int))(handler))

fn C.SET_HANDLER(sig i32, handler SignalHandler) voidptr
fn C.blend(Blend) f64
fn C.get_blend() Blend
fn C.default_blend(f32, i32) f64
fn C.transform(fn (&u8) &u8) u8
fn C.call_count(fn (uint) int) i32
fn C.count_native(uint) i32
""")
        (root / "callbacks.h").write_text("""
#include <stddef.h>
typedef double (*Blend)(float, int32_t);
typedef int32_t (*CountCallback)(size_t);
static inline int32_t call_count(CountCallback callback) { return callback(42); }
static inline int32_t count_native(size_t count) { return (int32_t)count; }
static inline double blend(Blend callback) { return callback(1.25f, 40); }
static inline double default_blend(float a, int32_t b) { return a + b; }
static inline Blend get_blend(void) { return default_blend; }
static inline uint8_t transform(uint8_t *(*callback)(uint8_t *)) {
    uint8_t data[] = {7, 42};
    return *callback(data);
}
""")
        (root / "main.v").write_text("""
module main

enum Event { ready = 7 }
type EventHandler = fn (Event) i32
type SignalHandler = fn (Event)
type Blend = fn (f32, i32) f64

fn handle(event Event) i32 { return int(event) * 6 }
fn trap(event Event) { C.capture_signal(int(event)) }

fn main() {
    assert C.invoke_event(handle, 7) == 42
    assert C.blend(fn (gain f32, value i32) f64 { return f64(gain) + value }) == 41.25
    from_c := C.get_blend()
    assert from_c(f32(0.5), 4) == 4.5
    assert C.blend(C.default_blend) == 41.25
    direct := C.default_blend
    assert direct(f32(0.5), 4) == 4.5
    pointer_callback := fn (bytes &u8) &u8 { return unsafe { bytes + 1 } }
    assert C.transform(pointer_callback) == 42
    assert C.call_count(C.count_native) == 42

    number := C.signal_number()
    previous := SignalHandler(C.SET_HANDLER(number, trap))
    assert C.raise(number) == 0
    assert C.caught_signal() == number
    C.SET_HANDLER(number, previous)
}
""")
        provider = root / "callbacks.c"
        provider.write_text("""
#include <signal.h>
#include <stdint.h>

static volatile sig_atomic_t caught;
int32_t invoke_event(int32_t (*handler)(int32_t), int32_t event) { return handler(event); }
void capture_signal(int32_t value) { caught = value; }
int32_t caught_signal(void) { return caught; }
int32_t signal_number(void) { return SIGUSR1; }
""")
        obj, exe = root / "callbacks.o", root / "app"
        run("cc", "-c", "-o", obj, provider)
        run(CFABRIC, "-o", exe, root, obj)
        run(exe)

    failed = run(CFABRIC, "--lang=v", "-e", """
struct Record { field int }
type Invalid = fn (Record)
fn C.invalid(Invalid)
fn main() {}
""", check=False)
    assert failed.returncode and "unsupported C ABI type" in failed.stderr, failed


def test_native_c_helpers():
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        (directory / "answer.h").write_text("static inline int add_one(int n) { return n + 1; }\n")
        (directory / "twice.c").write_text("int twice(int n) { return n * 2; }\n")
        entry = directory / "main.v"
        entry.write_text("""
module main
#include "@DIR/answer.h"
#flag @DIR/twice.c
fn C.add_one(int) int
fn C.twice(int) int
fn main() { assert C.twice(C.add_one(20)) == 42 }
""")
        run(CFABRIC, "--v-cc=cfabric", entry)


def test_module_object():
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        entry = directory / "frame.v"
        entry.write_text("module render\n#flag helper.o\npub struct Frame {\n stats Stats\n}\n")
        (directory / "stats.v").write_text("module render\npub struct Stats {\n pixels int\n}\n")
        (directory / "runtime.v").write_text("""
module render
struct Batch {
mut:
    frames []Frame
}
fn (b &Batch) first() int {
    frame := &b.frames[0]
    return frame.stats.pixels
}
fn finish() { println('finished') }
fn init() {
    println('started')
    at_exit(finish) or { panic(err.msg()) }
}
const initial = initial_count()
fn initial_count() int { return 7 }
pub fn count() int {
    worker := spawn initial_count()
    return worker.wait() + initial
}
""")
        obj = directory / "frame.o"
        env = os.environ.copy()
        if sys.platform == "darwin" and platform.machine() == "arm64":
            env["PATH"] = str(directory)  # No host C compiler or V executable.
        run(CFABRIC, "-c", "-o", obj, entry, env=env)
        client = directory / "client.c"
        client.write_text("extern int render__count(void);\nint main(void) { return render__count() != 14; }\n")
        exe = directory / "client"
        run(CFABRIC, "-o", exe, client, obj)
        assert run(exe).stdout == "started\nfinished\n"


def test_shared_library_runtime():
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        provider = directory / "runtime.v"
        provider.write_text("""
module runtime_api

const label = make_label()
fn make_label() string {
    print('const ')
    return 'value ' + 'is'
}
fn finish() { println('done') }
fn init() {
    print('init ')
    at_exit(finish) or { panic(err.msg()) }
}
@[export: 'show_number']
fn show_number(n int) {
    text := '${label} ${n} '
    print(text)
    unsafe { text.free() }
}
""")
        shared = directory / ("libruntime.dylib" if sys.platform == "darwin" else "libruntime.so")
        run(CFABRIC, "-shared", "-o", shared, provider)
        client = directory / "client.c"
        client.write_text("""
void show_number(int);
int main(void) {
    show_number(1);
    show_number(2);
    return 0;
}
""")
        exe = directory / "client"
        run("cc", "-o", exe, client, shared, f"-Wl,-rpath,{directory}")
        assert run(exe).stdout == "const init value is 1 value is 2 done\n"


def test_c_exports():
    run(CFABRIC, "--lang=v", "-e", """
struct ManagedValue { number int }
fn dispose(value voidptr) { unsafe { free(value) } }
fn main() {
    first := &ManagedValue{1}
    second := &ManagedValue{2}
    assert first.number + second.number == 3
    dispose(first)
    dispose(second)
}
""")
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        provider = directory / "api.v"
        provider.write_text("""
module native_api

const limit = 4096

@[export: 'cf_v_limit']
fn limit_message() &char {
    return &char('limit: ${limit} pixels'.str)
}

@[export: 'cf_v_add']
pub fn add(a int, b int) int { return a + b }

@[export: 'cf_v_toggle']
fn toggle(value bool) bool { return !value }

@[export: 'cf_v_affine']
fn affine(gain f32, delta int, base f64) f64 { return base + gain * delta }

@[export: 'cf_v_greeting']
fn greeting() &char { return c'hello from V' }

@[export: 'cf_v_identity']
fn identity(handle voidptr) voidptr { return handle }

@[export: 'cf_v_size']
fn size(value usize) usize { return value }

@[export: 'cf_v_alloc_bytes']
fn alloc_bytes(size int) &u8 {
    unsafe {
        buffer := malloc_noscan(size)
        C.memset(buffer, 42, uint(size))
        if size > 0 {
            assert buffer[0] == 42
            buffer[size - 1] = 7
        }
        return buffer
    }
}
""")
        object_file = directory / "api.o"
        archive = directory / "libvapi.a"
        shared = directory / ("libvapi.dylib" if sys.platform == "darwin" else "libvapi.so")
        run(CFABRIC, "-c", "-o", object_file, provider)
        run("ar", "rcs", archive, object_file)
        run(CFABRIC, "-shared", "-o", shared, provider)

        c_client = directory / "client.c"
        c_client.write_text("""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

const char *cf_v_limit(void);
int cf_v_add(int a, int b);
bool cf_v_toggle(bool value);
double cf_v_affine(float gain, int delta, double base);
const char *cf_v_greeting(void);
void *cf_v_identity(void *handle);
size_t cf_v_size(size_t value);
unsigned char *cf_v_alloc_bytes(int size);

int main(void) {
    int payload = 42;
    assert(strcmp(cf_v_limit(), "limit: 4096 pixels") == 0);
    assert(cf_v_add(-8, 50) == 42);
    assert(cf_v_toggle(false) && !cf_v_toggle(true));
    assert(cf_v_affine(1.25f, 4, 0.5) == 5.5);
    assert(cf_v_affine(1.25f, -4, 0.5) == -4.5);
    assert(strcmp(cf_v_greeting(), "hello from V") == 0);
    assert(cf_v_identity(&payload) == &payload);
    assert(cf_v_size((size_t)1 << 40) == ((size_t)1 << 40));
    unsigned char *bytes = cf_v_alloc_bytes(8);
    assert(bytes);
    assert(bytes[0] == 42 && bytes[7] == 7);
    free(bytes);
    free(cf_v_alloc_bytes(0));
    return 0;
}
""")
        v_client = directory / "client.v"
        v_client.write_text("""
fn C.cf_v_add(int, int) int
fn C.cf_v_toggle(bool) bool
fn C.cf_v_affine(f32, int, f64) f64
fn C.cf_v_greeting() &char
fn C.cf_v_identity(voidptr) voidptr
fn C.cf_v_size(usize) usize
fn C.strcmp(&char, &char) int

fn main() {
    assert C.cf_v_add(-8, 50) == 42
    assert C.cf_v_toggle(false) && !C.cf_v_toggle(true)
    assert C.cf_v_affine(1.25, 4, 0.5) == 5.5
    assert C.strcmp(C.cf_v_greeting(), c'hello from V') == 0
    assert C.cf_v_identity(unsafe { nil }) == unsafe { nil }
    assert C.cf_v_size(42) == 42
}
""")
        executable = directory / "client"
        for link_args in ([archive], [shared, f"-Wl,-rpath,{directory}"]):
            run("cc", "-o", executable, c_client, *link_args)
            run(executable)
            run(CFABRIC, "-o", executable, v_client, *link_args)
            run(executable)

        rejected = directory / "bad_export.v"
        rejected.write_text("@[export: 'bad']\nfn bad() string { return 'native string' }\n")
        failed = run(CFABRIC, "-c", "-o", object_file, rejected, check=False)
        assert failed.returncode and "unsupported C export result type 'string'" in failed.stderr, failed

    for allocation, diagnostic in (
        ("malloc_noscan(1)", "malloc_noscan requires unsafe"),
        ("unsafe { malloc_noscan(-1) }", "negative allocation size"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", f"fn main() {{ _ = {allocation} }}", check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    unsafe {
        buffer := malloc_noscan(1)
        buffer[0] = 65
        free(buffer)
        free(nil)
    }
}
""")
    failed = run(CFABRIC, "--lang=v", "-e", """
fn main() {
    unsafe {
        buffer := malloc_noscan(2)
        buffer[0] = 65
        buffer[1] = 0
        text := buffer.vstring_with_len(1)
        assert text == 'A'
        free(buffer)
    }
}
""", check=False)
    assert failed.returncode and "cannot free a buffer adopted by a V string" in failed.stderr, failed
    for action in ("_ = buffer[0]", "buffer[0] = 1"):
        source = f"fn main() {{ buffer := unsafe {{ malloc_noscan(1) }}\n{action} }}"
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and "indexing a byte pointer requires unsafe" in failed.stderr, failed


def test_v3d(checkout):
    with tempfile.TemporaryDirectory() as tmp:
        project = Path(tmp)
        for name in ("v.mod", "v3d/alias.v", "lib/v3d/vector.v"):
            source = checkout / name
            if not source.is_file():
                raise AssertionError(f"v3d input is missing: {source}")
            path = project / name
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, path)
        app = project / "app"
        app.mkdir()
        (app / "main.v").write_text("""
module main
import v3d

fn main() {
    x := v3d.vec3(1, 0, 0)
    y := v3d.Vec3{y: 1}
    z := x.cross(y)
    assert z.x == 0 && z.y == 0 && z.z == 1
    assert x.dot(y) == 0
    assert (x + y - x).y == 1
    diagonal := v3d.vec3(3, 4, 0)
    assert diagonal.length() == 5
    assert diagonal.normalized().x == f32(0.6)
    println('v3d Vec3 ok')
}
""")
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            assert run(CFABRIC, app, env=env).stdout == "v3d Vec3 ok\n"
        binary = project / "vec3"
        run(CFABRIC, "-o", binary, app)
        assert run(binary).stdout == "v3d Vec3 ok\n"
    print("PASS: v3d Vec3 with its original module alias and vector source")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vroot", type=Path, action="append",
                        help="search this V checkout for curated test sources (repeat in priority order)")
    parser.add_argument("--v3d", type=Path, help="run the Vec3 probe using this v3d checkout")
    args = parser.parse_args()
    test_examples()
    test_script_entry()
    test_range_counter_conversions()
    test_range_updates()
    test_dos32()
    test_optimization_flags()
    test_macho_executable()
    test_modules()
    test_generic_positional_initializers()
    test_embedded_arguments_and_reference_guards()
    test_generic_member_access()
    test_sibling_module()
    test_main_file()
    test_import_resolution()
    test_tender_language_cases()
    test_c_source_overrides()
    test_arch_source_overrides()
    test_reachable_imports()
    test_platform_conditions()
    test_atomic_integer_updates()
    test_nested_sum_and_fixed_row()
    test_generic_receiver_and_comptime_iteration()
    test_constant_strings_and_method_attributes()
    test_source_location_literals()
    test_template_and_embedded_file()
    test_manifest_literal()
    test_results()
    test_error_payloads()
    test_numeric_match_patterns()
    test_numeric_alias_operators()
    test_nested_array_bindings()
    test_option_field_casts()
    test_optional_calls_and_guards()
    test_nil_branch_types()
    test_option_literals()
    test_flag_enum_argument_evaluated_once()
    test_dump()
    test_manifest_constants()
    test_unevaluated_sizeof()
    test_wide_integer_constants()
    test_vroot()
    test_upstream_runner()
    test_floats()
    test_records()
    test_wide_integer_fields()
    test_string_layout()
    test_explicit_layout()
    test_aligned_records()
    test_mutable_slice_iteration()
    test_interface_fields()
    test_float_alias_interface_methods()
    test_unsafe_interface_methods()
    test_recursive_generics_and_prototypes()
    test_shared_map_select_condition()
    test_global_array_addresses()
    test_symbolic_enum_imports()
    test_translated_array_initializers()
    test_interface_map_and_generic_result()
    test_named_sum_variants()
    test_sum_types()
    test_interpolation()
    test_record_display()
    test_process_library_compatibility()
    test_exit_callbacks()
    test_array_sort()
    test_string_search()
    test_array_fields()
    test_function_syntax_and_dispatch()
    test_variadic_functions()
    test_option_pointers()
    test_wide_calls()
    test_unbuffered_select()
    test_index_operators()
    test_unsafe_field_defaults()
    test_reference_and_shared_calls()
    test_mutable_struct_parameter_rebinding()
    test_mutable_parameter_captures()
    test_callback_parameter_compatibility()
    test_optional_interface_method()
    test_generic_receivers_and_closure_storage()
    test_option_result_handler_scopes()
    test_generic_struct_literals()
    test_generic_constraints()
    test_comparison_methods()
    test_match_evaluation_order()
    test_mutable_maps()
    test_map_key_types()
    test_map_references()
    test_untyped_array_views()
    test_record_table_growth()
    test_array_type_growth()
    test_large_record_fields()
    test_native_batches()
    test_named_initializers()
    test_module_initializers()
    test_v_binary_strings_and_defaults()
    test_v_recursive_collections_and_spawn()
    test_v_comptime_execution()
    test_v_capture_modifiers()
    test_v_logical_locations()
    test_v_comptime_values()
    test_v_comptime_mutable_borrow()
    test_v_comptime_field_conditions()
    test_v_comptime_option_unwrap()
    test_v_comptime_captures()
    test_v_comptime_method_guards()
    test_v_comptime_method_arity()
    test_v_comptime_method_spread()
    test_v_comptime_metadata()
    test_v_comptime_attribute_guards()
    test_v_reflected_arguments()
    test_constant_initialization()
    test_program_arguments()
    test_voidptr_argument_storage()
    test_inline_fields_and_reference_membership()
    test_union_interface_display()
    test_borrowed_map_result()
    test_constant_array_links()
    test_fixed_matrix_storage()
    test_pointer_inference_and_comparisons()
    test_instrumentation_attributes()
    test_conditional_functions()
    test_noreturn_functions()
    test_source_linker_inputs()
    test_native_object_cache()
    test_header_bridge_cache()
    test_global_array_storage()
    test_scalar_global_storage()
    test_runtime_struct_global_storage()
    test_c_imports()
    test_c_headers()
    test_c_global_initializers()
    test_c_extern_globals_and_renames()
    test_darwin_x64_filesystem_abi()
    test_c_record_storage()
    test_channel_handoff()
    test_c_callbacks()
    test_c_exports()
    test_native_c_helpers()
    test_module_object()
    test_shared_library_runtime()
    if args.v3d:
        test_v3d(args.v3d)
    if args.vroot:
        if sys.platform == "darwin" and (args.vroot[0] / "vlib/db/sqlite").is_dir():
            test_sqlite_bound_values(args.vroot[0])
        suites = [root / "vlib/v/tests" for root in args.vroot]
        for suite in suites:
            if not suite.is_dir():
                parser.error(f"upstream test directory not found: {suite}")
        for name, expected in UPSTREAM.items():
            fixture = next((suite / name for suite in suites if (suite / name).is_file()), None)
            if fixture is None:
                parser.error(f"upstream fixture is missing: {name} (searched {', '.join(map(str, suites))})")
            result = run(CFABRIC, fixture)
            assert result.stdout == expected, f"{fixture}: unexpected stdout {result.stdout!r}"
            print(f"PASS: upstream {fixture}")


if __name__ == "__main__":
    main()
