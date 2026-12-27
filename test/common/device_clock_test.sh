#!/bin/bash
# Build and run the standalone native test for the clocked plays against the
# clock of the output device (see test/common/device_clock_test.cpp). Uses the
# null backend and a simulated device, so no audio hardware is needed.
#
#   ./test/common/device_clock_test.sh [--asan]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer.
#
# Verified on macOS arm64 (plain and --asan).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/device_clock_test"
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
    test/common/device_clock_test.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/backend/null/soloud_null.cpp

"$OUT" "$@"
