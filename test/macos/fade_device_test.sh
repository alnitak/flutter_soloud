#!/bin/bash
# The anti-click fades on the Mac's real audio output: builds
# test/macos/fade_device_test.mm with the whole engine and runs it. On the
# mixer output read back while the device mixes, it checks that stop, pause,
# seek, play and the filters fade without a step and over the whole fade, and
# that a pull stream whose data runs out fades out, pauses to buffer and fades
# back in (test/support/fade_device_checks.h), with lowLatency on and off and
# with the render-ahead ring.
#
#   test/macos/fade_device_test.sh [--strict]
#
# Platform: macOS. Opens the default audio output (constant levels, barely
# audible). Prints SKIPPED without a playback device.
# Verification: run on a Mac mini (Apple silicon, macOS 27.2), default
# output.

set -e
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"
if [ "$(uname -s)" != "Darwin" ]; then
    echo "SKIPPED: macOS only"
    exit 0
fi
. test/support/macos_engine_test.sh
macos_engine_test fade_device_test "$@"
