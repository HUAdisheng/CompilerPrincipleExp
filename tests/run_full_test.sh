#!/bin/bash
CD="$(cd "$(dirname "$0")/.." && pwd)"
COMPILER="$CD/build/compiler"
RUNTIME="$CD/tests/runtime/linux_start.s"
PASS=0
FAIL=0

run_test() {
    local tc_file="$1"
    local expected="$2"
    local name="$(basename $tc_file)"
    "$COMPILER" -opt < "$tc_file" > /tmp/out.s 2>/dev/null
    if [ $? -ne 0 ]; then echo "FAIL(compile): $name"; FAIL=$((FAIL+1)); return; fi
    clang --target=riscv32 -march=rv32im -mabi=ilp32 -nostdlib -static \
        -o /tmp/out.elf /tmp/out.s "$RUNTIME" 2>/dev/null
    if [ $? -ne 0 ]; then echo "FAIL(link): $name"; FAIL=$((FAIL+1)); return; fi
    qemu-riscv32 /tmp/out.elf
    local actual=$?
    if [ "$actual" -eq "$expected" ]; then
        PASS=$((PASS+1))
    else
        echo "FAIL: $name (expected=$expected, got=$actual)"
        FAIL=$((FAIL+1))
    fi
}

# Run milestone tests with known expected values
# First compile with gcc to get expected values, then compare
run_with_gcc() {
    local tc_file="$1"
    local name="$(basename $tc_file)"
    # Get expected from gcc
    gcc -x c -w -o /tmp/gcc_out "$tc_file" 2>/dev/null
    if [ $? -ne 0 ]; then echo "SKIP(gcc): $name"; return; fi
    /tmp/gcc_out 2>/dev/null
    local expected=$?
    # Run our compiler
    "$COMPILER" -opt < "$tc_file" > /tmp/out.s 2>/dev/null
    if [ $? -ne 0 ]; then echo "FAIL(compile): $name"; FAIL=$((FAIL+1)); return; fi
    clang --target=riscv32 -march=rv32im -mabi=ilp32 -nostdlib -static \
        -o /tmp/out.elf /tmp/out.s "$RUNTIME" 2>/dev/null
    if [ $? -ne 0 ]; then echo "FAIL(link): $name"; FAIL=$((FAIL+1)); return; fi
    qemu-riscv32 /tmp/out.elf
    local actual=$?
    if [ "$actual" -eq "$expected" ]; then
        PASS=$((PASS+1))
    else
        echo "FAIL: $name (expected=$expected, got=$actual)"
        FAIL=$((FAIL+1))
    fi
}

for f in "$CD"/tests/milestone*/*.tc; do
    run_with_gcc "$f"
done

echo "Results: $PASS passed, $FAIL failed"
