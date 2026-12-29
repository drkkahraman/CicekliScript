#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${ROOT_DIR}"

BIN="./bin/cicekliscript"
if [[ ! -x "${BIN}" ]]; then
    echo "FAIL: ${BIN} not found or not executable" >&2
    exit 1
fi

echo "==> Running tests/test_core.ccl"
CORE_OUT="$("${BIN}" tests/test_core.ccl)"
CORE_RC=$?
echo "${CORE_OUT}"
if [[ ${CORE_RC} -ne 0 ]]; then
    echo "FAIL: tests/test_core.ccl exited with ${CORE_RC}" >&2
    exit 1
fi
if ! grep -q "CORE TESTS PASSED:" <<< "${CORE_OUT}"; then
    echo "FAIL: expected 'CORE TESTS PASSED:' in tests/test_core.ccl output" >&2
    exit 1
fi

echo "==> Running -c inline test"
INLINE_OUT="$("${BIN}" -c 'ccl.println(2 + 3);')"
INLINE_RC=$?
if [[ ${INLINE_RC} -ne 0 ]]; then
    echo "FAIL: -c inline command exited with ${INLINE_RC}" >&2
    exit 1
fi
if [[ "${INLINE_OUT}" != "5" ]]; then
    echo "FAIL: expected '5' from -c, got '${INLINE_OUT}'" >&2
    exit 1
fi
echo "Inline -c output OK: ${INLINE_OUT}"

echo "==> Running examples/04_fibonacci.ccl"
FIB_OUT="$("${BIN}" examples/04_fibonacci.ccl)"
FIB_RC=$?
if [[ ${FIB_RC} -ne 0 ]]; then
    echo "FAIL: examples/04_fibonacci.ccl exited with ${FIB_RC}" >&2
    exit 1
fi
for expected in "fib(0) = 0" "fib(10) = 55" "fib(15) = 610"; do
    if ! grep -qF "${expected}" <<< "${FIB_OUT}"; then
        echo "FAIL: expected '${expected}' in examples/04_fibonacci.ccl output" >&2
        exit 1
    fi
done
echo "Fibonacci example output OK"

echo "ALL TESTS PASSED"
