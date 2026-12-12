#!/bin/bash
# The anti-click fades on Android's real audio output: builds
# test/android/fade_device_test.cpp with the whole engine and runs it over
# adb. On the mixer output read back while the device mixes, it checks that
# stop, pause, seek, play and the filters fade without a step and over the
# whole fade, and that a pull stream whose data runs out fades out, pauses to
# buffer and fades back in (test/support/fade_device_checks.h), with
# lowLatency on and off and with the render-ahead ring.
#
#   test/android/fade_device_test.sh [--build-only] [--strict] [adb-serial]
#
# Platform: any host with the NDK; a device or emulator to run. Opens the real
# audio output (constant levels, barely audible). Prints SKIPPED without the
# NDK, adb or a device.
# Env: see test/support/android_ndk.sh.
# Verification: run on a Samsung Galaxy S22 Ultra (SM-S908B, Android 16, API
# 36, arm64-v8a; macOS arm64 host, NDK 29).

set -e
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"
. test/support/android_engine_test.sh
android_engine_test fade_device_test 21 -- "$@"
