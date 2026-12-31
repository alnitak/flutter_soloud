#!/bin/bash
# Build and run the tests for the speed change that keeps the pitch
# (Soloud::setPreservePitch(), test/common/preserve_pitch_test.cpp), with the
# speech algorithm and then the music one: the switch on every kind of voice
# and on a group, the change of algorithm, speed 1 as it is, duration,
# pitch, Doppler, position, which follows what is heard with the music one
# and never goes back, seek, loops (their position and loop fade), the
# end of a voice, a source without data and the fade after what the stretch
# holds, a scheduled stop, the switch while the voice plays, a source that
# takes its format from its data, from its first frame and again once its
# data is gone, no allocation while mixing, rollbacks of the render-ahead
# ring, changes placed at its playhead, the size of the snapshots the
# checkpoints give, the snapshots of the MusicStretches made before the mix
# needs them, also by two calls at the same time, and freed once no voice
# needs them, a MusicStretch given while the voice plays.
#
# Device: none (SoLoud's null driver). Assets: none.
#
#   ./test/common/preserve_pitch_test.sh [--asan] [--strict] [--speech|--music] [case]
#
# --asan builds with AddressSanitizer and UndefinedBehaviorSanitizer.
# --strict (passed to the test) makes checks marked KNOWN BUG fail the run.
# --speech or --music (passed to the test) runs one algorithm only. A
# case name (api, group, same, duration, pitch, doppler, position, heard,
# steady, dropped, carry, recount, drift, seek, loop, end, starved,
# starved-tail, stop, switch, format, onset, data-gone, alloc, ring, retro,
# retrobus, retromoved, spares, spares-many, install, spares-race,
# spares-free, birth, birth-retro, birth-unlocked, birth-spares,
# birth-spares-race, birth-room, birth-room-race, birth-free, birth-oom,
# birth-unsupported, birth-data-changed, birth-changed, birth-killed,
# birth-invalid, birth-pending, birth-repeat, birth-bus) runs only that case.
#
# Built with SOLOUD_LIFECYCLE_TEST_HOOKS, for the test barriers
# (src/device_lifecycle_test_hooks.h), which no shipping build defines.

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/preserve_pitch_test"
if [ "${1:-}" == "--asan" ]; then
    . test/support/asan_flags.sh
    SANITIZER=("${ASAN_UBSAN_FLAGS[@]}")
    OUT="${OUT}_asan"
    shift
fi

EXTRA_LIBS=()
if [ "$(uname)" != "Darwin" ]; then
    EXTRA_LIBS=(-lm)
fi

c++ -std=c++17 -O2 -w -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -DSOLOUD_LIFECYCLE_TEST_HOOKS \
    -I src \
    -I src/soloud/include \
    -o "$OUT" \
    test/common/preserve_pitch_test.cpp \
    src/device_lifecycle_test_hooks.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/filter/soloud_echofilter.cpp \
    src/soloud/src/backend/null/soloud_null.cpp \
    "${EXTRA_LIBS[@]}"

"$OUT" "$@"
