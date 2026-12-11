// The anti-click fades on the Mac's real audio output (CoreAudio), end to end
// through the FFI entry points: stop, pause, seek, play and the filters fade
// without a step, and a pull stream whose data runs out fades out, pauses to
// buffer and fades back in. The checks are in
// test/support/fade_device_checks.h, shared with Android and iOS.
//
// Build & run with test/macos/fade_device_test.sh.

#import <Foundation/Foundation.h>

#include "../support/fade_device_checks.h"

int main(int argc, char **argv) {
    @autoreleasepool {
        if (enginetest::findEngineDevice("") == -2) {
            std::printf("SKIPPED: no playback device\n");
            return 0;
        }
        return fadedevice::run(argc, argv);
    }
}
