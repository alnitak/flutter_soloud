#!/bin/bash
# Build and run the native tests of the voices that play backwards (see
# test/common/reverse_test.cpp). Uses the null backend, so no audio hardware
# or assets are needed. SOLOUD_RETRO_TEST_HOOKS exposes the render-ahead ring,
# which the tests read as the device would.
#
# Pass --asan to build under AddressSanitizer and UndefinedBehaviorSanitizer.
#
# Verified on macOS (Apple clang).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=(-O2)
OUT="${TMPDIR:-/tmp}/reverse_test"
if [ "$1" == "--asan" ]; then
    . test/support/asan_flags.sh
    SANITIZER=("${ASAN_UBSAN_FLAGS[@]}")
    OUT="${OUT}_asan"
fi

EXTRA_SRC=()
EXTRA_LDFLAGS=()
if [ "$(uname -s)" = "Darwin" ]; then
    EXTRA_SRC+=("src/native_decoder/os_decoder_apple.mm")
    EXTRA_SRC+=("src/audiobuffer/aac_stream_decoder_apple.mm")
    EXTRA_LDFLAGS+=("-framework" "AudioToolbox" "-framework" "CoreFoundation" "-framework" "Foundation")
else
    EXTRA_SRC+=("src/audiobuffer/aac_stream_decoder_linux.cpp")
    EXTRA_LDFLAGS+=("-ldl")
fi

c++ -std=c++17 -Wall -Wextra -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -DNO_XIPH_LIBS \
    -DSOLOUD_RETRO_TEST_HOOKS \
    -I src \
    -I src/native_decoder \
    -I src/audiobuffer \
    -I src/soloud/include \
    -o "$OUT" \
    test/common/reverse_test.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/audiosource/wav/*.cpp \
    src/audiobuffer/mp3_stream_decoder.cpp \
    src/audiobuffer/m4a_metadata.cpp \
    src/audiobuffer/aac_stream_decoder.cpp \
    src/native_decoder/*.cpp \
    src/native_stream/m4a_gapless.cpp \
    "${EXTRA_SRC[@]}" \
    src/soloud/src/backend/null/soloud_null.cpp \
    "${EXTRA_LDFLAGS[@]}"

"$OUT"
