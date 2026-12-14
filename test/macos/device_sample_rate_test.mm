// The sample rate of an output device, as getPlaybackDeviceSampleRate()
// reports it on macOS, through the FFI entry point Dart uses and the real
// CoreAudio backend.
//
// miniaudio's device info lists every rate a CoreAudio device can be switched
// to, so the export reads the device's nominal rate instead: the rate the
// device runs at, which is the one miniaudio opens it with. Checked here
// against what CoreAudio itself says:
//   * for the default output and for every listed device, before the engine
//     is initialized (on a temporary context);
//   * with the engine running (on the engine's context), at 44100 and at
//     48000 Hz: the engine's rate does not change the answer, nor the device;
//   * after the engine is disposed;
//   * an ID that is not in the list has no rate.
//
// Build & run with test/macos/device_sample_rate_test.sh.

#import <Foundation/Foundation.h>

#include <cmath>
#include <string>
#include <vector>

#include "../support/coreaudio_test_devices.h"
#include "../support/engine_ffi.h"

using namespace enginetest;

namespace {

struct Listed {
    std::string name;
    int id;
    bool isDefault;
};

std::vector<Listed> listedDevices() {
    constexpr int kCap = 64;
    char *names[kCap] = {};
    int *ids[kCap] = {};
    int *defs[kCap] = {};
    int n = 0;
    listPlaybackDevicesBounded(names, ids, defs, &n, kCap);
    std::vector<Listed> out;
    for (int i = 0; i < n; ++i)
        if (names[i] && ids[i] && defs[i]) out.push_back({names[i], *ids[i], *defs[i] == 1});
    freeListPlaybackDevices(names, ids, defs, n);
    return out;
}

/// The CoreAudio output device called exactly [name], or kAudioObjectUnknown
/// when there is none or more than one.
AudioObjectID outputNamed(const std::string &name) {
    AudioObjectID found = kAudioObjectUnknown;
    for (AudioObjectID id : catest::allDevices()) {
        if (!catest::hasOutput(id) || catest::deviceName(id) != name) continue;
        if (found != kAudioObjectUnknown) return kAudioObjectUnknown;
        found = id;
    }
    return found;
}

unsigned int rounded(double rate) { return static_cast<unsigned int>(std::lround(rate)); }

/// The export against CoreAudio, for the default output and each listed device.
void compareWithCoreAudio(const char *when) {
    std::printf("[case] %s\n", when);
    const unsigned int expected = rounded(catest::nominalRate(catest::defaultOutput()));
    const unsigned int reported = getPlaybackDeviceSampleRate(-1);
    ET_CHECK(expected > 0, "CoreAudio gives the default output a rate (%u Hz)", expected);
    ET_CHECK(reported == expected, "default output: reported %u Hz, CoreAudio %u Hz", reported, expected);

    int compared = 0;
    for (const Listed &device : listedDevices()) {
        const AudioObjectID object = outputNamed(device.name);
        if (object == kAudioObjectUnknown) {
            std::printf("  note: \"%s\" is not one CoreAudio output, not compared\n", device.name.c_str());
            continue;
        }
        const unsigned int deviceExpected = rounded(catest::nominalRate(object));
        const unsigned int deviceReported = getPlaybackDeviceSampleRate(device.id);
        ET_CHECK(deviceReported == deviceExpected, "\"%s\" (id %d): reported %u Hz, CoreAudio %u Hz",
                 device.name.c_str(), device.id, deviceReported, deviceExpected);
        compared++;
    }
    ET_CHECK(compared > 0, "at least one listed device compared (%d)", compared);

    ET_CHECK(getPlaybackDeviceSampleRate(0x7FFFFFFF) == 0, "an ID past the list has no rate");
    ET_CHECK(getPlaybackDeviceSampleRate(-2) == 0, "an ID below -1 has no rate");
}

void engineAt(unsigned int engineRate) {
    const AudioObjectID output = catest::defaultOutput();
    const unsigned int before = rounded(catest::nominalRate(output));
    ET_CHECK(initLikeDart(false, engineRate) == noError, "init at %u Hz", engineRate);
    ET_CHECK(waitDeviceState(audioDeviceStarted, 5000), "device started (state %d)",
             static_cast<int>(getAudioDeviceState()));
    char when[64];
    std::snprintf(when, sizeof(when), "with the engine running at %u Hz", engineRate);
    compareWithCoreAudio(when);
    ET_CHECK(rounded(catest::nominalRate(output)) == before, "the engine left the device at %u Hz", before);
    dispose();
}

} // namespace

int main(int argc, char **argv) {
    parseArgs(argc, argv);
    @autoreleasepool {
        if (catest::defaultOutput() == kAudioObjectUnknown) {
            std::printf("SKIPPED: no output device\n");
            return 0;
        }
        compareWithCoreAudio("before the engine is initialized");
        engineAt(44100);
        engineAt(48000);
        compareWithCoreAudio("after the engine is disposed");
    }
    return finish("device sample rate");
}
