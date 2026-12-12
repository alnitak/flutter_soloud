#!/bin/bash
# Build and run the standalone native tests of the voice reads that do not
# take the audio mutex (test/common/published_voice_state_test.cpp):
# getVolume, getPan, getPause, getStreamPosition, isValidVoiceHandle,
# isVoiceGroup, getFadeOutTimeLeft and getEngineTime return at once while a
# mix block stalls in a source's getAudio(), and answer what the same reads
# made under the audio mutex answer, through fades, pauses with a fade,
# seeks, voice groups, ended and reused voices and the render-ahead ring.
#
# Device: none (null backend, mix() called by the test). Assets: none.
# Built with the test barriers (SOLOUD_LIFECYCLE_TEST_HOOKS), which park
# the render worker. It links the plugin's sources, without the Xiph
# libraries, for the cases on its BufferStream and PullBufferStream, which
# start the plugin's engine on miniaudio's null backend and stop its device.
#
#   ./test/common/published_voice_state_test.sh [--asan|--tsan] [case]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer, --tsan
# with ThreadSanitizer. A case name runs only that case. Verified on macOS
# x86_64.

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=(-O2)
OUT="${TMPDIR:-/tmp}/published_voice_state_test"
if [ "${1:-}" == "--tsan" ]; then
    SANITIZER=(-fsanitize=thread -g -O1)
    OUT="${OUT}_tsan"
    shift
elif [ "${1:-}" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
    shift
fi

EXTRA_LIBS=()
if [ "$(uname)" != "Darwin" ]; then
    EXTRA_LIBS=(-ldl -lm)
fi

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

# pffft.c is C99: compiled as C, as the CMake build does.
cc -std=gnu99 -O2 -c "${SANITIZER[@]}" \
    -I src/pffft \
    -o "$WORK_DIR/pffft.o" \
    src/pffft/pffft.c

# The plugin's sources, shared by the native test builds
# (test/support/plugin_sources.txt).
. test/support/engine_sources.sh
plugin_sources

c++ -std=c++17 -w -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -DWITH_MINIAUDIO \
    -DMA_ENABLE_ONLY_SPECIFIC_BACKENDS -DMA_ENABLE_NULL \
    -DNO_XIPH_LIBS \
    -DSOLOUD_LIFECYCLE_TEST_HOOKS \
    "${PLUGIN_INCLUDES[@]}" \
    -o "$OUT" \
    test/common/published_voice_state_test.cpp \
    "$WORK_DIR/pffft.o" \
    "${PLUGIN_SOURCES[@]}" \
    src/soloud/src/backend/miniaudio/soloud_miniaudio.cpp \
    src/soloud/src/backend/null/soloud_null.cpp \
    "${PLUGIN_LIBS[@]}" \
    "${EXTRA_LIBS[@]}"

"$OUT" "$@"
