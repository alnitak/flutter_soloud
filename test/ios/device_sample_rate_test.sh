#!/bin/bash
# The sample rate getPlaybackDeviceSampleRate() reports on iOS: builds
# test/ios/device_sample_rate_test.mm with the whole engine and runs it in the
# iOS simulator, or with --device on a connected iPhone or iPad. Compares the
# export with the rate of the AVAudioSession, before the engine is
# initialized, with it running at 44100 and at 48000 Hz and after it is
# disposed, and prints whether the session followed the engine's rate and how
# long the calls take.
#
#   test/ios/device_sample_rate_test.sh [--strict] [--device]
#
# Platform: macOS with Xcode and an iOS simulator runtime; --device needs a
# paired device and its signing (test/support/ios_device.sh). Opens the real
# audio output and plays a silent voice. Prints SKIPPED without the SDK, a
# simulator, or with --device without a device.
# Verification: run with --device on an iPhone 16, macOS arm64 host.

set -e
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"
. test/support/ios_engine_test.sh
ios_engine_test device_sample_rate_test "$@"
