#!/bin/bash
# A route change on iOS reads nothing from the AVAudioSession (#645): builds
# test/ios/audio_session_route_change_test.mm with the whole engine (the
# Objective-C++ miniaudio backend, soloud_miniaudio_objc.mm) and runs it in the
# iOS simulator, or on a connected iPhone or iPad with --device. Swizzles
# AVAudioSession's inputNumberOfChannels and outputNumberOfChannels to count
# the reads, posts route changes (after init, changeDevice, deinit + init and
# deinit) and checks that Dart gets rerouted once for each and nothing reads
# the channel counts.
#
#   [ROUTE_CHANGE_WAIT=<s>] test/ios/audio_session_route_change_test.sh [--device] [--strict]
#
# Platform: macOS host with Xcode and an iOS simulator runtime (see
# test/support/ios_simulator.sh for picking/booting one); with --device, a
# paired iPhone or iPad with Developer Mode on, unlocked, and a development
# provisioning profile for it (see test/support/ios_device.sh). Plays a quiet
# sine. Prints SKIPPED when one of them is missing.
#   --device  run on the device instead of the simulator.
#   --strict  count KNOWN BUG checks as failures.
#   ROUTE_CHANGE_WAIT  also wait that many seconds for a real route change:
#             connect or disconnect headphones or a Bluetooth device then.
# Verification: verified on macOS arm64 with an iOS 26.1 simulator and on an
# iPhone 16 with iOS 27.2.1.

set -e
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"
if [ -n "${ROUTE_CHANGE_WAIT:-}" ]; then
    export SIMCTL_CHILD_ROUTE_CHANGE_WAIT="$ROUTE_CHANGE_WAIT"
    export DEVICECTL_CHILD_ROUTE_CHANGE_WAIT="$ROUTE_CHANGE_WAIT"
fi
. test/support/ios_engine_test.sh
ios_engine_test audio_session_route_change_test "$@"
