#!/bin/bash
# Build and run the standalone tests of the fade of a filter
# (FilterInstance::mFadeGain in the SoLoud core and the fades of
# src/filters/filters.cpp), see test/common/filter_fade_test.cpp: a filter
# added or removed with a fade in every scope (global, bus, sound), to the
# sample, fades turned back, voices that start during a fade, stock filters,
# and fades while the render-ahead ring re-mixes.
#
# Needs no audio device and no assets: SoLoud's null driver, mixed by the
# test.
#
#   ./test/common/filter_fade_test.sh [--asan|--tsan] [--strict]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer, --tsan
# with ThreadSanitizer. --strict (passed to the test) makes checks marked
# KNOWN BUG fail the run.
#
# Verified on macOS arm64 (plain, --asan).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

NAME=filter_fade_test
SANITIZER=(-O2)
OUT="${TMPDIR:-/tmp}/$NAME"
if [ "${1:-}" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
    shift
elif [ "${1:-}" == "--tsan" ]; then
    SANITIZER=(-fsanitize=thread -g -O1)
    OUT="${OUT}_tsan"
    shift
fi

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

# pffft.c is C99 (the analyzer the bus data owns needs it).
cc -std=gnu99 -O2 -c "${SANITIZER[@]}" \
    -I src/pffft \
    -o "$WORK_DIR/pffft.o" \
    src/pffft/pffft.c

c++ -std=c++17 -w -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -I src -I src/soloud/include \
    -o "$OUT" \
    test/common/$NAME.cpp \
    src/synth/custom_source.cpp \
    src/analyzer.cpp \
    src/filters/*.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/filter/*.cpp \
    src/soloud/src/backend/null/soloud_null.cpp \
    "$WORK_DIR/pffft.o"

if [ "${SANITIZER[0]}" == "-fsanitize=thread" ]; then
    export TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=1}"
fi
"$OUT" "$@"
