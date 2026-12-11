#!/bin/bash
# The anti-click fades on iOS's real audio output: builds
# test/ios/fade_device_test.mm with the whole engine and runs it in the iOS
# simulator, or with --device on a connected iPhone or iPad. On the mixer
# output read back while the device mixes, it checks that stop, pause, seek,
# play and the filters fade without a step and over the whole fade, and that
# a pull stream whose data runs out fades out, pauses to buffer and fades
# back in (test/support/fade_device_checks.h), with lowLatency on and off and
# with the render-ahead ring.
#
#   test/ios/fade_device_test.sh [--strict] [--device]
#
# Platform: macOS with Xcode and an iOS simulator runtime; --device needs a
# paired device and its signing (test/support/ios_device.sh). Opens the real
# audio output (constant levels, barely audible). Prints SKIPPED without the
# SDK, a simulator, or with --device without a device.
# Verification: run in the iPhone 17 Pro simulator (iOS 27.2) and with
# --device on an iPhone 16 (iOS 27.2.1), macOS arm64 host.

set -e
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"
. test/support/ios_engine_test.sh
ios_engine_test fade_device_test "$@"
