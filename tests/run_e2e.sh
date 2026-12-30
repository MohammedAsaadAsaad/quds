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

echo "--- Phase 1, 2 & 3 Positive Conformance Tests (gcc+ASan/UBSan & clang + leak-check) ---"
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
run_conformance "tests/conformance/14_interfaces_and_inheritance.quds" "$(printf 'Animal:Cat\n30\nDog:Rex(Husky)\n40\nBook:Al-Quds\n250\nRex\n4')"
run_conformance "tests/conformance/15_sealed_and_match.quds" "$(printf '12\n12\n0\n7\nzero\none\nmany')"
run_conformance "tests/conformance/16_closures_and_capture.quds" "$(printf '42\n50\n999\nQuds-Native')"
run_conformance "tests/conformance/17_extern_c_and_unsafe.quds" "$(printf '5\n9')"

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

echo "--- Phase 1, 2 & 3 Negative Diagnostic Tests ---"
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
