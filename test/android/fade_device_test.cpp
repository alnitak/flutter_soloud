// The anti-click fades on Android's real audio output (AAudio, OpenSL below
// API 30), end to end through the FFI entry points: stop, pause, seek, play
// and the filters fade without a step, and a pull stream whose data runs out
// fades out, pauses to buffer and fades back in. The checks are in
// test/support/fade_device_checks.h, shared with iOS and macOS.
//
// Build & run with test/android/fade_device_test.sh.

#include "../support/fade_device_checks.h"

int main(int argc, char **argv) { return fadedevice::run(argc, argv); }
