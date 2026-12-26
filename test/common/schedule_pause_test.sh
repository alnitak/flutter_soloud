#!/bin/bash
# Build and run the native tests of schedulePause() on the buffer and pull
# streams (see test/common/schedule_pause_test.cpp).
#
# Links the plugin's own bindings.cpp, without the Xiph libraries
# (NO_XIPH_LIBS), and mixes a real engine on miniaudio's null backend by hand:
# no audio device, no assets.
#
#   ./test/common/schedule_pause_test.sh [--asan] [scenario]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer.
#
# Verified on macOS arm64 (plain and --asan).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

NAME=schedule_pause_test
SANITIZER=()
OUT="${TMPDIR:-/tmp}/$NAME"
if [ "${1:-}" == "--asan" ]; then
    . test/support/asan_flags.sh
    SANITIZER=("${ASAN_UBSAN_FLAGS[@]}")
    OUT="${OUT}_asan"
    shift
fi

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

# pffft.c is C99: the CMake build forces C for it, so do the same here.
cc -std=gnu99 -O2 -c "${SANITIZER[@]}" \
    -I src/pffft \
    -o "$WORK_DIR/pffft.o" \
    src/pffft/pffft.c

# The plugin's sources, shared by the native test builds
# (test/support/plugin_sources.txt).
. test/support/engine_sources.sh
plugin_sources

c++ -std=c++17 -O2 -w -pthread "${SANITIZER[@]}" \
    -DWITH_MINIAUDIO \
    -DMA_ENABLE_ONLY_SPECIFIC_BACKENDS -DMA_ENABLE_NULL \
    -DNO_XIPH_LIBS \
    "${PLUGIN_INCLUDES[@]}" \
    -o "$OUT" \
    test/common/$NAME.cpp \
    "$WORK_DIR/pffft.o" \
    "${PLUGIN_SOURCES[@]}" \
    src/soloud/src/backend/miniaudio/soloud_miniaudio.cpp \
    "${PLUGIN_LIBS[@]}" \
    -ldl -lm

"$OUT" "$@"
