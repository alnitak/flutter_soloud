#!/bin/bash
# Build and run the tests for the time stretch behind the pitch-preserving
# speed change (test/common/time_stretch_test.cpp,
# src/soloud/src/core/soloud_timestretch.cpp, derived from Sonic, and
# soloud_musicstretch.cpp, over Signalsmith Stretch): duration and pitch from
# 0.05x to 20x at 8-192 kHz with 1-8 channels, speed 1 as it is, speed
# changes and the switch without steps, the end of the source without a step,
# NaN and infinities, the speed limits, format changes of the source, reset,
# what the stretch still gives when its source runs out, snapshots, no
# allocation after init(); for the music algorithm also onsets, chords, high
# tones, channels, silence and gaps in the source, the change of algorithm
# and the frame of the source heard at each output frame.
#
# Device: none. Assets: none.
#
#   ./test/common/time_stretch_test.sh [--asan] [case]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer. A case
# name (formats, same, length, pitch, channels, changes, end, bad, format,
# reset, given, held, snapshot, alloc, music-formats, music-same,
# music-length, music-onset, music-pitch, music-high, music-channels,
# music-end, music-silence, music-changes, music-drain, music-switch, music-gap,
# music-format, music-held, music-given, music-snapshot, music-alloc,
# music-bad, music-heard) runs only that case. Works on macOS and Linux.

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/time_stretch_test"
if [ "${1:-}" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
    shift
fi

EXTRA_LIBS=()
if [ "$(uname)" != "Darwin" ]; then
    EXTRA_LIBS=(-lm)
fi

c++ -std=c++17 -O2 -w "${SANITIZER[@]}" \
    -I src/soloud/include \
    -o "$OUT" \
    test/common/time_stretch_test.cpp \
    src/soloud/src/core/soloud_timestretch.cpp \
    src/soloud/src/core/soloud_musicstretch.cpp \
    "${EXTRA_LIBS[@]}"

"$OUT" "$@"
