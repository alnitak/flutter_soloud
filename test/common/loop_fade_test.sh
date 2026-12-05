#!/bin/bash
# Build and run the tests of the fade at the wrap of a loop region (see
# test/common/loop_fade_test.cpp). Uses the null backend, so no audio
# hardware or assets are needed.
#
# Pass --asan to build under AddressSanitizer and UndefinedBehaviorSanitizer.
#
# Verified on macOS (Apple clang).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=(-O2)
OUT="${TMPDIR:-/tmp}/loop_fade_test"
if [ "$1" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
fi

c++ -std=c++17 -Wall -Wextra -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -I src/soloud/include \
    -o "$OUT" \
    test/common/loop_fade_test.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/backend/null/soloud_null.cpp

"$OUT"
