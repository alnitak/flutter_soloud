// Standalone tests for starting and stopping the output device after it has
// stopped by itself (src/soloud/src/backend/miniaudio/soloud_miniaudio_device_stop.h,
// flutter_soloud#663, https://github.com/mackron/miniaudio/issues/1223).
//
// A custom backend driven by miniaudio's worker thread, as ALSA, PulseAudio
// and WASAPI are, stands in for the device. Its write fails once on request:
// the worker then stops the device by itself and leaves a signal on
// stopEvent that nobody waited for. A ma_device_stop() that takes that signal
// returns while the worker is still running, and empties the device's
// intermediary buffer under it: between the worker's copy out of the buffer
// and its subtraction of what it copied, that wraps the length, and the
// following callbacks read past the end of the buffer.
//
// The window of that wrap is a few instructions wide, so the cases that must
// fail without the fix do not wait for it: the data callback holds the
// worker, writes a mark in the length and waits there while the stop runs.
// ma_device__on_data() sets the length again when the callback returns, so
// the mark is gone only if the stop emptied the buffer while the worker was
// still in the callback. Another case runs many stops after stops the device
// made by itself and checks the length after each, as the report of #663 did.
//
// The last case is about a second bug of ma_device_stop(): a device that
// stops by itself after ma_device_stop() has checked that it is started, and
// before it sets the state to stopping, loses the worker's "stopped" and stays
// at stopping for good. Nothing outside miniaudio.h can make that order
// certain, so the case lets a write that waits fail right before each of many
// stops, a little earlier or later each time: without the fix some hit the
// window, and with it every stop must leave the device stopped.
//
// Needs no audio hardware. Build and run from the flutter_soloud repository
// root with:
//
//   ./test/common/device_stop_test.sh [--asan|--tsan]

// miniaudio's asserts are left out, as in the plugin's builds (NDEBUG in
// hook/build.dart). One of them, that the device ma_device_stop() is about to
// stop is started, is inside the window that the last case hits: a device that
// stops by itself right before it would abort the test.
#define MA_ASSERT(condition) ((void)0)

#define MINIAUDIO_IMPLEMENTATION
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_CUSTOM
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_NO_GENERATION
#include "../../src/soloud/src/backend/miniaudio/miniaudio.h"
#include "../../src/soloud/src/backend/miniaudio/soloud_miniaudio_device_stop.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

namespace
{
    using namespace std::chrono_literals;

    int gFailures = 0;

    void check(bool condition, const char *what)
    {
        if (!condition)
        {
            ++gFailures;
            std::printf("  FAIL: %s\n", what);
        }
    }

    constexpr ma_uint32 kPeriod = 512;

    // The backend's next write fails, once.
    std::atomic<bool> gFailNextWrite{false};

    // A write that fails when the test says so: armed, the next write waits
    // (waiting) until the test lets it go, then fails.
    enum FailOnCue : int
    {
        cueOff,
        cueArmed,
        cueWaiting,
        cueGo,
    };
    std::atomic<int> gFailOnCue{cueOff};

    ma_result onDeviceInit(ma_device *, const ma_device_config *, ma_device_descriptor *playback, ma_device_descriptor *)
    {
        playback->format = ma_format_f32;
        playback->channels = 2;
        playback->sampleRate = 48000;
        playback->periodSizeInFrames = kPeriod;
        playback->periodCount = 2;
        return MA_SUCCESS;
    }
    ma_result onDeviceNoop(ma_device *) { return MA_SUCCESS; }
    ma_result onDeviceWrite(ma_device *, const void *, ma_uint32 frameCount, ma_uint32 *framesWritten)
    {
        if (gFailNextWrite.exchange(false))
            return MA_ERROR;
        int armed = cueArmed;
        if (gFailOnCue.compare_exchange_strong(armed, cueWaiting))
        {
            while (gFailOnCue.load() == cueWaiting)
            {
            }
            gFailOnCue = cueOff;
            return MA_ERROR;
        }
        std::this_thread::sleep_for(20us);
        if (framesWritten != nullptr)
            *framesWritten = frameCount;
        return MA_SUCCESS;
    }
    ma_result onContextUninit(ma_context *) { return MA_SUCCESS; }
    ma_result onEnumerate(ma_context *, ma_enum_devices_callback_proc, void *) { return MA_SUCCESS; }
    ma_result onGetInfo(ma_context *, ma_device_type, const ma_device_id *, ma_device_info *info)
    {
        ma_strncpy_s(info->name, sizeof(info->name), "test", (size_t)-1);
        info->isDefault = MA_TRUE;
        return MA_SUCCESS;
    }
    ma_result onContextInit(ma_context *, const ma_context_config *, ma_backend_callbacks *callbacks)
    {
        // A write callback and no data loop: miniaudio's worker thread runs
        // the device (ma_device_audio_thread__default_read_write()).
        callbacks->onContextUninit = onContextUninit;
        callbacks->onContextEnumerateDevices = onEnumerate;
        callbacks->onContextGetDeviceInfo = onGetInfo;
        callbacks->onDeviceInit = onDeviceInit;
        callbacks->onDeviceUninit = onDeviceNoop;
        callbacks->onDeviceStart = onDeviceNoop;
        callbacks->onDeviceStop = onDeviceNoop;
        callbacks->onDeviceWrite = onDeviceWrite;
        return MA_SUCCESS;
    }

    // Holds the worker in the data callback, once, when armed.
    struct Hold
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool armed = false;
        bool held = false;
        bool released = false;
    } gHold;

    // Written in the length by the held callback: not a length the buffer
    // (kPeriod frames) can have.
    constexpr ma_uint32 kMark = 12345;

    void onData(ma_device *device, void *output, const void *, ma_uint32 frameCount)
    {
        std::memset(output, 0, frameCount * ma_get_bytes_per_frame(device->playback.format, device->playback.channels));
        std::unique_lock<std::mutex> lock(gHold.mutex);
        if (!gHold.armed)
            return;
        gHold.armed = false;
        device->playback.intermediaryBufferLen = kMark;
        gHold.held = true;
        gHold.changed.notify_all();
        gHold.changed.wait(lock, [] { return gHold.released; });
    }

    struct Device
    {
        ma_context context;
        ma_device device;
        bool ok = false;

        Device()
        {
            ma_context_config contextConfig = ma_context_config_init();
            contextConfig.custom.onContextInit = onContextInit;
            ma_backend backends[] = {ma_backend_custom};
            if (ma_context_init(backends, 1, &contextConfig, &context) != MA_SUCCESS)
                return;
            ma_device_config config = ma_device_config_init(ma_device_type_playback);
            config.playback.format = ma_format_f32;
            config.playback.channels = 2;
            config.sampleRate = 48000;
            config.periodSizeInFrames = kPeriod;
            config.periods = 2;
            config.dataCallback = onData;
            if (ma_device_init(&context, &config, &device) != MA_SUCCESS)
            {
                ma_context_uninit(&context);
                return;
            }
            ok = true;
        }
        ~Device()
        {
            if (!ok)
                return;
            ma_device_uninit(&device);
            ma_context_uninit(&context);
        }
    };

    bool waitFor(const std::function<bool()> &condition, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!condition())
        {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(100us);
        }
        return true;
    }

    // Starts the device and lets one write fail: the worker stops it by
    // itself and leaves a signal on stopEvent. Returns false if the device
    // did not stop.
    bool stopByItself(ma_device *device)
    {
        if (ma_device_start(device) != MA_SUCCESS)
            return false;
        std::this_thread::sleep_for(2ms);
        gFailNextWrite = true;
        return waitFor([&] { return ma_device_get_state(device) == ma_device_state_stopped; }, 2000ms);
    }

    // Holds the worker in the data callback, runs [stop] on another thread
    // and returns whether the stop emptied the intermediary buffer while the
    // worker was still in the callback. Checks that the device has stopped
    // when [stop] returns.
    bool emptiesBufferUnderWorker(ma_device *device, const std::function<void(ma_device *)> &stop)
    {
        {
            std::unique_lock<std::mutex> lock(gHold.mutex);
            gHold.armed = true;
            gHold.held = false;
            gHold.released = false;
            if (!gHold.changed.wait_for(lock, 2s, [] { return gHold.held; }))
            {
                gHold.armed = false;
                check(false, "the worker called the data callback");
                return false;
            }
        }
        std::thread stopper([&] { stop(device); });
        // The stop has begun once the device is no longer started. An early
        // return then empties the buffer within microseconds: give it far
        // more.
        const bool stopping = waitFor([&] { return ma_device_get_state(device) != ma_device_state_started; }, 2000ms);
        check(stopping, "the stop set the device stopping");
        bool emptied = false;
        if (stopping)
            emptied = waitFor([&] { return device->playback.intermediaryBufferLen != kMark; }, 200ms);
        {
            std::lock_guard<std::mutex> lock(gHold.mutex);
            gHold.released = true;
        }
        gHold.changed.notify_all();
        stopper.join();
        check(ma_device_get_state(device) == ma_device_state_stopped, "the device is stopped when the stop returns");
        return emptied;
    }

    void stopDevice(ma_device *device) { soloud_device_stop::stopDevice(device); }
    // A stop miniaudio makes itself (WASAPI's, when the device is unplugged).
    void plainStop(ma_device *device) { ma_device_stop(device); }

    // Without a stop the device made by itself, a stop waits for the worker:
    // the hold shows that.
    void testStopWaitsForWorker()
    {
        std::printf("a stop waits for the worker\n");
        Device d;
        check(d.ok, "the device opened");
        if (!d.ok)
            return;
        check(soloud_device_stop::startDevice(&d.device) == MA_SUCCESS, "the device started");
        check(!emptiesBufferUnderWorker(&d.device, stopDevice),
              "stopDevice() empties the buffer only once the worker has stopped");
        check(soloud_device_stop::startDevice(&d.device) == MA_SUCCESS, "the device started again");
        check(!emptiesBufferUnderWorker(&d.device, plainStop),
              "ma_device_stop() empties the buffer only once the worker has stopped");
    }

    // After the device stopped by itself and miniaudio started it again,
    // stopDevice() still waits for the worker.
    void testStopAfterStopByItself()
    {
        std::printf("stopDevice() after the device stopped by itself\n");
        Device d;
        check(d.ok, "the device opened");
        if (!d.ok)
            return;
        check(stopByItself(&d.device), "the device stopped by itself");
        // As miniaudio restarts a device itself: no drain after this start.
        check(ma_device_start(&d.device) == MA_SUCCESS, "the device started again");
        check(!emptiesBufferUnderWorker(&d.device, stopDevice),
              "stopDevice() empties the buffer only once the worker has stopped");
        for (int i = 0; i < 3; ++i)
        {
            check(ma_device_start(&d.device) == MA_SUCCESS, "the device started again");
            check(!emptiesBufferUnderWorker(&d.device, stopDevice),
                  "a later stopDevice() empties the buffer only once the worker has stopped");
        }
    }

    // After the device stopped by itself and startDevice() started it again,
    // a stop of miniaudio's own waits for the worker too.
    void testStartAfterStopByItself()
    {
        std::printf("startDevice() after the device stopped by itself\n");
        Device d;
        check(d.ok, "the device opened");
        if (!d.ok)
            return;
        check(stopByItself(&d.device), "the device stopped by itself");
        check(soloud_device_stop::startDevice(&d.device) == MA_SUCCESS, "the device started again");
        check(!emptiesBufferUnderWorker(&d.device, plainStop),
              "ma_device_stop() after startDevice() empties the buffer only once the worker has stopped");
    }

    // Stops and starts, each start after a stop the device made by itself,
    // as the report of #663 ran them: the length of the intermediary buffer
    // never leaves the buffer. Under ASan, a read past it fails the test.
    void testManyStops()
    {
#if defined(_WIN32)
        // Sleeps last a millisecond or more on Windows (and under Wine).
        constexpr int kRounds = 300;
#else
        constexpr int kRounds = 1500;
#endif
        std::printf("%d stops after stops the device made by itself\n", kRounds);
        Device d;
        check(d.ok, "the device opened");
        if (!d.ok)
            return;
        int wrong = 0;
        int notStopped = 0;
        for (int i = 0; i < kRounds; ++i)
        {
            if (!stopByItself(&d.device))
            {
                check(false, "the device stopped by itself");
                return;
            }
            // Half the starts as miniaudio's own, without a drain.
            const ma_result started = (i % 2 == 0) ? ma_device_start(&d.device)
                                                   : soloud_device_stop::startDevice(&d.device);
            if (started != MA_SUCCESS)
            {
                check(false, "the device started again");
                return;
            }
            std::this_thread::sleep_for(100us);
            soloud_device_stop::stopDevice(&d.device);
            if (ma_device_get_state(&d.device) != ma_device_state_stopped)
                ++notStopped;
            if (d.device.playback.intermediaryBufferLen > d.device.playback.intermediaryBufferCap)
                ++wrong;
        }
        if (wrong != 0)
            std::printf("  the length was past the buffer after %d stops\n", wrong);
        check(wrong == 0, "the intermediary buffer's length stays within the buffer");
        check(notStopped == 0, "every stopDevice() returns with the device stopped");
    }

    // Stops, each with the device failing right before it: some fail while
    // ma_device_stop() sets the state to stopping, over the worker's
    // "stopped". stopDevice() must still leave the device stopped.
    void testStopAsTheDeviceStopsByItself()
    {
        constexpr int kStops = 2000;
        std::printf("%d stops as the device stops by itself\n", kStops);
        Device d;
        check(d.ok, "the device opened");
        if (!d.ok)
            return;
        for (int i = 0; i < kStops; ++i)
        {
            if (ma_device_get_state(&d.device) == ma_device_state_stopped &&
                soloud_device_stop::startDevice(&d.device) != MA_SUCCESS)
            {
                check(false, "the device started again");
                return;
            }
            gFailOnCue = cueArmed;
            if (!waitFor([] { return gFailOnCue.load() == cueWaiting; }, 2000ms))
            {
                gFailOnCue = cueOff;
                check(false, "the worker wrote");
                return;
            }
            gFailOnCue = cueGo;
            // Moves the stop a little against the worker's stop.
            for (int k = 0; k < i % 200; ++k)
                (void)ma_device_get_state(&d.device);
            bool stillStopping = false;
            soloud_device_stop::stopDevice(&d.device, &stillStopping);
            if (stillStopping || ma_device_get_state(&d.device) != ma_device_state_stopped)
            {
                std::printf("  stop %d left the device in state %d\n", i + 1,
                            (int)ma_device_get_state(&d.device));
                check(false, "every stopDevice() leaves the device stopped");
                return;
            }
        }
    }
} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testStopWaitsForWorker();
    testStopAfterStopByItself();
    testStartAfterStopByItself();
    testManyStops();
    testStopAsTheDeviceStopsByItself();
    if (gFailures != 0)
    {
        std::printf("FAILED: %d check(s)\n", gFailures);
        return 1;
    }
    std::printf("All device stop tests passed\n");
    return 0;
}
