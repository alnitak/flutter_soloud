#!/bin/bash
# The sample rate getPlaybackDeviceSampleRate() reports on Android: builds
# test/android/device_sample_rate_test.cpp with the whole engine and runs it
# over adb. Compares the export with the rate AAudio gives a stream the test
# opens itself, before the engine is initialized, with it running (low
# latency on and off, at 44100 and 48000 Hz) and after it is disposed. On
# OpenSL|ES (API 29 and earlier) it checks that no rate is reported. Prints
# how long the calls take.
#
#   test/android/device_sample_rate_test.sh [--build-only] [--strict] [adb-serial]
#
# Platform: any host with the NDK; a device or emulator to run. Opens the real
# audio output and plays nothing. Prints SKIPPED without the NDK, adb or a
# device.
# Env: see test/support/android_ndk.sh.
# Verification: run on a Samsung Galaxy S22 Ultra (SM-S908B, Android 16, API
# 36, arm64-v8a; macOS arm64 host, NDK 29).

set -e
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"
. test/support/android_engine_test.sh
android_engine_test device_sample_rate_test 21 -- "$@"
