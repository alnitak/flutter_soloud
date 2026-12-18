#!/bin/bash
# Build and run the standalone native tests for starting and stopping the
# output device after it has stopped by itself
# (src/soloud/src/backend/miniaudio/soloud_miniaudio_device_stop.h,
# test/common/device_stop_test.cpp, #663): a stop must not return, and empty
# the device's intermediary buffer, while miniaudio's worker thread still
# runs, and a device that stops by itself during a stop must not be left at
# stopping. A custom backend driven by that worker, as ALSA, PulseAudio and
# WASAPI are, fails a write on request.
#
#   ./test/common/device_stop_test.sh [--asan|--tsan]
#
# Needs no audio device and no assets. --asan builds with AddressSanitizer and
# UndefinedBehaviorSanitizer, --tsan with ThreadSanitizer. Verified on macOS,
# Linux (Docker) and Windows (Wine, through the CMake suite).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/device_stop_test"
if [ "${1:-}" == "--asan" ]; then
    . test/support/asan_flags.sh
    SANITIZER=("${ASAN_UBSAN_FLAGS[@]}")
    OUT="${OUT}_asan"
    shift
elif [ "${1:-}" == "--tsan" ]; then
    SANITIZER=(-fsanitize=thread -g -O1)
    OUT="${OUT}_tsan"
    shift
fi

c++ -std=c++17 -O1 -g -Wall -pthread "${SANITIZER[@]}" \
    -o "$OUT" \
    test/common/device_stop_test.cpp \
    -ldl -lm

"$OUT" "$@"
