#!/bin/bash
# The sample rate getPlaybackDeviceSampleRate() reports on macOS: builds
# test/macos/device_sample_rate_test.mm with the whole engine and runs it.
# Compares the export with the nominal rate CoreAudio gives for the default
# output and for every listed device, before the engine is initialized, with
# it running and after it is disposed.
#
#   test/macos/device_sample_rate_test.sh
#
# Platform: macOS with an output device (prints SKIPPED otherwise). The engine
# opens the default output and plays nothing. No audio setting is changed.
# Verification: verified on macOS arm64.

set -e
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"
if [ "$(uname -s)" != "Darwin" ]; then
    echo "SKIPPED: macOS only"
    exit 0
fi
. test/support/macos_engine_test.sh
macos_engine_test device_sample_rate_test "$@"
