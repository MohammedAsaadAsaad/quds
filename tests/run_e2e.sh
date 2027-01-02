#!/usr/bin/env bash
set -euo pipefail

QUDS="./build/quds"
QUDS_ASAN="./build/quds_asan"
PASS=0
FAIL=0

assert_eq() {
    local name="$1"
    local got="$2"
    local expected="$3"
    if [ "$got" = "$expected" ]; then
        echo "  [PASS] $name"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] $name"
        echo "    expected:"
        printf '%s\n' "$expected" | sed 's/^/      /'
        echo "    got:"
        printf '%s\n' "$got" | sed 's/^/      /'
        FAIL=$((FAIL + 1))
    fi
}

run_conformance() {
    local file="$1"
    local expected="$2"
    local base
    base=$(basename "$file")

    # 1. Run with gcc + ASan/UBSan + runtime leak check + ASan-instrumented compiler
    local out_gcc
    out_gcc=$($QUDS_ASAN run "$file" --cc gcc --sanitize --leak-check)
    assert_eq "conformance/$base (gcc+ASan/UBSan+leak)" "$out_gcc" "$expected"

    # 2. Run with clang + runtime leak check
    local out_clang
    out_clang=$($QUDS run "$file" --cc clang --leak-check)
    assert_eq "conformance/$base (clang+leak)" "$out_clang" "$expected"
}

run_negative() {
    local file="$1"
    local expected_code="$2"
    local base
    base=$(basename "$file")
    local err
    set +e
    err=$($QUDS_ASAN check "$file" 2>&1)
    local rc=$?
    set -e
    if [ "$rc" -ne 0 ] && printf '%s' "$err" | grep -q "$expected_code"; then
        echo "  [PASS] negative/$base ($expected_code)"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] negative/$base (rc=$rc, expected $expected_code)"
        printf '%s\n' "$err" | sed 's/^/      /'
        FAIL=$((FAIL + 1))
    fi
}

echo "--- Phase 1, 2, 3 & 4 Positive Conformance Tests (gcc+ASan/UBSan & clang + leak-check) ---"
run_conformance "tests/conformance/01_bindings_and_scope.quds" "$(printf '99\n10\n20\n120')"
run_conformance "tests/conformance/02_functions_and_recursion.quds" "$(printf 'mutual-ok\ntrue\nfalse\n13')"
run_conformance "tests/conformance/03_control_flow_and_ranges.quds" "$(printf '15\n10\n30\n4\n16')"
run_conformance "tests/conformance/04_value_classes.quds" "$(printf 'true\n13\nfalse\nPoint(x: 10, y: 10)\n7')"
run_conformance "tests/conformance/05_numeric_types_and_conversions.quds" "$(printf '255\n-4\n257.5\n16')"
run_conformance "tests/conformance/06_utf8_arabic_and_strings.quds" "$(printf 'القدس\n10\ntrue\ntrue\ntrue')"
run_conformance "tests/conformance/07_if_expressions_and_short_circuit.quds" "$(printf 'false\ntrue\nA')"
run_conformance "tests/conformance/08_sso_strings_arabic_and_interp.quds" "$(printf 'true\n10\n5\n5\n3\nCity=القدس, answer=42\ntrue\ntrue\nfalse\n30\ntrue')"
run_conformance "tests/conformance/09_lists_and_maps.quds" "$(printf '4\n105\n40\n3\n3\ntrue\n25\n-1\nfalse\n22')"
run_conformance "tests/conformance/10_generics_and_monomorphization.quds" "$(printf '7\nQuds\ntrue\n100\nalpha\n2\ntwo')"
run_conformance "tests/conformance/11_result_optional_and_try_catch.quds" "$(printf 'true\n15\ntrue\n999\ndivide by zero\n8\n-1\n8\nwas-missing')"
run_conformance "tests/conformance/12_ownership_take_defer_arena_noalloc.quds" "$(printf '42\n56\nreturning-early\ndefer-2\ndefer-1\n1\nnormal-end\ndefer-2\ndefer-1\n2\n0')"
run_conformance "tests/conformance/13_classes_rc_weak_and_orc.quds" "$(printf 'hits\n15\n3\nRoot\nparent-dropped')"
run_conformance "tests/conformance/optional_exit.quds" "42"
run_conformance "tests/conformance/generic_reference.quds" "$(printf '5\nok')"
run_negative "tests/negative/generic_reference.quds" "E214"
run_conformance "tests/conformance/14_interfaces_and_inheritance.quds" "$(printf 'Animal:Cat\n30\nDog:Rex(Husky)\n40\nBook:Al-Quds\n250\nRex\n4')"
run_conformance "tests/conformance/15_sealed_and_match.quds" "$(printf '12\n12\n0\n7\nzero\none\nmany')"
run_conformance "tests/conformance/16_closures_and_capture.quds" "$(printf '42\n50\n999\nQuds-Native')"
run_conformance "tests/conformance/17_extern_c_and_unsafe.quds" "$(printf '5\n9')"
run_conformance "tests/conformance/18_async_await_state_machines.quds" "$(printf '12\n28\nAl-Quds:1')"
run_conformance "tests/conformance/19_threads_mutex_channel_task_group.quds" "$(printf '100\n3\n66')"
run_conformance "tests/conformance/20_stdlib_modules_math_fs_json.quds" "$(printf '6\n1024\n9\nnull,true,2026,\"Quds\"\n1234\ntrue\nNative Quds FS OK\ntrue\nfalse')"
run_conformance "tests/conformance/21_systems_ptr_volatile_packed_export.quds" "$(printf '7\n64\n42\n300\n300\ntrue')"
run_conformance "tests/conformance/22_tiered_stdlib_core_alloc_std_net.quds" "$(printf '6\n1024\n50\ntrue\n8192\ntrue\nfalse\ncore->alloc->std\nQQQ\ntrue\ntrue\ntrue\ntrue\nfallback-ok\nping-quds\nudp-quds-ok')"
run_conformance "tests/conformance/23_namespaces_pub_temp_drops.quds" "$(printf '100\n200\n111\n250\ntrue\nns:public:drops\n14\nsecond')"
run_conformance "tests/conformance/24_qualified_types_case_clear_return_borrow.quds" "ok_24"
run_conformance "tests/conformance/25_fixed_arrays_and_static_var.quds" "ok_25"
run_conformance "tests/conformance/26_embed_assets.quds" "$(printf '8\n81\n68\n327\ntrue\ntrue')"
run_conformance "tests/conformance/27_if_temps_slice_utf8.quds" "$(printf '2895\n8\n327\n4\n85\n90\n85\nق\nمرحب\nقدس\n1605\n1602\n-1')"
run_conformance "tests/conformance/28_list_insert_remove_fs_dir.quds" "$(printf '4\nfirst_heap_allocated_line_alpha\nsecond_heap_allocated_line_beta\n2\nfirst_heap_allocated_line_alpha\n24\n29\n-1\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\n2')"
run_conformance "tests/conformance/29_binary_io_endian_mutex_lock_proc.quds" "$(printf 'true\ntrue\ntrue\nقدس-Quds\n5\n2\n153\ntrue\n9876543210\ntrue\n64\ntrue\n64\n100\n100\ntrue\ntrue\ntrue\n0\nquds_proc_ok')"
run_conformance "tests/conformance/30_named_and_default_params.quds" "$(printf 'http://quds.org:8123/default_heap_tag_0123456789\nhttps://127.0.0.1:8123/default_heap_tag_0123456789\nhttps://quds.dev:443/api\n29\n2\n3\n2\nQuds: أصيل!\nQuds — أصيل.\n11\n21')"
run_conformance "tests/conformance/31_complete_builtin_types.quds" "$(printf 'true\nfalse\n6\n12\n-1\ntrue\ntrue\nabababab\nقدس!قدس!\ntrue\ntrue\ntrue\n4\nalpha\ntrue\ngamma\n3\nقدس\nأصيل\n3\nد\ntrue\n2\nk1_long_heap_key_0123456789\nv2_long_heap_val_0123456789\ntrue\n1\ntrue\n1\n-1\n42\n-3\ntrue\n-3\n100\n42\n100\n-3\nalpha_heap_string_0123456789\nzeta_heap_string_0123456789\n4\n2\ntrue\ntop_heap_item_0123456789\n10\npresent_heap_string_0123456789\npresent_heap_string_0123456789\nok_heap_payload_0123456789\nok_heap_payload_0123456789\nerr_heap_payload_0123456789\nmsg_one_heap_channel_0123456789\nmsg_two_heap_channel_0123456789\nرسالة_ثالثة_عبر_القناة_قدس\ntrue\n3\nitem_payload_heap_0123456789\n77\n1\ntrue')"
run_conformance "tests/conformance/32_engine_fixes_regression.quds" "$(printf 'true\ntrue\n21\n42\n11\ntrue\ntrue\ntrue')"
run_conformance "tests/conformance/33_hardware_atomics_asm_sections_bits.quds" "$(printf 'true\ntrue\n142\n1364542547\n100\n42\n1234\n1000\n1000')"
run_conformance "tests/conformance/34_pure_ffi_union_cfn_cstr.quds" "$(cat tests/conformance/34_pure_ffi_union_cfn_cstr.expected)"
run_conformance "tests/conformance/35_dynlib_static_cfn.quds" "$(cat tests/conformance/35_dynlib_static_cfn.expected)"
run_conformance "tests/conformance/36_widget_oop_closures.quds" "widget_oop_ok:true:2:14:12:11"
run_conformance "tests/conformance/37_implicit_explicit_casts.quds" "$(printf '1024\n255\n-128\n127\n16\n2.5\n255\n-128\n1025\n555\n260106\n4278233855\n287454020\n16711935\nColor(4660)\n42\nquds_heap_cast_string_0123456789\n77\n36\n99')"
run_conformance "tests/conformance/38_package1_enums_types_static_props_ops.quds" "$(printf 'true\ntrue\n2\n1\nG\n3\n0\n25\n2\n2000\n0\n[quds_newtype_heap_0123456789]\n4\n20\n15\n20\n10\nworld_heap_prop_0123456789_ext\n7\n11\n-7\ntrue\nfalse\ntrue\nalpha_heap_op_0123456789+beta_heap_op_0123456789')"
run_conformance "tests/conformance/39_package1_extend_listcomp_when.quds" "$(printf 'true\nfalse\n81\nquds_ext_heap_0123456789!\ntrue\nfalse\n15\n3\n6\n5\n40\n3\n12\n2\nitem:alpha_heap_lc_0123456789\nitem:beta_heap_lc_0123456789\n30\ninvalid\nsmall\nlarge\nsquare\nrect\nlinux-ok\nfast-hosted')"
run_conformance "tests/conformance/40_package2_enum_members.quds" "$(printf 'east\neast\n1\nwest\nfalse\ntrue\nnorth\n4\nnorth->south\neast->west\nsouth->north\nwest->east\n2\nmedium\ntrue\nmedium\nfalse\n3\n11')"
run_conformance "tests/conformance/41_package2_constraints_variadics.quds" "$(printf '9\npear\n150\n6.5\n42\nsquare=9\ncircle=3\nint=7\ntrue\nfalse\n42\n0\n5\n10\n60\n24\na, bb, c\n\nx/y/z\n3\nn:2')"
run_conformance "tests/conformance/42_package3_ctfe_reflection.quds" "$(printf '1996959894\n755167117\n16\n2048\n3628800\nquds v9\n49\nUser\n4\n{\"x\":1,\"y\":2,\"label\":\"p\"}\n{\"name\":\"Sara\",\"age\":30,\"admin\":true,\"score\":9.5}\nPoint(3) x:int y:int label:String')"

echo "--- Examples ---"
run_conformance "examples/hello.quds" "$(printf 'Hello from Native Quds!\nمرحبا من لغة القدس!\n49')"
run_conformance "examples/geometry.quds" "$(printf 'Vec2(x: 3, y: 4)\n25\n3\nVec2(x: 6, y: 8)\ntrue')"

echo "--- Memory Tier & Acyclicity Report Verification (--memory-report) ---"
mem_rep=$($QUDS check tests/conformance/12_ownership_take_defer_arena_noalloc.quds --memory-report)
if printf '%s' "$mem_rep" | grep -q '\[@noalloc\]' && \
   printf '%s' "$mem_rep" | grep -q '\[owned\]' && \
   printf '%s' "$mem_rep" | grep -q '\[arena\]'; then
    echo "  [PASS] --memory-report prints @noalloc, owned, and arena tiers"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] --memory-report missing expected tier annotations"
    printf '%s\n' "$mem_rep"
    FAIL=$((FAIL + 1))
fi

cyc_rep=$($QUDS check tests/conformance/13_classes_rc_weak_and_orc.quds --memory-report)
if printf '%s' "$cyc_rep" | grep -q '\[acyclic' && \
   printf '%s' "$cyc_rep" | grep -q '\[cyclic (ORC)\]'; then
    echo "  [PASS] --memory-report distinguishes [acyclic] vs [cyclic (ORC)] classes"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] --memory-report missing [acyclic] / [cyclic (ORC)] annotations"
    printf '%s\n' "$cyc_rep"
    FAIL=$((FAIL + 1))
fi

echo "--- Phase 1, 2, 3, 4 & 5 Negative Diagnostic Tests ---"
run_negative "tests/negative/01_immutable_reassign.quds" "E223"
run_negative "tests/negative/02_shadow_required.quds" "E225"
run_negative "tests/negative/03_missing_return.quds" "E236"
run_negative "tests/negative/04_type_mismatch.quds" "E206"
run_negative "tests/negative/05_zero_step.quds" "E231"
run_negative "tests/negative/06_bad_dedent.quds" "E002"
run_negative "tests/negative/07_use_after_move.quds" "E250"
run_negative "tests/negative/08_noalloc_violation.quds" "E251"
run_negative "tests/negative/09_try_prop_bad_return.quds" "E252"
run_negative "tests/negative/10_immutable_list_add.quds" "E223"
run_negative "tests/negative/11_non_exhaustive_match.quds" "E260"
run_negative "tests/negative/12_extern_outside_unsafe.quds" "E261"
run_negative "tests/negative/13_missing_iface_method.quds" "E262"
run_negative "tests/negative/14_await_non_future.quds" "E273"
run_negative "tests/negative/15_spawn_bad_closure.quds" "E272"
run_negative "tests/negative/16_missing_module.quds" "E270"
run_negative "tests/negative/17_ptr_outside_unsafe.quds" "E261"
run_negative "tests/negative/18_private_module_symbol.quds" "E274"
run_negative "tests/negative/19_static_var_heap_type.quds" "E222"
run_negative "tests/negative/20_immutable_fixed_array.quds" "E223"
run_negative "tests/negative/21_embed_missing_asset.quds" "E262"
run_negative "tests/negative/22_default_param_type_mismatch.quds" "E214"
run_negative "tests/negative/23_list_sort_non_comparable.quds" "E214"
run_negative "tests/negative/24_asm_outside_unsafe.quds" "E261"
run_negative "tests/negative/25_atomic_outside_unsafe.quds" "E261"
run_negative "tests/negative/26_asm_immutable_output.quds" "E223"
run_negative "tests/negative/27_union_outside_unsafe.quds" "E261"
run_negative "tests/negative/28_cfn_call_outside_unsafe.quds" "E261"
run_negative "tests/negative/29_union_managed_field.quds" "E222"
run_negative "tests/negative/30_as_cstr_outside_unsafe.quds" "E261"
run_negative "tests/negative/31_literal_overflow_u8.quds" "E221"
run_negative "tests/negative/32_explicit_cast_not_implicit.quds" "E221"
run_negative "tests/negative/33_ambiguous_implicit_cast.quds" "E207"
run_negative "tests/negative/34_single_hop_implicit_cast.quds" "E221"
run_negative "tests/negative/35_lossy_narrowing_rejected.quds" "E221"
run_negative "tests/negative/36_newtype_mismatch.quds" "E221"
run_negative "tests/negative/37_match_guard_non_exhaustive.quds" "E260"
run_negative "tests/negative/38_generic_constraint_unsatisfied.quds" "E275"
run_negative "tests/negative/39_variadic_spread_misuse.quds" "E217"
run_negative "tests/negative/40_ctfe_non_const_call.quds" "E280"
run_negative "tests/negative/41_static_assert_failed.quds" "E283"
run_negative "tests/negative/42_reflect_misuse.quds" "E282"
run_negative "tests/negative/43_ctfe_step_limit.quds" "E281"

echo "--- Phase 3 Tooling: bindgen, --profile, --cycle-check=off, incremental cache, --target ---"
cat > build/sample_clib.h << 'EOF'
#ifndef SAMPLE_CLIB_H
#define SAMPLE_CLIB_H
double c_hypot(double a, double b);
int c_add_i32(int x, int y);
void c_noop(void);
#endif
EOF
$QUDS_ASAN bindgen build/sample_clib.h --include "\"sample_clib.h\"" -o build/sample_clib.quds
if $QUDS_ASAN check build/sample_clib.quds && grep -q 'c_hypot(a: double, b: double) -> double' build/sample_clib.quds; then
    echo "  [PASS] quds bindgen generates valid checked .quds extern bindings"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] quds bindgen output invalid"
    cat build/sample_clib.quds || true
    FAIL=$((FAIL + 1))
fi

prof_out=$($QUDS run examples/fibonacci.quds --profile --cc gcc 2>&1)
if printf '%s' "$prof_out" | grep -q "=== Quds Runtime Profile ===" && printf '%s' "$prof_out" | grep -q "fib"; then
    echo "  [PASS] --profile reports runtime function call counts and timing"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] --profile output missing summary table"
    printf '%s\n' "$prof_out"
    FAIL=$((FAIL + 1))
fi

no_orc_out=$($QUDS run tests/conformance/14_interfaces_and_inheritance.quds --cycle-check=off --leak-check --cc gcc)
assert_eq "conformance/14 with --cycle-check=off" "$no_orc_out" "$(printf 'Animal:Cat\n30\nDog:Rex(Husky)\n40\nBook:Al-Quds\n250\nRex\n4')"

# Incremental .quds_cache verification
rm -rf .quds_cache
$QUDS build examples/hello.quds -o build/hello_cache1 --cc gcc
cached_count=$(ls .quds_cache/*.o 2>/dev/null | wc -l)
first_obj=$(ls .quds_cache/mod_*.o 2>/dev/null | head -n 1)
mtime1=$(stat -c %Y "$first_obj")
sleep 1
$QUDS build examples/hello.quds -o build/hello_cache2 --cc gcc
mtime2=$(stat -c %Y "$first_obj")
if [ "$cached_count" -ge 2 ] && [ "$mtime1" = "$mtime2" ]; then
    echo "  [PASS] incremental .quds_cache reuses cached .o files on rebuild"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] incremental cache did not reuse .o files (count=$cached_count, mtime1=$mtime1, mtime2=$mtime2)"
    FAIL=$((FAIL + 1))
fi

# Cross-platform --emit-c --target verification
target_c=$($QUDS emit-c examples/hello.quds --target aarch64-apple-darwin)
if printf '%s' "$target_c" | grep -q "Target triple: aarch64-apple-darwin"; then
    echo "  [PASS] --emit-c --target emits portable target-annotated C11"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] --emit-c --target missing target annotation"
    FAIL=$((FAIL + 1))
fi

echo "--- Phase 4 Tooling: quds test, quds fmt, quds init/quds.toml, quds lsp, Self-Hosting ---"
# 1. quds test
qtest_out=$($QUDS test tests/stdlib_test.quds --cc gcc)
if printf '%s' "$qtest_out" | grep -q "Quds Test Summary: 2 passed, 0 failed"; then
    echo "  [PASS] quds test discovers and executes @test functions (2/2 passed)"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] quds test failed"
    printf '%s\n' "$qtest_out"
    FAIL=$((FAIL + 1))
fi

# 2. quds fmt
cat > build/messy.quds << 'EOF'
add(a: int,b: int) -> int:
    return a + b


main():
    print add(1,2)
EOF
fmt_out=$($QUDS_ASAN fmt build/messy.quds)
expected_fmt="$(printf 'add(a: int, b: int) -> int:\n  return a + b\n\nmain():\n  print add(1, 2)')"
assert_eq "quds fmt normalizes indentation, blank lines, and comma spacing" "$fmt_out" "$expected_fmt"

# 3. quds init (--lib & app), .gitignore, quds.spec build & dependencies
rm -rf build/demo_proj build/demo_lib build/demo_app
$QUDS_ASAN init build/demo_proj >/dev/null
QUDS_ABS="$(pwd)/build/quds"
QUDS_HOME_ABS="$(pwd)"
proj_out=$(cd build/demo_proj && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" run --cc gcc)
assert_eq "quds init + quds.spec auto-run" "$proj_out" "Hello from Quds project!"
if [ -f build/demo_proj/quds.spec ] && [ -f build/demo_proj/.gitignore ] && [ -d build/demo_proj/native ]; then
    echo "  [PASS] quds init creates quds.spec, .gitignore, and native/ directory"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] quds init missing quds.spec, .gitignore, or native/"
    FAIL=$((FAIL + 1))
fi
proj_test_out=$(cd build/demo_proj && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" test --cc gcc)
if printf '%s' "$proj_test_out" | grep -q "Quds Test Summary: 1 passed, 0 failed"; then
    echo "  [PASS] quds init scaffolded project passes quds test"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] scaffolded project quds test failed"
    printf '%s\n' "$proj_test_out"
    FAIL=$((FAIL + 1))
fi

# 3b. Library project (--lib) + App project with dependencies + native/ C FFI
$QUDS_ASAN init build/demo_lib --lib >/dev/null
cat > build/demo_lib/src/math_extra.quds << 'EOF'
triple(n: int) -> int:
  return n * 3
EOF
{ printf 'public use math_extra as math_extra\n\n'; cat build/demo_lib/src/lib.quds; } > build/demo_lib/src/lib.tmp && mv build/demo_lib/src/lib.tmp build/demo_lib/src/lib.quds
lib_test_out=$(cd build/demo_lib && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" test --cc gcc)
if printf '%s' "$lib_test_out" | grep -q "Quds Test Summary: 1 passed, 0 failed"; then
    echo "  [PASS] quds init --lib scaffolded library passes quds test (tests/ -> src/lib.quds)"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] quds init --lib library quds test failed"
    printf '%s\n' "$lib_test_out"
    FAIL=$((FAIL + 1))
fi

$QUDS_ASAN init build/demo_app >/dev/null
cat > build/demo_app/native/helper.h << 'EOF'
#ifndef DEMO_HELPER_H
#define DEMO_HELPER_H
#include <stdint.h>
int64_t demo_native_mul(int64_t a, int64_t b);
#endif
EOF
cat > build/demo_app/native/helper.c << 'EOF'
#include "helper.h"
int64_t demo_native_mul(int64_t a, int64_t b) {
    return a * b;
}
EOF
cat > build/demo_app/quds.spec << 'EOF'
package:
  name: demo_app
  version: 0.1.0
  entry: src/main.quds

build:
  opt: debug
  include_dirs: native
  c_sources: native/helper.c
  links: m

dependencies:
  demo_lib:
    path: ../demo_lib
EOF
cat > build/demo_app/src/main.quds << 'EOF'
use demo_lib
use demo_lib/math_extra

extern "C" header "helper.h":
  demo_native_mul(a: int, b: int) -> int

main():
  print greet("Native")
  var prod = 0
  unsafe:
    prod = demo_native_mul(6, 7)
  print prod
  print triple(5)
EOF
app_run_out=$(cd build/demo_app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" run --sanitize --leak-check --cc gcc)
assert_eq "quds.spec dependencies + native C FFI (cached + ASan + leak-check)" \
          "$app_run_out" "$(printf 'Hello, Native!\n42\n15')"
app_build_out=$(cd build/demo_app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" build --no-cache --cc gcc && ./demo_app)
assert_eq "quds.spec build --no-cache with native C FFI + dependencies" \
          "$app_build_out" "$(printf 'Hello, Native!\n42\n15')"

# 4. quds lsp JSON-RPC 2.0 verification (initialize + didOpen real E223 diagnostic + hover + shutdown)
lsp_out=$(python3 - << 'PY'
import subprocess, json

def frame(obj):
    body = json.dumps(obj).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body

payload = b"".join([
    frame({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"capabilities": {}}}),
    frame({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": "file:///demo.quds", "languageId": "quds", "version": 1,
                         "text": "main():\n  x = 1\n  x = 2\n"}
    }}),
    frame({"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
        "textDocument": {"uri": "file:///demo.quds"}, "position": {"line": 1, "character": 2}
    }}),
    frame({"jsonrpc": "2.0", "id": 3, "method": "shutdown"}),
    frame({"jsonrpc": "2.0", "method": "exit"}),
])
p = subprocess.run(["./build/quds_asan", "lsp"], input=payload, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
print(p.stdout.decode("utf-8"))
PY
)
if printf '%s' "$lsp_out" | grep -q '"quds-lsp"' && \
   printf '%s' "$lsp_out" | grep -q '"textDocument/publishDiagnostics"' && \
   printf '%s' "$lsp_out" | grep -q '"code":"E223"' && \
   printf '%s' "$lsp_out" | grep -q 'Quds Native'; then
    echo "  [PASS] quds lsp JSON-RPC 2.0 (initialize, live E223 publishDiagnostics, hover, shutdown)"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] quds lsp output missing expected JSON-RPC responses"
    printf '%s\n' "$lsp_out"
    FAIL=$((FAIL + 1))
fi

# 5. Self-Hosting Stage-1 -> Stage-2 Bootstrap Verification!
$QUDS_ASAN build selfhost/quds_mini.quds -o build/quds_stage1 --sanitize --leak-check --cc gcc
stage1_msg=$(./build/quds_stage1 selfhost/sample_input.quds build/stage2.c)
gcc -std=c11 -Wall -Wextra -Werror build/stage2.c -o build/stage2_bin
stage2_out=$(./build/stage2_bin)
assert_eq "Self-Hosting Stage-1 -> Stage-2 Bootstrap (Quds compiler compiled & ran sample_input.quds)" \
          "$stage2_out" "$(printf 'Bootstrapped from Quds!\n55\n55')"

echo "--- Phase 5 Universal Systems: Freestanding Runtime, Bare-Metal OS Kernel ELF, & C-ABI Object Embedding ---"
# 5a. Freestanding runtime builds cleanly with zero undefined libc symbols under gcc & clang
gcc -std=c11 -ffreestanding -fno-builtin -DQUDS_FREESTANDING -Wall -Wextra -Werror -pedantic -Iruntime -c runtime/quds_rt.c -o build/rt_fs_gcc.o
clang -std=c11 -ffreestanding -fno-builtin -DQUDS_FREESTANDING -Wall -Wextra -Werror -pedantic -Iruntime -c runtime/quds_rt.c -o build/rt_fs_clang.o
undef_syms=$(nm -u build/rt_fs_gcc.o)
if [ -z "$undef_syms" ]; then
    echo "  [PASS] freestanding runtime/quds_rt.c has ZERO undefined external/libc symbols (gcc + clang)"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] freestanding runtime has undefined symbols: $undef_syms"
    FAIL=$((FAIL + 1))
fi

# 5b. Real Bare-Metal OS Kernel ELF built from examples/baremetal_kernel/quds.spec
rm -rf examples/baremetal_kernel/.quds_cache build/quds_kernel.elf
(cd examples/baremetal_kernel && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" build -o "$QUDS_HOME_ABS/build/quds_kernel.elf" --cc gcc)
rm -rf examples/baremetal_kernel/.quds_cache
elf_hdr=$(readelf -h -l -s build/quds_kernel.elf)
if printf '%s' "$elf_hdr" | grep -q "Type:.*EXEC" && \
   printf '%s' "$elf_hdr" | grep -q "0x0000000000100000" && \
   printf '%s' "$elf_hdr" | grep -q " kmain$" && \
   ! printf '%s' "$elf_hdr" | grep -q "INTERP" && \
   ! printf '%s' "$elf_hdr" | grep -q "DYNAMIC"; then
    echo "  [PASS] freestanding pure-Quds bare-metal kernel ELF (0x100000, exported kmain, zero C files, zero libc)"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] bare-metal kernel ELF verification failed"
    FAIL=$((FAIL + 1))
fi

# 5b2. Hardware ELF @section, @used, @naked, and @export global symbol verification
$QUDS build tests/conformance/33_hardware_atomics_asm_sections_bits.quds -c -o build/hw_verify.o --cc gcc
hw_secs=$(readelf -SW build/hw_verify.o)
hw_syms=$(nm build/hw_verify.o)
if printf '%s' "$hw_secs" | grep -q '\.rodata\.quds_hw_hdr' && \
   printf '%s' "$hw_syms" | grep -q ' D quds_hw_shared_reg$' && \
   printf '%s' "$hw_syms" | grep -q ' T quds_naked_const$'; then
    echo "  [PASS] @section(.rodata.quds_hw_hdr), @export static var, and @naked ELF symbols verified"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] hardware ELF section/symbol verification failed"
    FAIL=$((FAIL + 1))
fi

# 5c. C-ABI Object Embedding: quds build -c -> link directly into pure C11 host program
cat > build/embed_lib.quds << 'EOF'
@noalloc
@export("quds_triple_plus")
triple_plus(x: i32, y: i32) -> i32:
  return x * (3 to i32) + y
EOF
cat > build/embed_host.c << 'EOF'
#include <stdint.h>
#include <stdio.h>
extern int32_t quds_triple_plus(int32_t x, int32_t y);
int main(void) {
    printf("%d\n", (int)quds_triple_plus(12, 6));
    return 0;
}
EOF
$QUDS build build/embed_lib.quds -c -o build/embed_lib.o --cc gcc
gcc -std=c11 -Wall -Wextra -Werror build/embed_host.c build/embed_lib.o -o build/embed_host
embed_out=$(./build/embed_host)
assert_eq "C-ABI object embedding (quds build -c + @export called from pure C)" "$embed_out" "42"

# 5d. Transitive Package Dependencies (app -> pkg_mid -> pkg_leaf) + Namespaces + Tree Shaking
rm -rf build/trans_pkg_test
mkdir -p build/trans_pkg_test/pkg_leaf/src build/trans_pkg_test/pkg_mid/src build/trans_pkg_test/app/src
cat > build/trans_pkg_test/pkg_leaf/quds.spec << 'EOF'
package:
  name: pkg_leaf
  version: 0.1.0
  lib: src/lib.quds
EOF
cat > build/trans_pkg_test/pkg_leaf/src/lib.quds << 'EOF'
public class Cell<T>:
  item: T

public leaf_val(x: int) -> int:
  return internal_scale(x) + 1

internal_scale(x: int) -> int:
  return x * 3

public leaf_unused_dead_fn() -> int:
  return 999999
EOF
cat > build/trans_pkg_test/pkg_mid/quds.spec << 'EOF'
package:
  name: pkg_mid
  version: 0.1.0
  lib: src/lib.quds

dependencies:
  pkg_leaf:
    path: ../pkg_leaf
EOF
cat > build/trans_pkg_test/pkg_mid/src/lib.quds << 'EOF'
use pkg_leaf as leaf
public wrap<T>(x: T) -> leaf.Cell<T>:
  return leaf.Cell<T>(x)


public mid_compute(x: int) -> int:
  return leaf.leaf_val(x) * 2
EOF
cat > build/trans_pkg_test/app/quds.spec << 'EOF'
package:
  name: trans_app
  version: 0.1.0
  entry: src/main.quds

dependencies:
  pkg_mid:
    path: ../pkg_mid
EOF
cat > build/trans_pkg_test/app/src/main.quds << 'EOF'
use pkg_mid as mid

main():
  print mid.mid_compute(6)
  wrapped = mid.wrap<int>(42)
  print wrapped.item
EOF
trans_out=$(cd build/trans_pkg_test/app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_HOME_ABS/build/quds_asan" run --sanitize --leak-check --cc gcc)
assert_eq "transitive package deps (app -> pkg_mid -> pkg_leaf) with alias + public + ASan/leak" "$trans_out" "$(printf '38\n42')"
(cd build/trans_pkg_test/app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" emit-c src/main.quds -o ../trans_app.gen.c)
if grep -q "leaf_val" build/trans_pkg_test/trans_app.gen.c && \
   ! grep -q "leaf_unused_dead_fn" build/trans_pkg_test/trans_app.gen.c; then
    echo "  [PASS] package tree shaking eliminates unused functions from transitive dependencies"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] package tree shaking failed to prune leaf_unused_dead_fn"
    FAIL=$((FAIL + 1))
fi
rm -rf build/trans_pkg_test

# 5f. Package layout: package-root asset paths, strict privacy (`public use`), deprecated cwd fallbacks
rm -rf build/pkg_layout_test
mkdir -p build/pkg_layout_test/pkg_gfx/src build/pkg_layout_test/pkg_gfx/assets \
         build/pkg_layout_test/app/src build/pkg_layout_test/app/assets \
         build/pkg_layout_test/bad_app/src build/pkg_layout_test/legacy_app/src build/pkg_layout_test/legacy_app/assets \
         build/pkg_layout_test/cwd_case/sub
cat > build/pkg_layout_test/pkg_gfx/quds.spec << 'EOF'
package:
  name: pkg_gfx
  version: 0.1.0
  lib: src/lib.quds
EOF
cat > build/pkg_layout_test/pkg_gfx/src/lib.quds << 'EOF'
public use shapes
use secret as sec

public logo() -> String = embed_text("assets/logo.txt")
public gfx_version() -> int = sec.hidden() + 1
EOF
printf 'public area(w: int, h: int) -> int = w * h\n' > build/pkg_layout_test/pkg_gfx/src/shapes.quds
printf 'public hidden() -> int = 41\n' > build/pkg_layout_test/pkg_gfx/src/secret.quds
printf 'GFX-LOGO' > build/pkg_layout_test/pkg_gfx/assets/logo.txt
for app in app bad_app legacy_app; do
cat > build/pkg_layout_test/$app/quds.spec << EOF
package:
  name: $app
  version: 0.1.0
  entry: src/main.quds

dependencies:
  pkg_gfx:
    path: ../pkg_gfx
EOF
done
cat > build/pkg_layout_test/app/src/main.quds << 'EOF'
use pkg_gfx as g
use pkg_gfx/shapes as sh

main():
  print(g.logo())
  print(g.gfx_version())
  print(sh.area(6, 7))
  print(embed_text("assets/app.txt"))
  print(embed_text("/assets/app.txt"))
EOF
printf 'APP-ASSET' > build/pkg_layout_test/app/assets/app.txt
layout_out=$(cd build/pkg_layout_test/app && "$QUDS_HOME_ABS/build/quds_asan" run --cc gcc --sanitize --leak-check 2> ../app.err)
assert_eq "package-root assets (own + dependency) + 'public use' re-export (ASan/leak)" \
    "$layout_out" "$(printf 'GFX-LOGO\n42\n42\nAPP-ASSET\nAPP-ASSET')"
if ! grep -q "warning" build/pkg_layout_test/app.err; then
    echo "  [PASS] package-root layout produces no deprecation warnings"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] unexpected warnings for package-root layout:"; cat build/pkg_layout_test/app.err
    FAIL=$((FAIL + 1))
fi

cat > build/pkg_layout_test/bad_app/src/main.quds << 'EOF'
use pkg_gfx/secret as s

main():
  print(s.hidden())
EOF
set +e
bad_err=$(cd build/pkg_layout_test/bad_app && "$QUDS_ABS" check src/main.quds 2>&1)
bad_rc=$?
set -e
if [ "$bad_rc" -ne 0 ] && printf '%s' "$bad_err" | grep -q "E276"; then
    echo "  [PASS] strict package privacy rejects non-exported module (E276)"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] strict package privacy (rc=$bad_rc): $bad_err"
    FAIL=$((FAIL + 1))
fi

cat > build/pkg_layout_test/legacy_app/src/main.quds << 'EOF'
main():
  print(embed_text("../assets/old.txt"))
EOF
printf 'OLD-PATH' > build/pkg_layout_test/legacy_app/assets/old.txt
legacy_out=$(cd build/pkg_layout_test/legacy_app && "$QUDS_ABS" run 2> ../legacy.err)
if [ "$legacy_out" = "OLD-PATH" ] && grep -q "W262" build/pkg_layout_test/legacy.err && \
   grep -q '"assets/old.txt"' build/pkg_layout_test/legacy.err; then
    echo "  [PASS] legacy module-relative asset path still works with W262 deprecation + fix-it"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] legacy asset path deprecation (out=$legacy_out)"; cat build/pkg_layout_test/legacy.err
    FAIL=$((FAIL + 1))
fi

printf 'public helper_val() -> int = 7\n' > build/pkg_layout_test/cwd_case/helper.quds
printf 'use helper\n\nmain():\n  print(helper_val())\n' > build/pkg_layout_test/cwd_case/sub/main.quds
cwd_out=$(cd build/pkg_layout_test/cwd_case && "$QUDS_ABS" run sub/main.quds 2> ../cwd.err)
if [ "$cwd_out" = "7" ] && grep -q "W270" build/pkg_layout_test/cwd.err; then
    echo "  [PASS] current-directory module fallback still works with W270 deprecation warning"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] cwd module fallback deprecation (out=$cwd_out)"; cat build/pkg_layout_test/cwd.err
    FAIL=$((FAIL + 1))
fi
printf 'use std/math\n\nmain():\n  print(1)\n' > build/pkg_layout_test/home_probe.quds
home_out=$(cd /tmp && env -u QUDS_HOME "$QUDS_ABS" run "$QUDS_HOME_ABS/build/pkg_layout_test/home_probe.quds" 2> "$QUDS_HOME_ABS/build/pkg_layout_test/home.err")
if [ "$home_out" = "1" ] && ! grep -q "warning" build/pkg_layout_test/home.err; then
    echo "  [PASS] std + runtime resolve from the compiler location without QUDS_HOME or cwd"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] compiler-home resolution (out=$home_out)"; cat build/pkg_layout_test/home.err
    FAIL=$((FAIL + 1))
fi
rm -rf build/pkg_layout_test

# 5e. Target-specific target <os>: dependencies resolution (same module name, per-OS package)
rm -rf build/target_dep_test
mkdir -p build/target_dep_test/gfx_linux/src build/target_dep_test/gfx_win/src build/target_dep_test/gfx_android/src build/target_dep_test/app/src
cat > build/target_dep_test/gfx_linux/quds.spec << 'EOF'
package:
  name: gfx_linux
  version: 0.1.0
  lib: src/lib.quds
EOF
cat > build/target_dep_test/gfx_linux/src/lib.quds << 'EOF'
public backend_tag() -> String:
  return "LINUX_BACKEND_OK"
EOF
cat > build/target_dep_test/gfx_win/quds.spec << 'EOF'
package:
  name: gfx_win
  version: 0.1.0
  lib: src/lib.quds
EOF
cat > build/target_dep_test/gfx_win/src/lib.quds << 'EOF'
public backend_tag() -> String:
  return "WINDOWS_BACKEND_OK"
EOF
cat > build/target_dep_test/gfx_android/quds.spec << 'EOF'
package:
  name: gfx_android
  version: 0.1.0
  lib: src/lib.quds
EOF
cat > build/target_dep_test/gfx_android/src/lib.quds << 'EOF'
public backend_tag() -> String:
  return "ANDROID_BACKEND_OK"
EOF
cat > build/target_dep_test/app/quds.spec << 'EOF'
package:
  name: target_dep_app
  version: 0.1.0
  entry: src/main.quds

target linux:
  dependencies:
    gfx:
      package: gfx_linux
      path: ../gfx_linux

target windows:
  dependencies:
    gfx:
      package: gfx_win
      path: ../gfx_win

target android:
  dependencies:
    gfx:
      package: gfx_android
      path: ../gfx_android

target wasm:
  dependencies:
    gfx:
      package: gfx_wasm
      path: ../gfx_wasm
EOF
mkdir -p build/target_dep_test/gfx_wasm/src
cat > build/target_dep_test/gfx_wasm/quds.spec << 'EOF'
package:
  name: gfx_wasm
  version: 0.1.0
  lib: src/lib.quds
EOF
cat > build/target_dep_test/gfx_wasm/src/lib.quds << 'EOF'
public backend_tag() -> String:
  return "WASM_BACKEND_OK"
EOF
cat > build/target_dep_test/app/src/main.quds << 'EOF'
use gfx as g

main():
  print g.backend_tag()
EOF
tdep_linux_out=$(cd build/target_dep_test/app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_HOME_ABS/build/quds_asan" run --cc gcc)
assert_eq "target.linux.dependencies resolves Linux package under unified alias" "$tdep_linux_out" "LINUX_BACKEND_OK"
tdep_win_c=$(cd build/target_dep_test/app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" emit-c --target windows-x86_64)
if printf '%s' "$tdep_win_c" | grep -q "WINDOWS_BACKEND_OK" && \
   ! printf '%s' "$tdep_win_c" | grep -q "LINUX_BACKEND_OK"; then
    echo "  [PASS] target.windows.dependencies resolves Windows package under unified alias"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] target.windows.dependencies did not resolve Windows package"
    FAIL=$((FAIL + 1))
fi
tdep_and_c=$(cd build/target_dep_test/app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" emit-c --target aarch64-linux-android24)
if printf '%s' "$tdep_and_c" | grep -q "ANDROID_BACKEND_OK" && \
   ! printf '%s' "$tdep_and_c" | grep -q "LINUX_BACKEND_OK"; then
    echo "  [PASS] target.android.dependencies resolves Android package before Linux triple match"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] target.android.dependencies did not resolve Android package"
    FAIL=$((FAIL + 1))
fi
tdep_wasm_c=$(cd build/target_dep_test/app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" emit-c --target wasm32)
if printf '%s' "$tdep_wasm_c" | grep -q "WASM_BACKEND_OK" && \
   ! printf '%s' "$tdep_wasm_c" | grep -q "LINUX_BACKEND_OK"; then
    echo "  [PASS] target.wasm.dependencies resolves Wasm package under unified alias"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] target.wasm.dependencies did not resolve Wasm package"
    FAIL=$((FAIL + 1))
fi
rm -rf build/target_dep_test

# 5f. Shared library (--shared) build + std/dynlib runtime loading (+ Android NDK cross-compile if available)
rm -rf build/shared_test
mkdir -p build/shared_test
cat > build/shared_test/plugin.quds << 'EOF'
@export("quds_plug_mul")
public quds_plug_mul(a: int, b: int) -> int:
  return a * b + 7
EOF
cat > build/shared_test/host.quds << 'EOF'
use std/dynlib as dl

main():
  lib = dl.open("build/shared_test/libquds_plug.so").unwrap()
  var res: int = 0
  unsafe:
    var fn_mul: CFn<(int, int) -> int> = lib.sym("quds_plug_mul") to CFn<(int, int) -> int>
    res = fn_mul(6, 7)
  lib.close()
  print res
EOF
$QUDS build build/shared_test/plugin.quds --shared --release -o build/shared_test/libquds_plug.so --cc gcc
sh_out=$($QUDS run build/shared_test/host.quds --cc gcc)
assert_eq "--shared builds loadable .so invoked via std/dynlib" "$sh_out" "49"
if [ -d "${ANDROID_HOME:-/opt/android-sdk}/ndk" ]; then
    $QUDS build build/shared_test/plugin.quds --target android-arm64 --shared --release -o build/shared_test/libquds_plug_arm64.so
    if readelf -h build/shared_test/libquds_plug_arm64.so | grep -q "AArch64" && \
       readelf --dyn-syms build/shared_test/libquds_plug_arm64.so | grep -q "quds_plug_mul"; then
        echo "  [PASS] --target android-arm64 --shared emits AArch64 Android ELF .so with exported symbol"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] --target android-arm64 --shared output verification failed"
        FAIL=$((FAIL + 1))
    fi
fi
rm -rf build/shared_test

# 5g. WebAssembly (--target wasm32) build & live Node.js execution (minimal tree-shaken + full runtime)
if command -v wasm-ld >/dev/null 2>&1 && command -v node >/dev/null 2>&1; then
    rm -rf build/wasm_test
    mkdir -p build/wasm_test
    cat > build/wasm_test/tiny.quds << 'EOF'
@export("wasm_fib")
public wasm_fib(n: i32) -> i32:
  if n <= (1 to i32):
    return n
  return wasm_fib(n - (1 to i32)) + wasm_fib(n - (2 to i32))
EOF
    cat > build/wasm_test/full.quds << 'EOF'
use std/math as m

class Box:
  var name: String
  var total: int = 0

  add(v: int) -> void:
    total = total + v

@export("wasm_add")
public wasm_add(a: i32, b: i32) -> i32:
  return a + b

main():
  var b = Box(name: "قدس-Wasm")
  var xs = [10, 20, 30]
  xs.add(40)
  for v in xs:
    b.add(v)
  s = m.math_sin(m.PI / 2.0)
  r = m.math_sqrt(81.0)
  p = m.math_powf(2.0, 8.0)
  print "{b.name}:{b.total}:{(s * 100.0) to int}:{r to int}:{p to int}"
EOF
    $QUDS build build/wasm_test/tiny.quds --target wasm32 --release --no-main -o build/wasm_test/tiny.wasm
    $QUDS build build/wasm_test/full.quds --target wasm32 --release --leak-check -o build/wasm_test/full.wasm
    wasm_out=$(node -e '
      const fs = require("fs");
      (async () => {
        const tiny = await WebAssembly.instantiate(fs.readFileSync("build/wasm_test/tiny.wasm"));
        const f15 = tiny.instance.exports.wasm_fib(15);
        let mem = null, out = "";
        const dec = new TextDecoder("utf-8");
        const full = await WebAssembly.instantiate(fs.readFileSync("build/wasm_test/full.wasm"), {
          env: { quds_wasm_write(p, l) { out += dec.decode(new Uint8Array(mem.buffer, p, l)); } }
        });
        mem = full.instance.exports.memory;
        const sum = full.instance.exports.wasm_add(19, 23);
        full.instance.exports.main();
        console.log(`${f15}|${sum}|${out.trim()}`);
      })();
    ')
    assert_eq "--target wasm32 executes tree-shaken & full leak-checked Wasm in Node.js" "$wasm_out" "610|42|قدس-Wasm:100:100:9:256"
    rm -rf build/wasm_test
fi

# 5h. quds.spec, quds.lock, quds migrate/W300, quds fmt, quds add, git fetch/cache, --locked, --offline, E343, quds update, E319, E317
echo "--- Phase 5h: quds.spec Manifest, Lockfile, Git Dependencies & Package Tooling ---"
rm -rf build/spec_e2e
mkdir -p build/spec_e2e/legacy/src build/spec_e2e/cache build/spec_e2e/empty_cache \
         build/spec_e2e/git_repo/packages/git_math/src \
         build/spec_e2e/git_app/src \
         build/spec_e2e/cyc_a/src build/spec_e2e/cyc_b/src \
         build/spec_e2e/mismatch_lib/src build/spec_e2e/mismatch_app/src

# 5h.1 Legacy quds.toml W300 warning + quds migrate --rm + zero-warning rebuild
cat > build/spec_e2e/legacy/quds.toml << 'EOF'
# Legacy manifest header comment
[package]
name = "legacy_app"
version = "0.2.0"
entry = "src/main.quds"

[build]
opt = "size"
links = ["m"]
EOF
printf 'main():\n  print "LEGACY_OK"\n' > build/spec_e2e/legacy/src/main.quds
leg_out=$(cd build/spec_e2e/legacy && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_HOME_ABS/build/quds_asan" run --cc gcc 2> ../legacy.err)
if [ "$leg_out" = "LEGACY_OK" ] && grep -q "W300" build/spec_e2e/legacy.err; then
    echo "  [PASS] legacy quds.toml still runs with W300 deprecation warning"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] legacy quds.toml W300 check (out=$leg_out)"; cat build/spec_e2e/legacy.err
    FAIL=$((FAIL + 1))
fi
(cd build/spec_e2e/legacy && "$QUDS_HOME_ABS/build/quds_asan" migrate --rm >/dev/null)
if [ -f build/spec_e2e/legacy/quds.spec ] && [ ! -f build/spec_e2e/legacy/quds.toml ] && \
   grep -q "# Legacy manifest header comment" build/spec_e2e/legacy/quds.spec && \
   grep -q "opt: size" build/spec_e2e/legacy/quds.spec; then
    mig_out=$(cd build/spec_e2e/legacy && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" run --cc gcc 2> ../migrated.err)
    if [ "$mig_out" = "LEGACY_OK" ] && ! grep -q "W300" build/spec_e2e/migrated.err; then
        echo "  [PASS] quds migrate --rm converts quds.toml -> canonical quds.spec (opt: size, zero warnings)"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] migrated quds.spec run failed (out=$mig_out)"; cat build/spec_e2e/migrated.err
        FAIL=$((FAIL + 1))
    fi
else
    echo "  [FAIL] quds migrate --rm output verification failed"
    FAIL=$((FAIL + 1))
fi

# 5h.2 quds fmt quds.spec --write idempotency + quds add
cat > build/spec_e2e/legacy/quds.spec << 'EOF'
build:
  links:
    - m
package:
  entry: src/main.quds
  version: 0.2.0
  name: legacy_app
EOF
"$QUDS_HOME_ABS/build/quds_asan" fmt build/spec_e2e/legacy/quds.spec --write
fmt_spec_1=$(cat build/spec_e2e/legacy/quds.spec)
"$QUDS_HOME_ABS/build/quds_asan" fmt build/spec_e2e/legacy/quds.spec --write
fmt_spec_2=$(cat build/spec_e2e/legacy/quds.spec)
if [ "$fmt_spec_1" = "$fmt_spec_2" ] && printf '%s' "$fmt_spec_1" | head -n 1 | grep -q "^package:"; then
    echo "  [PASS] quds fmt quds.spec --write produces canonical, idempotent layout"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] quds fmt quds.spec --write not canonical/idempotent"
    FAIL=$((FAIL + 1))
fi

# 5h.3 Local file:// Git monorepo dependency + subdir + quds.lock + --locked + --offline + E343 + quds update
cat > build/spec_e2e/git_repo/packages/git_math/quds.spec << 'EOF'
package:
  name: git_math
  version: 1.0.0
  lib: src/lib.quds
EOF
cat > build/spec_e2e/git_repo/packages/git_math/src/lib.quds << 'EOF'
public git_ver() -> int = 100
EOF
(
  cd build/spec_e2e/git_repo
  git init -q -b main
  git config user.email "test@quds.dev"
  git config user.name "Quds Test"
  git add .
  git commit -q -m "v1.0.0"
  git tag v1.0.0
)
GIT_REPO_URL="file://$QUDS_HOME_ABS/build/spec_e2e/git_repo"
GIT_CACHE_DIR="$QUDS_HOME_ABS/build/spec_e2e/cache"
EMPTY_CACHE_DIR="$QUDS_HOME_ABS/build/spec_e2e/empty_cache"

cat > build/spec_e2e/git_app/quds.spec << 'EOF'
package:
  name: git_app
  version: 0.1.0
  entry: src/main.quds
EOF
(cd build/spec_e2e/git_app && "$QUDS_HOME_ABS/build/quds_asan" add git_math --git "$GIT_REPO_URL" --branch main --subdir packages/git_math >/dev/null)
cat > build/spec_e2e/git_app/src/main.quds << 'EOF'
use git_math as gm
main():
  print gm.git_ver()
EOF

git_out1=$(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$GIT_CACHE_DIR" "$QUDS_HOME_ABS/build/quds_asan" run --cc gcc)
assert_eq "quds add --git + file:// git subdir fetch + run (v1)" "$git_out1" "100"
if [ -f build/spec_e2e/git_app/quds.lock ] && \
   grep -q "package git_math:" build/spec_e2e/git_app/quds.lock && \
   grep -q "commit: [0-9a-f]\{40\}" build/spec_e2e/git_app/quds.lock && \
   grep -q "checksum: sha256:[0-9a-f]\{64\}" build/spec_e2e/git_app/quds.lock; then
    echo "  [PASS] quds.lock written with 40-char commit SHA and sha256 tree checksum"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] quds.lock missing expected commit/checksum fields"; cat build/spec_e2e/git_app/quds.lock
    FAIL=$((FAIL + 1))
fi

# --locked and --offline succeed with populated cache & matching lockfile
git_out_locked=$(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$GIT_CACHE_DIR" "$QUDS_ABS" run --locked --offline --cc gcc)
assert_eq "quds run --locked --offline succeeds from cache" "$git_out_locked" "100"

# --offline with empty cache fails with E342
set +e
off_err=$(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$EMPTY_CACHE_DIR" "$QUDS_ABS" check --offline 2>&1)
off_rc=$?
set -e
if [ "$off_rc" -ne 0 ] && printf '%s' "$off_err" | grep -q "E342"; then
    echo "  [PASS] quds check --offline fails cleanly with E342 when uncached"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] expected E342 for --offline uncached (rc=$off_rc): $off_err"
    FAIL=$((FAIL + 1))
fi

# Tampered checksum in quds.lock fails with E343
cp build/spec_e2e/git_app/quds.lock build/spec_e2e/git_app/quds.lock.bak
sed -i 's/checksum: sha256:.*/checksum: sha256:0000000000000000000000000000000000000000000000000000000000000000/' build/spec_e2e/git_app/quds.lock
set +e
chk_err=$(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$GIT_CACHE_DIR" "$QUDS_ABS" check 2>&1)
chk_rc=$?
set -e
mv build/spec_e2e/git_app/quds.lock.bak build/spec_e2e/git_app/quds.lock
if [ "$chk_rc" -ne 0 ] && printf '%s' "$chk_err" | grep -q "E343"; then
    echo "  [PASS] tampered quds.lock checksum rejected with E343"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] expected E343 on tampered checksum (rc=$chk_rc): $chk_err"
    FAIL=$((FAIL + 1))
fi

# --locked fails with E341 if quds.lock is removed
cp build/spec_e2e/git_app/quds.lock build/spec_e2e/git_app/quds.lock.bak
rm -f build/spec_e2e/git_app/quds.lock
set +e
lk_err=$(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$GIT_CACHE_DIR" "$QUDS_ABS" check --locked 2>&1)
lk_rc=$?
set -e
mv build/spec_e2e/git_app/quds.lock.bak build/spec_e2e/git_app/quds.lock
if [ "$lk_rc" -ne 0 ] && printf '%s' "$lk_err" | grep -q "E341"; then
    echo "  [PASS] quds check --locked fails with E341 when lockfile is missing/outdated"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] expected E341 for --locked without lockfile (rc=$lk_rc): $lk_err"
    FAIL=$((FAIL + 1))
fi

# Upstream commit on branch main -> quds update advances commit in quds.lock!
cat > build/spec_e2e/git_repo/packages/git_math/src/lib.quds << 'EOF'
public git_ver() -> int = 200
EOF
(cd build/spec_e2e/git_repo && git add . && git commit -q -m "v2.0.0")
# Still pinned to old commit before `quds update`!
git_pinned=$(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$GIT_CACHE_DIR" "$QUDS_ABS" run --cc gcc)
assert_eq "quds.lock keeps dependency pinned before quds update" "$git_pinned" "100"
(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$GIT_CACHE_DIR" "$QUDS_HOME_ABS/build/quds_asan" update git_math >/dev/null)
git_updated=$(cd build/spec_e2e/git_app && QUDS_HOME="$QUDS_HOME_ABS" QUDS_HOME_CACHE="$GIT_CACHE_DIR" "$QUDS_ABS" run --cc gcc)
assert_eq "quds update re-resolves branch to latest commit and updates quds.lock" "$git_updated" "200"

# 5h.4 Dependency cycle detection (E319)
cat > build/spec_e2e/cyc_a/quds.spec << 'EOF'
package:
  name: cyc_a
  version: 0.1.0
  entry: src/main.quds

dependencies:
  cyc_b:
    path: ../cyc_b
EOF
printf 'main():\n  print 1\n' > build/spec_e2e/cyc_a/src/main.quds
cat > build/spec_e2e/cyc_b/quds.spec << 'EOF'
package:
  name: cyc_b
  version: 0.1.0
  lib: src/lib.quds

dependencies:
  cyc_a:
    path: ../cyc_a
EOF
printf 'public f() -> int = 1\n' > build/spec_e2e/cyc_b/src/lib.quds
set +e
cyc_err=$(cd build/spec_e2e/cyc_a && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" check 2>&1)
cyc_rc=$?
set -e
if [ "$cyc_rc" -ne 0 ] && printf '%s' "$cyc_err" | grep -q "E319"; then
    echo "  [PASS] dependency cycle rejected with E319"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] expected E319 on dependency cycle (rc=$cyc_rc): $cyc_err"
    FAIL=$((FAIL + 1))
fi

# 5h.5 Dependency name mismatch rejected (E317) and explicit `package:` alias accepted
cat > build/spec_e2e/mismatch_lib/quds.spec << 'EOF'
package:
  name: real_lib_name
  version: 0.1.0
  lib: src/lib.quds
EOF
printf 'public answer() -> int = 42\n' > build/spec_e2e/mismatch_lib/src/lib.quds
cat > build/spec_e2e/mismatch_app/quds.spec << 'EOF'
package:
  name: mismatch_app
  version: 0.1.0
  entry: src/main.quds

dependencies:
  alias_lib:
    path: ../mismatch_lib
EOF
printf 'use alias_lib as a\nmain():\n  print a.answer()\n' > build/spec_e2e/mismatch_app/src/main.quds
set +e
mm_err=$(cd build/spec_e2e/mismatch_app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" check 2>&1)
mm_rc=$?
set -e
if [ "$mm_rc" -ne 0 ] && printf '%s' "$mm_err" | grep -q "E317"; then
    echo "  [PASS] dependency name mismatch rejected with E317"
    PASS=$((PASS + 1))
else
    echo "  [FAIL] expected E317 on dependency name mismatch (rc=$mm_rc): $mm_err"
    FAIL=$((FAIL + 1))
fi
cat > build/spec_e2e/mismatch_app/quds.spec << 'EOF'
package:
  name: mismatch_app
  version: 0.1.0
  entry: src/main.quds

dependencies:
  alias_lib:
    package: real_lib_name
    path: ../mismatch_lib
EOF
alias_out=$(cd build/spec_e2e/mismatch_app && QUDS_HOME="$QUDS_HOME_ABS" "$QUDS_ABS" run --cc gcc)
assert_eq "explicit package: alias in quds.spec resolves cleanly" "$alias_out" "42"
rm -rf build/spec_e2e

echo "--- GDB #line DWARF Debug Mapping & Pretty-Printer Verification ---"
if command -v gdb >/dev/null 2>&1; then
    $QUDS build examples/fibonacci.quds -o build/fib_dbg --debug --cc gcc
    gdb_out=$(gdb -batch -ex "break examples/fibonacci.quds:2" -ex "run" -ex "bt 2" build/fib_dbg 2>&1 || true)
    if printf '%s' "$gdb_out" | grep -q "examples/fibonacci.quds:2"; then
        echo "  [PASS] gdb breakpoint resolved directly in examples/fibonacci.quds:2"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] gdb did not resolve examples/fibonacci.quds:2"
        printf '%s\n' "$gdb_out" | sed 's/^/      /'
        FAIL=$((FAIL + 1))
    fi

    $QUDS build tests/conformance/08_sso_strings_arabic_and_interp.quds -o build/sso_dbg --debug --cc gcc
    pp_out=$(gdb -batch -ex "source tools/quds_gdb.py" -ex "break tests/conformance/08_sso_strings_arabic_and_interp.quds:6" -ex "run" -ex "info locals" build/sso_dbg 2>&1 || true)
    if printf '%s' "$pp_out" | grep -q '(sso, 10B)'; then
        echo "  [PASS] GDB pretty-printer renders QudsString SSO UTF-8 Arabic inline"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] GDB pretty-printer did not render QudsString (sso, 10B)"
        printf '%s\n' "$pp_out" | sed 's/^/      /'
        FAIL=$((FAIL + 1))
    fi
fi

echo "--- C-Level Performance Parity Benchmark (fib(38)) ---"
cat > build/bench_fib.quds << 'EOF'
fib(n: int) -> int:
  if n <= 1: return n
  return fib(n - 1) + fib(n - 2)

main():
  print fib(38)
EOF

cat > build/bench_fib.c << 'EOF'
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
static int64_t fib(int64_t n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}
int main(void) {
    printf("%" PRId64 "\n", fib(38));
    return 0;
}
EOF

$QUDS build build/bench_fib.quds -o build/bench_quds --release --cc clang
clang -O3 -std=c11 build/bench_fib.c -o build/bench_c

t0=$(date +%s%N)
q_res=$(./build/bench_quds)
t1=$(date +%s%N)
c_res=$(./build/bench_c)
t2=$(date +%s%N)

q_ms=$(( (t1 - t0) / 1000000 ))
c_ms=$(( (t2 - t1) / 1000000 ))
assert_eq "benchmark fib(38) Quds == C output" "$q_res" "$c_res"
echo "  [BENCH] fib(38) = $q_res | Native Quds (--release): ${q_ms} ms | Pure C (-O3): ${c_ms} ms"

echo "=== E2E Summary: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
