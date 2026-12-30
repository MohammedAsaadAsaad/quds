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

    # 1. Run with gcc + ASan/UBSan + ASan-instrumented compiler itself
    local out_gcc
    out_gcc=$($QUDS_ASAN run "$file" --cc gcc --sanitize)
    assert_eq "conformance/$base (gcc+ASan/UBSan)" "$out_gcc" "$expected"

    # 2. Run with clang
    local out_clang
    out_clang=$($QUDS run "$file" --cc clang)
    assert_eq "conformance/$base (clang)" "$out_clang" "$expected"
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

echo "--- Positive Conformance Tests (gcc & clang + ASan/UBSan) ---"
run_conformance "tests/conformance/01_bindings_and_scope.quds" "$(printf '99\n10\n20\n120')"
run_conformance "tests/conformance/02_functions_and_recursion.quds" "$(printf 'mutual-ok\ntrue\nfalse\n13')"
run_conformance "tests/conformance/03_control_flow_and_ranges.quds" "$(printf '15\n10\n30\n4\n16')"
run_conformance "tests/conformance/04_value_classes.quds" "$(printf 'true\n13\nfalse\nPoint(x: 10, y: 10)\n7')"
run_conformance "tests/conformance/05_numeric_types_and_conversions.quds" "$(printf '255\n-4\n257.5\n16')"
run_conformance "tests/conformance/06_utf8_arabic_and_strings.quds" "$(printf 'القدس\n10\ntrue\ntrue\ntrue')"
run_conformance "tests/conformance/07_if_expressions_and_short_circuit.quds" "$(printf 'false\ntrue\nA')"

echo "--- Examples ---"
run_conformance "examples/hello.quds" "$(printf 'Hello from Native Quds!\nمرحبا من لغة القدس!\n49')"
run_conformance "examples/geometry.quds" "$(printf 'Vec2(x: 3, y: 4)\n25\n3\nVec2(x: 6, y: 8)\ntrue')"

echo "--- Negative Diagnostic Tests ---"
run_negative "tests/negative/01_immutable_reassign.quds" "E223"
run_negative "tests/negative/02_shadow_required.quds" "E225"
run_negative "tests/negative/03_missing_return.quds" "E236"
run_negative "tests/negative/04_type_mismatch.quds" "E206"
run_negative "tests/negative/05_zero_step.quds" "E231"
run_negative "tests/negative/06_bad_dedent.quds" "E002"

echo "--- GDB #line DWARF Debug Mapping Verification ---"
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
