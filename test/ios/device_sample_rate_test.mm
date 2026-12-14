// The sample rate of the output, as getPlaybackDeviceSampleRate() reports it
// on iOS, through the FFI entry point Dart uses and the real CoreAudio
// backend.
//
// On iOS the output has the rate of the AVAudioSession, which is what the
// export reports. Checked here against the session itself:
//   * before the engine is initialized (on a temporary context);
//   * with the engine running at 44100 and at 48000 Hz (on the engine's
//     context);
//   * after the engine is disposed;
//   * an ID that is not in the list has no rate.
// When the engine opens the output, miniaudio asks the session for the
// engine's rate, and the session takes it only where the route allows. So,
// unlike on the other platforms, the answer could change with the engine's
// rate: the test prints the rate of the session at each step and does not
// require it to stay the same. On the speaker of an iPhone 16 it stays at
// 48000 Hz with the engine at 44100 Hz.
//
// Build & run with test/ios/device_sample_rate_test.sh (the simulator, or a
// connected iPhone or iPad with --device).

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "../support/engine_ffi.h"

using namespace enginetest;

namespace {

unsigned int sessionRate() {
    return static_cast<unsigned int>(std::lround([AVAudioSession sharedInstance].sampleRate));
}

std::vector<int> listedDeviceIds() {
    constexpr int kCap = 64;
    char *names[kCap] = {};
    int *ids[kCap] = {};
    int *defs[kCap] = {};
    int n = 0;
    listPlaybackDevicesBounded(names, ids, defs, &n, kCap);
    std::vector<int> out;
    for (int i = 0; i < n; ++i) {
        if (!names[i] || !ids[i]) continue;
        std::printf("  note: listed device %d: \"%s\"\n", *ids[i], names[i]);
        out.push_back(*ids[i]);
    }
    freeListPlaybackDevices(names, ids, defs, n);
    return out;
}

/// getPlaybackDeviceSampleRate([deviceId]), printing how long it took.
unsigned int timedRate(int deviceId) {
    const auto start = std::chrono::steady_clock::now();
    const unsigned int rate = getPlaybackDeviceSampleRate(deviceId);
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("  note: getPlaybackDeviceSampleRate(%d) = %u Hz, in %.1f ms\n", deviceId, rate, ms);
    return rate;
}

/// The export against the session, for the default output and each listed one.
void compareWithSession(const char *when) {
    std::printf("[case] %s\n", when);
    const unsigned int expected = sessionRate();
    ET_CHECK(expected > 0, "the session has a rate (%u Hz)", expected);
    const unsigned int reported = timedRate(-1);
    ET_CHECK(reported == expected, "default output: reported %u Hz, session %u Hz", reported, expected);
    // The outputs of the current route share the session, and its rate.
    for (int id : listedDeviceIds()) {
        const unsigned int listed = timedRate(id);
        ET_CHECK(listed == expected, "listed device %d: reported %u Hz, session %u Hz", id, listed, expected);
    }
    ET_CHECK(getPlaybackDeviceSampleRate(0x7FFFFFFF) == 0, "an ID past the list has no rate");
    ET_CHECK(getPlaybackDeviceSampleRate(-2) == 0, "an ID below -1 has no rate");
}

void engineAt(unsigned int engineRate) {
    const unsigned int before = sessionRate();
    ET_CHECK(initLikeDart(false, engineRate) == noError, "init at %u Hz", engineRate);
    ET_CHECK(waitDeviceState(audioDeviceStarted, 5000), "device started (state %d)",
             static_cast<int>(getAudioDeviceState()));
    std::printf("  note: the session was at %u Hz, and is at %u Hz with the engine at %u Hz\n", before,
                sessionRate(), engineRate);
    char when[64];
    std::snprintf(when, sizeof(when), "with the engine running at %u Hz", engineRate);
    compareWithSession(when);
    const unsigned int handle = playSine(0.0f);
    ET_CHECK(handle != 0 && mixing(handle, 400), "the engine still mixes after the calls");
    dispose();
}

int runAll() {
    @autoreleasepool {
        compareWithSession("before the engine is initialized");
        engineAt(44100);
        engineAt(48000);
        engineAt(44100);
        compareWithSession("after the engine is disposed");
    }
    return finish("device sample rate");
}

} // namespace

int main(int argc, char **argv) {
    parseArgs(argc, argv);
    // On a device the app host (test/support/ios_device_host.m) calls main()
    // on a thread of its own: the worker ends the process, as in the
    // simulator, and the main thread keeps serving the main queue.
    std::thread worker([] { std::exit(runAll()); });
    worker.detach();
    CFRunLoopRun();
    return 0;
}
