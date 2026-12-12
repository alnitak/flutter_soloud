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
# the render worker.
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

c++ -std=c++17 -Wall -Wextra -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -DSOLOUD_LIFECYCLE_TEST_HOOKS \
    -I src \
    -I src/soloud/include \
    -o "$OUT" \
    test/common/published_voice_state_test.cpp \
    src/device_lifecycle_test_hooks.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/backend/null/soloud_null.cpp \
    "${EXTRA_LIBS[@]}"

"$OUT" "$@"
