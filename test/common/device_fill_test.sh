#!/bin/bash
# Build and run the standalone native test for the clocked plays that start the
# output device (see test/common/device_fill_test.cpp). Uses the null backend
# and a simulated device, so no audio hardware is needed.
#
#   ./test/common/device_fill_test.sh [--asan] [--strict]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer; --strict
# makes the checks marked KNOWN BUG fail the run.
#
# Verified on macOS arm64 (plain and --asan).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/device_fill_test"
if [ "${1:-}" == "--asan" ]; then
    . test/support/asan_flags.sh
    SANITIZER=("${ASAN_UBSAN_FLAGS[@]}")
    OUT="${OUT}_asan"
    shift
fi

c++ -std=c++17 -O2 -Wall -Wextra -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -I src/soloud/include \
    -o "$OUT" \
    test/common/device_fill_test.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/backend/null/soloud_null.cpp

"$OUT" "$@"
