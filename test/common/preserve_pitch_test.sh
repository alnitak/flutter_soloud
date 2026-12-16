#!/bin/bash
# Build and run the tests for the speed change that keeps the pitch
# (Soloud::setPreservePitch(), test/common/preserve_pitch_test.cpp): the
# switch on every kind of voice and on a group, speed 1 as it is, duration,
# pitch, Doppler, position, seek, loops (their position and loop fade), the
# end of a voice, a source without data and the fade after what the stretch
# holds, a scheduled stop, the switch while the voice plays, a source that
# takes its format from its data, from its first frame, no allocation while
# mixing, rollbacks of the render-ahead ring, changes placed at its playhead,
# the size of the snapshots the checkpoints give.
#
# Device: none (SoLoud's null driver). Assets: none.
#
#   ./test/common/preserve_pitch_test.sh [--asan] [--strict] [case]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer.
# --strict (passed to the test) makes checks marked KNOWN BUG fail the run. A
# case name (api, group, same, duration, pitch, doppler, position, seek, loop,
# end, starved, starved-tail, stop, switch, format, onset, alloc, ring,
# retro, spares) runs only that case.

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/preserve_pitch_test"
if [ "${1:-}" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
    shift
fi

EXTRA_LIBS=()
if [ "$(uname)" != "Darwin" ]; then
    EXTRA_LIBS=(-lm)
fi

c++ -std=c++17 -O2 -w -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -I src/soloud/include \
    -o "$OUT" \
    test/common/preserve_pitch_test.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/filter/soloud_echofilter.cpp \
    src/soloud/src/backend/null/soloud_null.cpp \
    "${EXTRA_LIBS[@]}"

"$OUT" "$@"
