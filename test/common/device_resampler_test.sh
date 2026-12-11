#!/bin/bash
# Build and run the standalone native tests for the output device's rate
# converter (src/soloud/src/backend/miniaudio/soloud_miniaudio_resampler.h,
# test/common/device_resampler_test.cpp): a 48 kHz engine plays into a device
# at 44.1 kHz and other rates through miniaudio's own device path, on a custom
# backend that stands in for Core Audio.
#
#   ./test/common/device_resampler_test.sh [--asan|--tsan]
#
# Needs no audio device and no assets. --asan builds with AddressSanitizer and
# UndefinedBehaviorSanitizer, --tsan with ThreadSanitizer. Verified on macOS.

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/device_resampler_test"
if [ "${1:-}" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
    shift
elif [ "${1:-}" == "--tsan" ]; then
    SANITIZER=(-fsanitize=thread -g -O1)
    OUT="${OUT}_tsan"
    shift
fi

c++ -std=c++17 -O1 -g -Wall -pthread "${SANITIZER[@]}" \
    -o "$OUT" \
    test/common/device_resampler_test.cpp \
    -ldl -lm

"$OUT" "$@"
