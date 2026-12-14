// The sample rate of the output device, as getPlaybackDeviceSampleRate()
// reports it on Android, through the FFI entry point Dart uses and the real
// AAudio (API 30 and later) or OpenSL|ES backend.
//
// AAudio opens a stream that asks for no rate at the device's own, so the
// export opens one for a moment and reports its rate. Checked here against a
// stream the test opens itself through the NDK:
//   * before the engine is initialized (on a temporary context);
//   * with the engine running, low latency on and off, at 44100 and at
//     48000 Hz (on the engine's context): the engine's rate does not change
//     the answer;
//   * after the engine is disposed;
//   * an ID that is not in the list has no rate.
// On OpenSL|ES the device takes whatever rate it is opened with, and the
// export reports none.
//
// The export opens a stream on the thread that calls it, which is why Dart
// calls it off the UI isolate. The time each call takes is printed.
//
// Build & run with test/android/device_sample_rate_test.sh.

#include <android/api-level.h>
#include <dlfcn.h>

#include <chrono>
#include <cstdint>

#include "../support/engine_ffi.h"

using namespace enginetest;

namespace {

constexpr int32_t kPerformanceModeNone = 10;
constexpr int32_t kPerformanceModeLowLatency = 12;

/// The rate AAudio gives an output stream opened without asking for one, in
/// [performanceMode], or 0 when AAudio cannot be used. Reached through
/// dlopen, as the engine reaches it.
unsigned int aaudioStreamRate(int32_t performanceMode) {
    void *lib = dlopen("libaaudio.so", RTLD_NOW);
    if (lib == nullptr) return 0;
    auto createBuilder = (int32_t (*)(void **))dlsym(lib, "AAudio_createStreamBuilder");
    auto setPerformanceMode = (void (*)(void *, int32_t))dlsym(lib, "AAudioStreamBuilder_setPerformanceMode");
    auto openStream = (int32_t (*)(void *, void **))dlsym(lib, "AAudioStreamBuilder_openStream");
    auto deleteBuilder = (int32_t (*)(void *))dlsym(lib, "AAudioStreamBuilder_delete");
    auto getSampleRate = (int32_t (*)(void *))dlsym(lib, "AAudioStream_getSampleRate");
    auto closeStream = (int32_t (*)(void *))dlsym(lib, "AAudioStream_close");
    if (!createBuilder || !setPerformanceMode || !openStream || !deleteBuilder || !getSampleRate || !closeStream)
        return 0;
    void *builder = nullptr;
    if (createBuilder(&builder) != 0 || builder == nullptr) return 0;
    setPerformanceMode(builder, performanceMode);
    void *stream = nullptr;
    const int32_t opened = openStream(builder, &stream);
    deleteBuilder(builder);
    if (opened != 0 || stream == nullptr) return 0;
    const int32_t rate = getSampleRate(stream);
    closeStream(stream);
    return rate > 0 ? static_cast<unsigned int>(rate) : 0;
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

/// The export against [expected], for the default output and the listed one.
void compare(const char *when, unsigned int expected) {
    std::printf("[case] %s\n", when);
    const unsigned int reported = timedRate(-1);
    ET_CHECK(reported == expected, "default output: reported %u Hz, expected %u Hz", reported, expected);
    // Android lists one device, the default one, with ID 0.
    const unsigned int listed = timedRate(0);
    ET_CHECK(listed == expected, "listed device 0: reported %u Hz, expected %u Hz", listed, expected);
    ET_CHECK(getPlaybackDeviceSampleRate(0x7FFFFFFF) == 0, "an ID past the list has no rate");
    ET_CHECK(getPlaybackDeviceSampleRate(-2) == 0, "an ID below -1 has no rate");
}

void engineAt(unsigned int engineRate, bool lowLatency, unsigned int expected) {
    ET_CHECK(initLikeDart(lowLatency, engineRate) == noError, "init at %u Hz, lowLatency %s", engineRate,
             lowLatency ? "on" : "off");
    ET_CHECK(waitDeviceState(audioDeviceStarted, 5000), "device started (state %d)",
             static_cast<int>(getAudioDeviceState()));
    char when[96];
    std::snprintf(when, sizeof(when), "with the engine running at %u Hz, lowLatency %s", engineRate,
                  lowLatency ? "on" : "off");
    compare(when, expected);
    const unsigned int handle = playSine(0.0f);
    ET_CHECK(handle != 0 && mixing(handle, 400), "the engine still mixes after the calls");
    dispose();
}

} // namespace

int main(int argc, char **argv) {
    parseArgs(argc, argv);
    const int api = android_get_device_api_level();
    // The engine uses OpenSL|ES up to API 29 (init_platform_context()).
    const bool aaudio = api >= 30;
    unsigned int expected = 0;
    if (aaudio) {
        expected = aaudioStreamRate(kPerformanceModeLowLatency);
        const unsigned int plain = aaudioStreamRate(kPerformanceModeNone);
        std::printf("API %d, AAudio: a stream without a rate gets %u Hz (low latency), %u Hz (no performance mode)\n",
                    api, expected, plain);
        ET_CHECK(expected > 0, "AAudio gives a stream a rate (%u Hz)", expected);
    } else {
        std::printf("API %d, OpenSL|ES: no rate is expected\n", api);
    }

    compare("before the engine is initialized", expected);
    engineAt(44100, true, expected);
    engineAt(44100, false, expected);
    engineAt(48000, true, expected);
    engineAt(48000, false, expected);
    compare("after the engine is disposed", expected);
    return finish("device sample rate");
}
