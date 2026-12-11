// The anti-click fades on iOS's real audio output (CoreAudio, with the
// AVAudioSession the engine sets up), end to end through the FFI entry
// points: stop, pause, seek, play and the filters fade without a step, and a
// pull stream whose data runs out fades out, pauses to buffer and fades back
// in. The checks are in test/support/fade_device_checks.h, shared with
// Android and macOS.
//
// Build & run with test/ios/fade_device_test.sh (the simulator, or a
// connected iPhone or iPad with --device).

#import <Foundation/Foundation.h>

#include "../support/fade_device_checks.h"

#include <cstdlib>
#include <thread>

int main(int argc, char **argv) {
    // On a device the app host (test/support/ios_device_host.m) calls main()
    // on a thread of its own: the worker ends the process, as in the
    // simulator, and the main thread keeps serving the main queue.
    std::thread worker([argc, argv] { std::exit(fadedevice::run(argc, argv)); });
    worker.detach();
    CFRunLoopRun();
    return 0;
}
