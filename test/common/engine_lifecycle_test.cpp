// Standalone native regression tests for FlutterEngine lifecycle ownership.
//
// The native engine is process-global: one Player, one output device, one
// lifecycle scheduler, and Dart callable pointers held both globally and inside
// every buffer-backed sound. The Dart isolate that drives it belongs to a
// single FlutterEngine, which can go away while the process keeps running -- a
// cached engine behind audio_service, an add-to-app host destroying an engine,
// or a hot restart swapping the isolate underneath a live engine. The Android
// plugin bridges those transitions into the two entry points exercised here:
//
//   clearDartCallbackRegistrationsForEngine()  (hot restart, and detach)
//   requestEngineTeardownForEngine()           (engine destroy)
//
// What these tests pin down:
//
//   * retirement makes *every* callable inert synchronously -- the four global
//     ones and the per-BufferStream/PullBufferStream ones, which no retirement
//     can afford to walk to. The per-source ones are driven through the real
//     dispatchers the audio thread uses, not a stand-in;
//   * a replacement engine's registration does not resurrect a retired
//     engine's sources;
//   * callback ownership and lifecycle ownership are separate, so an engine
//     that owns the callables but not the claim retires its own callables and
//     still cannot dispose the engine that replaced it;
//   * a teardown queued by a destroyed engine cannot dispose or disturb the
//     engine that claimed after it;
//   * an engine destroyed while its initialization is parked inside the device
//     open still ends up with nothing left running;
//   * both hooks return promptly while init_deinit_mutex is held by an
//     unrelated operation -- they run on Android's platform thread, where
//     waiting for a device operation is an ANR;
//   * retirement stops the visualizations without holding the gate their
//     worker dispatches through, so it cannot deadlock against a dispatch,
//     and does not stop what a registration claimed meanwhile started;
//   * a visualization has one packet in flight to Dart at a time;
//   * a mixer capture posts to the port of the isolate whose start was
//     admitted; a port that refuses (its isolate ended) leaves the capture to
//     the next start, and a refused start leaves the running capture's port
//     alone;
//   * a stopped capture's tail is copied before another isolate's start can
//     replace the ring, a stop for a superseded capture leaves the newer one
//     running, and the WAV header is copied under the same lock;
//   * duplicate destroy/detach notifications tear down exactly once;
//   * loadFile() decodes without the lifecycle locks, so disposing sounds or
//     the engine never waits for a decode, and a sound decoded for an engine
//     that was torn down meanwhile is dropped;
//   * an M4A loaded with LoadMode.disk streams (one decoder worker per voice)
//     and disposing it, or the engine, never waits for those workers;
//   * disposeSound() and disposeAllSound(), which Dart calls synchronously on
//     the UI thread, return promptly with the sound's voices stopped and its
//     hash gone while a device start, stop, change or scheduler-driven start
//     is parked mid-flight -- including one parked inside the backend call --
//     and while an initialization holds the lifecycle locks across its
//     device open;
//   * a teardown waits for a pinned device operation without making the
//     dispose calls wait, refuses device operations that arrive meanwhile,
//     and leaves nothing a refused dispose could apply to a later engine
//     whose sound reuses the hash;
//   * a teardown waits for a control call (setVolume(), seek(), play(), ...)
//     that has pinned the Player, and refuses the ones that arrive meanwhile.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/engine_lifecycle_test.sh

#include "audiobuffer/metadata_ffi.h"
#include "device_lifecycle_test_hooks.h"
#include "enums.h"
#include "mixeroutput/mixer_output.h"
#include "native_stream/native_stream_source.h"

#include "../support/temp_dir.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C"
{
    void prepareEngineInit(int64_t owner_engine_id);
    enum PlayerErrors initEngine(int deviceID, unsigned int sampleRate,
                                 unsigned int bufferSize, unsigned int channels,
                                 unsigned int lowLatency,
                                 unsigned int devicePeriodFrames,
                                 unsigned int renderAheadFrames);
    void dispose();
    int isInited();
    void setDartEventCallback(void (*voice_ended)(unsigned int, double),
                              void (*file_loaded)(enum PlayerErrors *, char *,
                                                  unsigned int *, uint64_t *),
                              void (*state_changed)(enum PlayerStateEvents *),
                              int64_t owner_engine_id);
    bool setMixerOutputCallbackForEngine(void (*callback)(unsigned char *,
                                                          uint64_t),
                                         int64_t owner_engine_id);
    enum PlayerErrors startMixerCapture(int format, int sampleRate, int channels,
                                        int bufferSizeBytes,
                                        int notificationThresholdBytes,
                                        int chunkPCMFrames);
    void stopMixerCapture();
    enum PlayerErrors startMixerCaptureOnPort(
        int format, int sampleRate, int channels, int bufferSizeBytes,
        int notificationThresholdBytes, int chunkPCMFrames,
        unsigned int *captureId, void *apiData, int64_t port,
        int64_t ownerEngineId);
    unsigned int getMixerCaptureId();
    unsigned char *takeMixerOutputPacket(unsigned char *token,
                                         unsigned int *captureId,
                                         size_t *length);
    unsigned char *stopMixerCaptureAndDrain(unsigned int captureId,
                                            size_t *chunkBytes,
                                            size_t *length);
    int getMixerCaptureAvailableBytes();
    int getMixerCaptureBufferSize();
    int getMixerCaptureReadOffset();
    unsigned char *getMixerCaptureBufferPointer();
    unsigned char *getMixerOutputWavHeader();
    void nativeFree(void *pointer);
    int isMixerCaptureRunning();
    bool setVisualizationCallbackForEngine(dartVisualizationCallback_t callback,
                                           int64_t owner_engine_id);
    void visualizationPacketDone(float *packet);
    enum PlayerErrors setVisualizationEnabled(bool enabled, int windowSize,
                                              int kind, int channel);
    int getVisualizationEnabled();
    unsigned int createBus();
    enum PlayerErrors busPlayOnEngine(unsigned int busId, float volume,
                                      bool paused, unsigned int *handle);
    enum PlayerErrors busSetVisualizationEnabled(unsigned int busId,
                                                 bool enabled, int windowSize,
                                                 int kind, int channel);
    int busGetVisualizationEnabled(unsigned int busId);
    bool clearDartCallbackRegistrationsForEngine(int64_t engine_id);
    bool requestEngineTeardownForEngine(int64_t engine_id);
    void retireDartCallbacksFinalizer(void *token);
    void requestEngineShutdown();
    uint64_t currentEngineShutdownEpoch();
    bool prepareEngineInitForRequest(int64_t owner_engine_id,
                                     uint64_t shutdown_epoch);
    enum PlayerErrors setPullBufferStream(
        unsigned int *hash, unsigned int bufferSizeBytes,
        double bufferTriggerPosition, unsigned int sampleRate,
        unsigned int channels, int format, uint64_t audioSizeBytes,
        dartOnBufferingCallback_t onBufferingCallback,
        dartOnMetadataCallback_t onMetadataCallback,
        dartOnMoreDataIsNeededCallback_t onMoreDataIsNeededCallback,
        dartOnAudioDurationCallback_t onAudioDurationCallback);

    void loadFile(char *completeFileName, bool loadIntoMem, uint64_t counter);
    enum PlayerErrors loadMem(char *uniqueName, unsigned char *buffer,
                              int length, int loadIntoMem, unsigned int *hash);
    void disposeSound(unsigned int soundHash);
    void disposeAllSound();
    enum PlayerErrors loadWaveform(int waveform, bool superWave, float scale,
                                   float detune, unsigned int *hash);
    enum PlayerErrors play(unsigned int soundHash, unsigned int busId,
                           float volume, float pan, bool paused, bool looping,
                           double loopingStartAt, double loopingEndAt,
                           int loopingStartOffsetAt, int loopingEndOffsetAt,
                           float scale, unsigned int *handle);
    double getLength(unsigned int soundHash);
    enum PlayerErrors stop(unsigned int handle);
    enum PlayerErrors setPause(unsigned int handle, bool pause);
    enum PlayerErrors seek(unsigned int handle, float time);
    double getPosition(unsigned int handle);
    double getVolume(unsigned int handle);
    enum PlayerErrors setVolume(unsigned int handle, float volume);
    int countAudioSource(unsigned int soundHash);
    void set3dListenerPosition(float posX, float posY, float posZ);
    enum PlayerErrors changeDevice(int deviceID);
    enum PlayerErrors startAudioDevice();
    enum PlayerErrors stopAudioDevice(unsigned int force);

    // Test-only hooks (SOLOUD_LIFECYCLE_TEST_HOOKS).
    void soloudTestLockInitDeinit();
    void soloudTestUnlockInitDeinit();
    void soloudTestInvokeStateChanged(unsigned int state);
    bool soloudTestInvokeStreamCallbacks(unsigned int hash);
    int soloudTestPlayerIsInited();
    int soloudTestCallbacksAreLive();
    void soloudTestInvokeMixerOutput();
    void soloudTestArmInitBarrier();
    void soloudTestWaitInitBarrierReached();
    void soloudTestReleaseInitBarrier();
    int soloudTestSoundCount();
    int soloudTestEngineTeardownCompletedCount();
    int soloudTestRefusedPlayerPins();
    int soloudTestSoundIsLoaded(unsigned int hash);
    int soloudTestVoiceIsValid(unsigned int handle);
}

namespace SoLoud
{
    // The backend's own notification path, as an OS interruption takes it.
    // Declared here rather than by including soloud_internal.h.
    void miniaudio_debugTriggerAudioInterruption(bool aBegan);
}

namespace
{

constexpr int64_t kEngineA = 1001;
constexpr int64_t kEngineB = 1002;
constexpr int64_t kNoEngineId = -1;

// Whether this is a sanitizer build, where everything runs several times
// slower and a thread can lose the CPU for a long time.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define SOLOUD_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#define SOLOUD_TEST_SANITIZED 1
#endif
#endif

// A lifecycle hook takes one uncontended lock and does a handful of stores. The
// number this excludes is the one that matters: the seconds a device stop, a
// scheduler join or a decode can take while init_deinit_mutex is held. (Where
// the test parks that holder until the measured call has returned, a call that
// waited for it would never return at all, and the watchdog reports it.)
#ifdef SOLOUD_TEST_SANITIZED
constexpr long long kPlatformThreadBudgetMs = 1000;
#else
constexpr long long kPlatformThreadBudgetMs = 100;
#endif

// How long to wait for something another thread is due to do. Only a failing
// run waits this long: on a loaded machine (a parallel ctest run on a CI
// runner, a sanitizer build) the device thread can be starved for seconds.
constexpr int kWaitMs = 20000;

int gFailures = 0;
int gAssertions = 0;

#define EXPECT(condition, format, ...)                                    \
    do                                                                    \
    {                                                                     \
        ++gAssertions;                                                    \
        if (!(condition))                                                 \
        {                                                                 \
            ++gFailures;                                                  \
            std::fprintf(stderr, "  FAIL [%s:%d] " format "\n", __FILE__, \
                         __LINE__, ##__VA_ARGS__);                        \
        }                                                                 \
    } while (0)

std::atomic<int> gVoiceEndedCalls{0};
std::atomic<int> gFileLoadedCalls{0};
std::atomic<int> gStateChangedCalls{0};
std::atomic<int> gStreamCallbackCalls{0};
std::atomic<int> gMixerOutputCalls{0};
std::atomic<int> gEngineVisualizationPackets{0};
std::atomic<int> gBusVisualizationPackets{0};
std::atomic<bool> gHoldNextEngineVisualization{false};
std::atomic<bool> gHoldingEngineVisualization{false};
std::atomic<int> gLastFileLoadedError{-1};
std::atomic<unsigned int> gLastFileLoadedHash{0};

// Stand-ins for the Dart trampolines. Native code owns the pointers it hands
// over, exactly as the real callables do.
void onVoiceEnded(unsigned int, double) { ++gVoiceEndedCalls; }

void onFileLoaded(enum PlayerErrors *error, char *name, unsigned int *hash,
                  uint64_t *counter)
{
    gLastFileLoadedError = *error;
    gLastFileLoadedHash = *hash;
    std::free(error);
    std::free(name);
    std::free(hash);
    std::free(counter);
    ++gFileLoadedCalls;
}

void onStateChanged(enum PlayerStateEvents *state)
{
    std::free(state);
    ++gStateChangedCalls;
}

/// Claims and frees each packet, as the Dart listener does: unclaimed
/// packets fill the bounded pending queue.
void onMixerOutput(unsigned char *token, uint64_t)
{
    ++gMixerOutputCalls;
    unsigned int captureId = 0;
    size_t length = 0;
    nativeFree(takeMixerOutputPacket(token, &captureId, &length));
}

// Stand-in for the Dart event loop a NativeCallable.listener posts to. The
// visualization callable only queues its packet; this thread reports it done,
// later and never on the thread that dispatched it, as Dart does. While held,
// packets are kept instead, as by an isolate that has fallen behind.
std::mutex gDartLoopMutex;
std::condition_variable gDartLoopWake;
std::vector<std::pair<int32_t, float *>> gDartLoopQueue;
std::vector<std::pair<int32_t, float *>> gHeldPackets;
bool gHoldPackets = false;
bool gDartLoopStop = false;

void runDartLoop()
{
    std::unique_lock<std::mutex> lock(gDartLoopMutex);
    while (true)
    {
        gDartLoopWake.wait(lock, []
                           { return gDartLoopStop || !gDartLoopQueue.empty(); });
        if (gDartLoopQueue.empty())
            return;
        std::vector<std::pair<int32_t, float *>> batch;
        batch.swap(gDartLoopQueue);
        if (gHoldPackets)
        {
            gHeldPackets.insert(gHeldPackets.end(), batch.begin(), batch.end());
            continue;
        }
        lock.unlock();
        for (const auto &packet : batch)
            visualizationPacketDone(packet.second);
        lock.lock();
    }
}

/// Stop or resume reporting packets done. Resuming reports the held ones.
void holdVisualizationPackets(bool hold)
{
    std::vector<std::pair<int32_t, float *>> held;
    {
        std::lock_guard<std::mutex> lock(gDartLoopMutex);
        gHoldPackets = hold;
        if (!hold)
            held.swap(gHeldPackets);
    }
    for (const auto &packet : held)
        visualizationPacketDone(packet.second);
}

/// Packets of the engine output ([bus] false) or of a bus kept unreported.
int heldPackets(bool bus)
{
    std::lock_guard<std::mutex> lock(gDartLoopMutex);
    int count = 0;
    for (const auto &packet : gHeldPackets)
    {
        if ((packet.first != 0) == bus)
            ++count;
    }
    return count;
}

/// When armed, holds the next engine-output packet -- and with it the gate,
/// shared -- long enough for a retirement to queue up behind it.
void onVisualization(int32_t sourceId, int32_t, float *data, int32_t, int32_t)
{
    {
        std::lock_guard<std::mutex> lock(gDartLoopMutex);
        gDartLoopQueue.emplace_back(sourceId, data);
    }
    gDartLoopWake.notify_one();
    if (sourceId != 0)
    {
        ++gBusVisualizationPackets;
        return;
    }
    ++gEngineVisualizationPackets;
    bool armed = true;
    if (gHoldNextEngineVisualization.compare_exchange_strong(armed, false))
    {
        gHoldingEngineVisualization = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void onBuffering(bool, unsigned int, double) { ++gStreamCallbackCalls; }
void onMetadata(struct AudioMetadataFFI *metadata)
{
    ++gStreamCallbackCalls;
    free(metadata);
}
void onMoreDataIsNeeded(uint64_t) { ++gStreamCallbackCalls; }
void onAudioDuration(double) { ++gStreamCallbackCalls; }

void registerCallbacksFor(int64_t engineId)
{
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, engineId);
}

/// How many times one dispatch through the global state-changed bridge reached
/// a callable: 1 while it is live, 0 once it has been retired.
int stateChangedDelta()
{
    const int before = gStateChangedCalls.load();
    soloudTestInvokeStateChanged(0);
    return gStateChangedCalls.load() - before;
}

/// Whether one dispatch through the function MixerOutput holds reached the
/// published mixer callable.
int mixerOutputDelta()
{
    const int before = gMixerOutputCalls.load();
    soloudTestInvokeMixerOutput();
    return gMixerOutputCalls.load() - before;
}

/// Stands in for the VM's Dart_PostInteger: records the packet tokens each
/// native port is sent (a 0 is a probe, which Dart ignores), and refuses
/// posts to a closed port, as the VM does once the isolate that owned the
/// port has ended.
std::mutex gPortMutex;
std::map<int64_t, std::vector<int64_t>> gPortMessages;
std::vector<int64_t> gRefusedMessages;
std::set<int64_t> gClosedPorts;

bool fakePostInteger(int64_t port, int64_t message)
{
    std::lock_guard<std::mutex> lock(gPortMutex);
    if (gClosedPorts.count(port) != 0)
    {
        if (message != 0)
            gRefusedMessages.push_back(message);
        return false;
    }
    if (message != 0)
        gPortMessages[port].push_back(message);
    return true;
}

/// The table NativeApi.initializeApiDLData points to (major version 2).
struct FakeApiEntry
{
    const char *name;
    void (*function)();
};
struct FakeApi
{
    int major;
    int minor;
    const FakeApiEntry *functions;
};
const FakeApiEntry kFakeApiEntries[] = {
    {"Dart_PostCObject", nullptr},
    {"Dart_PostInteger", reinterpret_cast<void (*)()>(fakePostInteger)},
    {nullptr, nullptr},
};
FakeApi gFakeApi{2, 5, kFakeApiEntries};

constexpr int64_t kPortA = 0x5150001;
constexpr int64_t kPortB = 0x5150002;
constexpr int64_t kPortC = 0x5150003;

void resetPorts()
{
    std::lock_guard<std::mutex> lock(gPortMutex);
    gPortMessages.clear();
    gRefusedMessages.clear();
    gClosedPorts.clear();
}

size_t messagesTo(int64_t port)
{
    std::lock_guard<std::mutex> lock(gPortMutex);
    return gPortMessages[port].size();
}

size_t refusedMessages()
{
    std::lock_guard<std::mutex> lock(gPortMutex);
    return gRefusedMessages.size();
}

void closePort(int64_t port)
{
    std::lock_guard<std::mutex> lock(gPortMutex);
    gClosedPorts.insert(port);
}

/// Claims every packet [port] was sent, as the isolate behind it does.
/// Returns how many held [bytes] bytes of capture [captureId], and sets
/// [claimed] to how many could be claimed at all.
size_t claimFromPort(int64_t port, unsigned int captureId, size_t bytes,
                     size_t &claimed)
{
    std::vector<int64_t> messages;
    {
        std::lock_guard<std::mutex> lock(gPortMutex);
        messages.swap(gPortMessages[port]);
    }
    size_t matching = 0;
    claimed = 0;
    for (int64_t message : messages)
    {
        unsigned int id = 0;
        size_t length = 0;
        unsigned char *packet = takeMixerOutputPacket(
            reinterpret_cast<unsigned char *>(static_cast<uintptr_t>(message)),
            &id, &length);
        if (packet == nullptr)
            continue;
        ++claimed;
        if (id == captureId && length == bytes)
            ++matching;
        nativeFree(packet);
    }
    return matching;
}

/// How many of a real PullBufferStream's four callables one dispatch reached.
/// Goes through the same dispatchers the audio thread calls, and is measured as
/// a delta because creating the stream already fires some of them.
int streamCallDelta(unsigned int hash)
{
    const int before = gStreamCallbackCalls.load();
    if (!soloudTestInvokeStreamCallbacks(hash))
        return -1;
    return gStreamCallbackCalls.load() - before;
}

/// Fails the run rather than letting it hang forever.
///
/// The failure mode these lifecycle tests guard against is not always a wrong
/// answer: unserialized capture stops join the same thread twice and wedge, and
/// a wedged suite in CI is worse than a failing one. Nothing here should take
/// anywhere near this long.
void startWatchdog(int limitSeconds)
{
    std::thread(
        [limitSeconds]
        {
            std::this_thread::sleep_for(std::chrono::seconds(limitSeconds));
            std::fprintf(stderr,
                         "\n  FAIL: watchdog fired after %ds -- the suite is "
                         "wedged, which is itself the bug.\n",
                         limitSeconds);
            std::fflush(stderr);
            std::fflush(stdout);
            std::_Exit(1);
        })
        .detach();
}

template <typename Predicate>
bool waitFor(Predicate predicate, int timeoutMs = kWaitMs)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

long long millisSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start)
        .count();
}

/// Every test starts from a process with no engine and no lifecycle claim.
void resetGlobalState()
{
    dispose();
    holdVisualizationPackets(false);
    gVoiceEndedCalls = 0;
    gFileLoadedCalls = 0;
    gLastFileLoadedError = -1;
    gLastFileLoadedHash = 0;
    gStateChangedCalls = 0;
    gStreamCallbackCalls = 0;
    gMixerOutputCalls = 0;
    gEngineVisualizationPackets = 0;
    gBusVisualizationPackets = 0;
    gHoldNextEngineVisualization = false;
    gHoldingEngineVisualization = false;
}

bool initEngineAs(int64_t engineId)
{
    prepareEngineInit(engineId);
    return initEngine(-1, 44100, 2048, 2, 0, 0, 0) == noError;
}

/// Create a PullBufferStream holding all four Dart callables. Returns 0 on
/// failure.
unsigned int createPullStream()
{
    unsigned int hash = 0;
    const PlayerErrors error = setPullBufferStream(
        &hash, 1024 * 64, 0.5, 44100, 2, static_cast<int>(BufferType::PCM_S16LE),
        1024 * 1024, onBuffering, onMetadata, onMoreDataIsNeeded,
        onAudioDuration);
    return error == noError ? hash : 0;
}

/// A short silent 16-bit PCM WAV file.
std::vector<unsigned char> makeWavBytes()
{
    const uint32_t dataBytes = 44100 * 2 * 2 / 10; // 100 ms, stereo
    std::vector<unsigned char> wav(44 + dataBytes, 0);
    auto put32 = [&wav](size_t at, uint32_t v)
    { std::memcpy(wav.data() + at, &v, 4); };
    auto put16 = [&wav](size_t at, uint16_t v)
    { std::memcpy(wav.data() + at, &v, 2); };
    std::memcpy(wav.data(), "RIFF", 4);
    put32(4, 36 + dataBytes);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 1);
    put16(22, 2);
    put32(24, 44100);
    put32(28, 44100 * 2 * 2);
    put16(32, 4);
    put16(34, 16);
    std::memcpy(wav.data() + 36, "data", 4);
    put32(40, dataBytes);
    return wav;
}

std::string writeWavFile()
{
    // The system temp directory on every platform (there is no /tmp on
    // Windows); one directory per run.
    static const std::string dir = makeTestTempDir("soloud_lifecycle_test");
    if (dir.empty())
        return std::string();
    std::string path = dir + "/soloud_lifecycle_test_load.wav";
    const std::vector<unsigned char> wav = makeWavBytes();
    FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr)
        return std::string();
    std::fwrite(wav.data(), 1, wav.size(), f);
    std::fclose(f);
    return path;
}

/// Start a loadFile() on a worker, as Dart does, and park it inside its decode.
std::thread startParkedLoad(std::string &path)
{
    soloud_test::armBarrier(soloud_test::DeviceBarrier::soundDecodeEntered);
    std::thread loader([&path] { loadFile(&path[0], false, 1); });
    soloud_test::waitBarrierReached(
        soloud_test::DeviceBarrier::soundDecodeEntered);
    return loader;
}

void releaseParkedLoad(std::thread &loader)
{
    soloud_test::releaseBarrier(soloud_test::DeviceBarrier::soundDecodeEntered);
    loader.join();
}

// ---------------------------------------------------------------------------

/// Hot restart keeps the same FlutterEngine -- same engine id, same lifecycle
/// claim -- and replaces only the isolate. Every callable must go inert
/// immediately, including the ones living inside sounds, which is the part a
/// retirement cannot afford to walk to. The engine stays claimed, because the
/// new isolate's init() is what disposes the stale engine.
void testHotRestartRetiresEveryCallable()
{
    std::printf("hot restart retires every callable, sources included\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    const unsigned int hash = createPullStream();
    EXPECT(hash != 0, "a pull buffer stream should be created");

    EXPECT(stateChangedDelta() == 1,
           "a registered global callable should be invoked");
    EXPECT(streamCallDelta(hash) == 4,
           "all four registered stream callables should be invoked");

    EXPECT(clearDartCallbackRegistrationsForEngine(kEngineA),
           "the owning engine should be allowed to retire its callables");

    EXPECT(soloudTestCallbacksAreLive() == 0,
           "nothing may be live once the owner has retired");
    EXPECT(stateChangedDelta() == 0,
           "a retired global callable must never be invoked again");
    EXPECT(streamCallDelta(hash) == 0,
           "retired stream callables must never be invoked again -- these are "
           "the ones the audio thread calls, and the isolate is gone");

    // The claim survived the restart, so a later destroy of the same
    // FlutterEngine is still accepted.
    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "hot restart must not release the lifecycle claim");

    resetGlobalState();
}

/// The NativeFinalizer callback retires every callable immediately on isolate death.
void testFinalizerRetiresEveryCallable()
{
    std::printf("native finalizer retires every callable on isolate teardown\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    const unsigned int hash = createPullStream();
    EXPECT(hash != 0, "a pull buffer stream should be created");
    EXPECT(stateChangedDelta() == 1,
           "a registered global callable should be invoked");

    retireDartCallbacksFinalizer(reinterpret_cast<void *>(static_cast<intptr_t>(kEngineA)));

    EXPECT(soloudTestCallbacksAreLive() == 0,
           "nothing may be live once the finalizer has run");
    EXPECT(stateChangedDelta() == 0,
           "a retired global callable must never be invoked after finalizer");
    EXPECT(streamCallDelta(hash) == 0,
           "stream callables must never be invoked after finalizer");

    resetGlobalState();
}

/// A replacement engine publishes its own registration while a retired engine's
/// sources are still in the Player. Those sources must stay dead: their
/// callables belong to an isolate that no longer exists.
void testReplacementDoesNotResurrectRetiredSources()
{
    std::printf("a new registration does not resurrect retired sources\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    const unsigned int hash = createPullStream();
    EXPECT(hash != 0, "a pull buffer stream should be created");
    EXPECT(streamCallDelta(hash) == 4, "A's stream should be live");

    EXPECT(clearDartCallbackRegistrationsForEngine(kEngineA),
           "A should retire its own callables");

    // B claims and publishes. A's sound object is still in the Player, still
    // holding A's now-dangling callable pointers.
    prepareEngineInit(kEngineB);
    registerCallbacksFor(kEngineB);

    EXPECT(soloudTestCallbacksAreLive() == 1,
           "B's own registration should be live");
    EXPECT(streamCallDelta(hash) == 0,
           "A's stream callables must stay inert under B's registration");
    EXPECT(stateChangedDelta() == 1, "B's global callables should work");

    resetGlobalState();
}

/// A detaching engine must never retire somebody else's callables.
void testCallbackRetirementIsScopedToTheOwner()
{
    std::printf("callback retirement is scoped to the owning engine\n");
    resetGlobalState();

    prepareEngineInit(kEngineA);
    registerCallbacksFor(kEngineA);

    EXPECT(!clearDartCallbackRegistrationsForEngine(kEngineB),
           "a non-owner must not retire the current registration");
    EXPECT(stateChangedDelta() == 1,
           "the owner's callables must still be live");

    EXPECT(!clearDartCallbackRegistrationsForEngine(kNoEngineId),
           "the no-engine sentinel must never match an owner");

    resetGlobalState();
}

/// The regression behind the "retire callables even when teardown is refused"
/// rule. Engine A's initialization worker can win init_deinit_mutex after B has
/// already claimed, leaving A owning the callables and B owning the engine.
/// Destroying A must retire A's callables and leave B's engine alone.
void testCallbackOwnerDiffersFromLifecycleOwner()
{
    std::printf("callback owner may differ from lifecycle owner\n");
    resetGlobalState();

    prepareEngineInit(kEngineA);
    registerCallbacksFor(kEngineA);
    EXPECT(stateChangedDelta() == 1, "A's callables should start out live");

    // B claims the native engine while A's callables are still published.
    prepareEngineInit(kEngineB);

    EXPECT(!requestEngineTeardownForEngine(kEngineA),
           "A must not tear down the engine B now owns");
    EXPECT(stateChangedDelta() == 0,
           "A's callables must be retired even though its teardown was refused");
    EXPECT(requestEngineTeardownForEngine(kEngineB),
           "B's lifecycle claim must be intact");

    resetGlobalState();
}

/// Nothing is claimed, so there is nothing for a destroyed engine to tear down.
void testTeardownRefusedWithoutAClaim()
{
    std::printf("teardown is refused when nothing is claimed\n");
    resetGlobalState();

    EXPECT(!requestEngineTeardownForEngine(kEngineA),
           "an unclaimed engine has nothing to tear down");
    EXPECT(!requestEngineTeardownForEngine(kNoEngineId),
           "the no-engine sentinel must never be accepted");

    // An ordinary Dart deinit releases the claim, so a detach arriving
    // afterwards is a no-op rather than a second teardown.
    prepareEngineInit(kEngineA);
    dispose();
    EXPECT(!requestEngineTeardownForEngine(kEngineA),
           "dispose() must release the lifecycle claim");

    resetGlobalState();
}

/// The mixer callable is published on its own and re-published whenever capture
/// starts, so it needs its own ownership check and its own generation. It is
/// also the one callable a *worker* isolate publishes -- mixer capture is
/// documented as runnable from one via `SoLoudIsolate` -- and a worker cannot
/// read `PlatformDispatcher.engineId`, so it arrives with the no-engine
/// sentinel and no engine to check against.
void testMixerCallbackPublicationIsOwnerScoped()
{
    std::printf("mixer callback publication is owner scoped\n");
    resetGlobalState();

    prepareEngineInit(kEngineA);
    registerCallbacksFor(kEngineA);

    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kEngineA),
           "the owner should be allowed to publish the mixer callable");
    EXPECT(mixerOutputDelta() == 1, "the published callable should be invoked");

    EXPECT(!setMixerOutputCallbackForEngine(onMixerOutput, kEngineB),
           "a non-owner must not publish over the live registration");

    // A worker isolate: it cannot name its engine, but the registration it
    // belongs to is live, so it joins it.
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kNoEngineId),
           "a worker isolate should join the live registration");
    EXPECT(mixerOutputDelta() == 1,
           "a worker's callable should be invoked while its engine is live");

    EXPECT(clearDartCallbackRegistrationsForEngine(kEngineA),
           "A should retire its own callables");
    EXPECT(mixerOutputDelta() == 0,
           "the mixer callable must be inert once its registration is retired");
    EXPECT(!setMixerOutputCallbackForEngine(onMixerOutput, kEngineA),
           "publication must be refused after the registration is retired");

    resetGlobalState();
}

/// The regression this ownership model exists for, on the one callable a worker
/// isolate publishes. `onEngineWillDestroy()` fires while the engine is still
/// valid, so a capture isolate can still be running native calls across the
/// retirement boundary -- and it publishes with the no-engine sentinel, which
/// used to be an unconditional bypass. A callable it arms there must not come
/// back to life when a replacement engine claims the next generation.
void testStaleWorkerMixerCallbackCannotBeRevived()
{
    std::printf("a retired worker's mixer callable is never revived\n");
    resetGlobalState();

    // Engine A is live and a worker isolate publishes its capture callable.
    prepareEngineInit(kEngineA);
    registerCallbacksFor(kEngineA);
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kNoEngineId),
           "the worker should join A's live registration");
    EXPECT(mixerOutputDelta() == 1, "A's worker callable should be live");

    // A's FlutterEngine is being destroyed. The worker is still running.
    EXPECT(clearDartCallbackRegistrationsForEngine(kEngineA),
           "A's registration should be retired");

    // The worker races the destruction and re-arms its callable.
    EXPECT(!setMixerOutputCallbackForEngine(onMixerOutput, kNoEngineId),
           "a worker must not publish into a retired registration");
    EXPECT(mixerOutputDelta() == 0,
           "nothing should be reachable while no registration is live");

    // A replacement engine claims the next generation. The stale worker
    // callable must not inherit it.
    prepareEngineInit(kEngineB);
    registerCallbacksFor(kEngineB);
    EXPECT(mixerOutputDelta() == 0,
           "a stale worker callable must not be revived by B's generation");

    // B's own mixer callable works, so this is a targeted refusal and not a
    // wedged mixer path.
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kEngineB),
           "B should be able to publish its own mixer callable");
    EXPECT(mixerOutputDelta() == 1, "B's callable should be invoked");

    resetGlobalState();
}

/// The mixer notification thread invokes the callback MixerOutput holds while
/// two lifecycle paths replace it: engine teardown -- nothing stops a
/// FlutterEngine being destroyed with a capture still running, because there is
/// no Dart left to stop it first -- and a capture starting on another isolate,
/// which republishes independently. Both write what that thread is reading, so
/// the pointer has to be safe to publish concurrently, not merely ordered
/// around. Run under ThreadSanitizer this is the scenario that proves it.
void testTeardownDuringActiveMixerCapture()
{
    std::printf("teardown races an active mixer capture safely\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kEngineA),
           "the owner should publish its mixer callable");

    // Chunk mode on purpose: it advances the read offset itself, so the
    // notification thread keeps dispatching. Threshold mode latches after one
    // notification until a consumer advances the buffer, which would give the
    // reader a single read to race against.
    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_S16LE, 44100, 2,
                             /*bufferSizeBytes=*/64 * 1024,
                             /*notificationThresholdBytes=*/256,
                             /*chunkPCMFrames=*/2048) == noError,
           "the capture should start");
    EXPECT(isMixerCaptureRunning() == 1, "the capture should be running");

    // Wait for the notification thread to actually invoke the callback, so the
    // writes below land while it is reading rather than before it starts.
    // Generous timeouts: under a parallel ctest run the null backend's
    // thread can be starved for seconds. The loop below stops early.
    const bool dispatched = waitFor([] { return gMixerOutputCalls.load() > 0; },
                                    10000);

    // A worker isolate republishing its capture callable, in a tight loop, for
    // long enough that writes interleave with many reads. A burst that happens
    // to land between two reads would prove nothing.
    const int dispatchesBefore = gMixerOutputCalls.load();
    const auto raceDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(8000);
    while (std::chrono::steady_clock::now() < raceDeadline &&
           gMixerOutputCalls.load() - dispatchesBefore < 5)
    {
        setMixerOutputCallbackForEngine(onMixerOutput, kNoEngineId);
    }
    const int dispatchesDuringRace = gMixerOutputCalls.load() - dispatchesBefore;

    // The FlutterEngine is destroyed with the capture still running.
    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "the owning engine's teardown should be accepted");
    EXPECT(waitFor([] { return soloudTestPlayerIsInited() == 0; }),
           "the native engine should be disposed");
    EXPECT(isMixerCaptureRunning() == 0,
           "teardown should stop the capture it inherited");
    EXPECT(mixerOutputDelta() == 0,
           "the mixer callable must be inert after teardown");

    // Say what was actually exercised. A green run with no overlapping
    // dispatches would prove nothing about the concurrency, and this test only
    // earns its name under ThreadSanitizer.
    std::printf("  (%d dispatches raced the republish loop)\n",
                dispatchesDuringRace);
    EXPECT(dispatched && dispatchesDuringRace > 0,
           "the notification thread must dispatch while the callback is being "
           "republished, or this scenario tests nothing");

    resetGlobalState();
}

/// The capture ring is fed the mixer's own output: interleaved, at the
/// engine's channel count and sample rate. MixerOutput has no channel mixer
/// and no resampler, so a capture asking for another channel count would read
/// the device buffer with the wrong frame size (past its end, for more
/// channels), and one at another sample rate would be labelled with a rate
/// its samples are not at. Such a capture must be refused; the engine's own
/// format, given explicitly or as -1, still starts.
void testCaptureRefusesAFormatTheMixDoesNotProduce()
{
    std::printf("capture refuses a channel count or rate the mix does not "
                "produce\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kEngineA),
           "the owner should publish its mixer callable");

    struct Case
    {
        int sampleRate;
        int channels;
        const char *what;
    };
    const Case refused[] = {
        {44100, 8, "more channels than the engine mixes"},
        {44100, 1, "fewer channels than the engine mixes"},
        {22050, 2, "another sample rate than the engine's"},
    };
    for (const Case &c : refused)
    {
        const PlayerErrors error = startMixerCapture(
            MIXER_OUTPUT_PCM_F32LE, c.sampleRate, c.channels,
            /*bufferSizeBytes=*/256 * 1024,
            /*notificationThresholdBytes=*/4096, /*chunkPCMFrames=*/-1);
        EXPECT(error == invalidParameter,
               "a capture with %s (%d Hz, %d channels) should be refused, "
               "got error %d",
               c.what, c.sampleRate, c.channels, static_cast<int>(error));
        if (error == noError)
        {
            // Let the device feed it, so AddressSanitizer sees what it reads.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            stopMixerCapture();
        }
        EXPECT(isMixerCaptureRunning() == 0,
               "no capture should be left running (%s)", c.what);
    }

    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_F32LE, 44100, 2, 256 * 1024,
                             4096, -1) == noError,
           "a capture in the engine's own format should start");
    stopMixerCapture();
    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_F32LE, -1, -1, 256 * 1024,
                             4096, -1) == noError,
           "a capture following the engine's format (-1) should start");
    stopMixerCapture();

    resetGlobalState();

    // Without an engine there is no mix to capture, and no format to follow.
    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_F32LE, -1, -1, 256 * 1024,
                             4096, -1) == backendNotInited,
           "a capture without an engine should be refused");
    EXPECT(isMixerCaptureRunning() == 0,
           "no capture should run without an engine");
}

/// A NativeCallable belongs to its isolate, and invoking one after that isolate
/// has ended aborts the VM -- which is what a capture started by a worker
/// isolate did as soon as the worker returned. A capture started on a port
/// posts its packets there instead, and the VM refuses a post to a port whose
/// isolate is gone. Nothing will stop that capture, so the next start does.
void testCaptureDeliversToTheStartingPort()
{
    std::printf("a capture posts to its start's port, and a closed port gives "
                "the capture up to the next start\n");
    resetGlobalState();
    resetPorts();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    constexpr size_t kChunkBytes = 2048 * 2 * sizeof(int16_t);

    unsigned int first = 0;
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, &first, &gFakeApi, kPortA,
                                   kEngineA) == noError,
           "a capture should start on a port");
    EXPECT(first != 0 && first == getMixerCaptureId(),
           "the start should report the id of the capture it started");
    EXPECT(waitFor([] { return messagesTo(kPortA) >= 2; }),
           "the capture should post its packets to the starting port");
    size_t claimed = 0;
    const size_t matching =
        claimFromPort(kPortA, first, kChunkBytes, claimed);
    EXPECT(claimed >= 2 && matching == claimed,
           "every posted token should claim one chunk of the capture "
           "(%zu of %zu)",
           matching, claimed);

    // The isolate ends: from now on its port refuses every post.
    closePort(kPortA);
    EXPECT(waitFor([] { return refusedMessages() >= 1; }),
           "posts to the closed port should be refused");
    std::vector<int64_t> refused;
    {
        std::lock_guard<std::mutex> lock(gPortMutex);
        refused = gRefusedMessages;
    }
    bool discarded = !refused.empty();
    for (int64_t message : refused)
    {
        unsigned int id = 0;
        unsigned char *packet = takeMixerOutputPacket(
            reinterpret_cast<unsigned char *>(static_cast<uintptr_t>(message)),
            &id, nullptr);
        discarded = discarded && packet == nullptr;
        nativeFree(packet);
    }
    EXPECT(discarded, "a refused packet should be discarded, not kept");

    // Any isolate's next start takes over from the capture nobody can stop.
    unsigned int second = 0;
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, &second, &gFakeApi, kPortB,
                                   kNoEngineId) == noError,
           "a start should replace the capture whose port refused it");
    EXPECT(second != 0 && second != first,
           "the replacement should be a new capture");
    EXPECT(waitFor([] { return messagesTo(kPortB) >= 1; }),
           "the new capture should post to the new port");
    claimFromPort(kPortB, second, kChunkBytes, claimed);

    // A start right after the port closed, before a packet was due to find
    // out, asks the port itself.
    closePort(kPortB);
    unsigned int third = 0;
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, &third, &gFakeApi, kPortC,
                                   kNoEngineId) == noError,
           "a start should not wait for a packet to find the port closed");
    EXPECT(third != 0 && third != second,
           "that replacement should be a new capture too");
    stopMixerCapture();
    claimFromPort(kPortC, third, kChunkBytes, claimed);

    resetGlobalState();
}

/// Only one capture runs at a time. A start that is refused because one is
/// running must leave that capture's port alone, or the running capture's
/// packets go to an isolate that did not start it -- one that may end next.
void testRefusedStartLeavesTheRunningPortAlone()
{
    std::printf("a refused start leaves the running capture's port alone\n");
    resetGlobalState();
    resetPorts();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    constexpr size_t kChunkBytes = 2048 * 2 * sizeof(int16_t);

    unsigned int id = 0;
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, &id, &gFakeApi, kPortA,
                                   kEngineA) == noError,
           "the first capture should start");
    EXPECT(waitFor([] { return messagesTo(kPortA) >= 1; }),
           "the first capture should post to its port");

    unsigned int refusedId = 77;
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, &refusedId, &gFakeApi, kPortB,
                                   kNoEngineId) == playerAlreadyInited,
           "a second start should be refused while a capture runs");
    EXPECT(refusedId == 0, "a refused start should report no capture");
    size_t claimed = 0;
    claimFromPort(kPortA, id, kChunkBytes, claimed);
    EXPECT(waitFor([] { return messagesTo(kPortA) >= 2; }),
           "the running capture should keep posting to its own port");
    EXPECT(messagesTo(kPortB) == 0,
           "the refused start's port should get nothing");
    stopMixerCapture();
    claimFromPort(kPortA, id, kChunkBytes, claimed);

    // Refused before anything starts or is published.
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, nullptr, &gFakeApi, kPortB,
                                   kEngineB) == backendNotInited,
           "an engine that does not own the live registration cannot start");
    FakeApi otherLayout{3, 0, kFakeApiEntries};
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, nullptr, &otherLayout, kPortB,
                                   kEngineA) == invalidParameter,
           "an API table of another major version should be refused");
    EXPECT(startMixerCaptureOnPort(MIXER_OUTPUT_PCM_S16LE, -1, -1, 64 * 1024,
                                   256, 2048, nullptr, &gFakeApi, 0,
                                   kEngineA) == invalidParameter,
           "port 0 should be refused");
    EXPECT(isMixerCaptureRunning() == 0, "none of those should start one");
    EXPECT(messagesTo(kPortB) == 0, "and none should post anything");

    resetGlobalState();
}

/// How the stream manager copied a stopped capture's tail: stop, ask for the
/// ring's unread size, its size and read offset, then copy through the ring
/// pointer, each a separate call. [meanwhile] runs where another isolate's
/// start could, between the questions and the copy.
std::vector<unsigned char> copyTailCallByCall(
    const std::function<void()> &meanwhile)
{
    stopMixerCapture();
    const int available = getMixerCaptureAvailableBytes();
    const int size = getMixerCaptureBufferSize();
    const int read = getMixerCaptureReadOffset();
    meanwhile();
    std::vector<unsigned char> tail;
    if (available <= 0)
        return tail;
    const int first = std::min(available, size - read);
    // copyMixerOutputBuffer() reads the ring pointer when it copies.
    const unsigned char *ring = getMixerCaptureBufferPointer();
    tail.insert(tail.end(), ring + read, ring + read + first);
    ring = getMixerCaptureBufferPointer();
    tail.insert(tail.end(), ring, ring + (available - first));
    return tail;
}

/// The bindings' stop-and-drain, where they have one (it came with
/// MixerOutput::copyStoppedTail()); the call-by-call copy otherwise.
template <typename Capture>
auto stopAndCopyTail(unsigned int captureId,
                     const std::function<void()> &meanwhile, int)
    -> decltype(&Capture::copyStoppedTail, std::vector<unsigned char>())
{
    size_t chunkBytes = 0;
    size_t length = 0;
    unsigned char *bytes =
        stopMixerCaptureAndDrain(captureId, &chunkBytes, &length);
    meanwhile();
    std::vector<unsigned char> tail;
    if (bytes != nullptr)
        tail.assign(bytes, bytes + length);
    nativeFree(bytes);
    return tail;
}

template <typename Capture>
std::vector<unsigned char> stopAndCopyTail(unsigned int,
                                           const std::function<void()> &meanwhile,
                                           long)
{
    return copyTailCallByCall(meanwhile);
}

template <typename Capture>
auto stopSupersededCapture(unsigned int captureId, int)
    -> decltype(&Capture::copyStoppedTail, bool())
{
    size_t chunkBytes = 0;
    size_t length = 0;
    nativeFree(stopMixerCaptureAndDrain(captureId, &chunkBytes, &length));
    return true;
}

template <typename Capture>
bool stopSupersededCapture(unsigned int, long)
{
    return false;
}

/// A stopped capture's stream ends with the tail its ring still holds. Copied
/// call by call after the stop, a start by another isolate in between
/// replaces the ring, and the copy reads the new capture's bytes. The copy
/// has to be made before the capture lifecycle lock is released, and a stop
/// meant for a capture another start has superseded must leave the newer one
/// running.
void testStoppedCaptureTailSurvivesARestart()
{
    std::printf("a stopped capture's tail survives another isolate's start\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    constexpr int kRingBytes = 64 * 1024;
    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_F32LE, -1, -1, kRingBytes,
                             kRingBytes, -1) == noError,
           "the capture should start");
    const unsigned int captureId = getMixerCaptureId();
    // The device mixes silence: this block, mixed last, is what the tail is
    // checked for.
    std::vector<float> marker(2 * 256);
    for (size_t i = 0; i < marker.size(); ++i)
        marker[i] = 1.0f + static_cast<float>(i);
    MixerOutput::instance().onAudioData(marker.data(), 256);

    unsigned int newerId = 0;
    const std::vector<unsigned char> tail = stopAndCopyTail<MixerOutput>(
        captureId,
        [&]
        {
            EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_F32LE, -1, -1,
                                     4 * kRingBytes, 4096, -1) == noError,
                   "another isolate's start should succeed");
            newerId = getMixerCaptureId();
        },
        0);
    const auto *markerBytes =
        reinterpret_cast<const unsigned char *>(marker.data());
    EXPECT(std::search(tail.begin(), tail.end(), markerBytes,
                       markerBytes + marker.size() * sizeof(float)) !=
               tail.end(),
           "the stopped capture's tail should end with its last block, not "
           "the newer capture's bytes (%zu bytes copied)",
           tail.size());

    EXPECT(stopSupersededCapture<MixerOutput>(captureId, 0),
           "a stop should be able to name the capture it is for");
    EXPECT(isMixerCaptureRunning() == 1 && getMixerCaptureId() == newerId,
           "a stop for the superseded capture should leave the newer one "
           "running");
    stopMixerCapture();

    resetGlobalState();
}

/// start() and stop() rewrite the capture's WAV header under the capture
/// lifecycle lock, and another isolate can copy it meanwhile. Under
/// ThreadSanitizer this reports the race unless the copy takes that lock too.
void testWavHeaderCopyIsSerializedWithRestarts()
{
    std::printf("the WAV header is copied under the capture lifecycle lock\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    std::atomic<bool> done{false};
    std::atomic<int> headers{0};
    std::thread reader(
        [&]
        {
            while (!done.load())
            {
                unsigned char *header = getMixerOutputWavHeader();
                if (header != nullptr)
                    ++headers;
                nativeFree(header);
            }
        });
    int restarts = 0;
    for (int i = 0; i < 40; ++i)
    {
        if (startMixerCapture(MIXER_OUTPUT_WAV, -1, -1, 64 * 1024, 4096, -1) ==
            noError)
            ++restarts;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        stopMixerCapture();
    }
    done = true;
    reader.join();
    EXPECT(restarts == 40, "every WAV capture should start, got %d", restarts);
    EXPECT(headers.load() > 0,
           "the reader should have copied headers while captures restarted");

    resetGlobalState();
}

/// Retirement stops the visualizations, whose single worker thread invokes the
/// Dart callable through the gate and holds its own lock across each pass over
/// the enabled visualizations. Stopping them while still holding the gate
/// exclusively deadlocks as soon as the worker is between two dispatches of
/// one pass: the worker waits for the gate with its lock held, and stopping
/// waits for that lock (and then for the worker to exit).
///
/// Forced here rather than hoped for: the engine output's visualization is
/// enabled first, so it is dispatched first in every pass, and its callable is
/// held until the retirement is queued behind it. When it returns, the bus's
/// visualization is due in the same pass.
void testRetirementWhileVisualizationsDispatch()
{
    std::printf("retirement while visualizations dispatch cannot deadlock\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    EXPECT(setVisualizationCallbackForEngine(onVisualization, kEngineA),
           "the owner should publish its visualization callable");
    EXPECT(setVisualizationEnabled(true, 256, VISUALIZATION_WAVE_AND_FFT,
                                   VISUALIZATION_CHANNEL_MERGED) == noError,
           "the engine output's visualization should start");
    const unsigned int busId = createBus();
    unsigned int busHandle = 0;
    EXPECT(busPlayOnEngine(busId, 1.0f, false, &busHandle) == noError,
           "the bus should play");
    EXPECT(busSetVisualizationEnabled(busId, true, 256,
                                      VISUALIZATION_WAVE_AND_FFT,
                                      VISUALIZATION_CHANNEL_MERGED) == noError,
           "the bus's visualization should start");
    EXPECT(waitFor([]
                   {
                       return gEngineVisualizationPackets.load() >= 3 &&
                              gBusVisualizationPackets.load() >= 3;
                   }),
           "both visualizations should dispatch (engine %d, bus %d packets)",
           gEngineVisualizationPackets.load(), gBusVisualizationPackets.load());

    gHoldNextEngineVisualization = true;
    EXPECT(waitFor([] { return gHoldingEngineVisualization.load(); }),
           "the engine output's packet should be held");

    // A deadlock here is caught by the watchdog.
    const auto start = std::chrono::steady_clock::now();
    EXPECT(clearDartCallbackRegistrationsForEngine(kEngineA),
           "the owner's retirement should be accepted");
    const long long elapsedMs = millisSince(start);
    EXPECT(elapsedMs < 2000, "retirement took %lld ms", elapsedMs);

    EXPECT(getVisualizationEnabled() == 0,
           "retirement should stop the engine output's visualization");
    EXPECT(busGetVisualizationEnabled(busId) == 0,
           "retirement should stop the bus's visualization");
    const int packets = gEngineVisualizationPackets.load() +
                        gBusVisualizationPackets.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT(gEngineVisualizationPackets.load() +
                   gBusVisualizationPackets.load() ==
               packets,
           "no packet may be dispatched after retirement");

    resetGlobalState();
}

/// A retirement has to release the gate before it stops the mixer capture and
/// the visualizations (see testRetirementWhileVisualizationsDispatch), and a
/// newer registration can be claimed in between and start capturing and
/// visualizing for itself. The stop must not undo that. Forced by parking the
/// retirement between releasing the gate and stopping.
void testRetirementSparesWhatANewerRegistrationStarted()
{
    std::printf("a retirement leaves what a newer registration started\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    soloud_test::armBarrier(
        soloud_test::DeviceBarrier::retiredCaptureStopEntered);
    std::atomic<bool> retired{false};
    std::thread retirement(
        [&retired]
        { retired = clearDartCallbackRegistrationsForEngine(kEngineA); });
    soloud_test::waitBarrierReached(
        soloud_test::DeviceBarrier::retiredCaptureStopEntered);

    registerCallbacksFor(kEngineB);
    EXPECT(setVisualizationCallbackForEngine(onVisualization, kEngineB),
           "the new owner should publish its visualization callable");
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kEngineB),
           "the new owner should publish its mixer callable");
    EXPECT(setVisualizationEnabled(true, 256, VISUALIZATION_WAVE_AND_FFT,
                                   VISUALIZATION_CHANNEL_MERGED) == noError,
           "the engine output's visualization should start");
    const unsigned int busId = createBus();
    unsigned int busHandle = 0;
    EXPECT(busPlayOnEngine(busId, 1.0f, false, &busHandle) == noError,
           "the bus should play");
    EXPECT(busSetVisualizationEnabled(busId, true, 256,
                                      VISUALIZATION_WAVE_AND_FFT,
                                      VISUALIZATION_CHANNEL_MERGED) == noError,
           "the bus's visualization should start");
    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_S16LE, 44100, 2,
                             /*bufferSizeBytes=*/64 * 1024,
                             /*notificationThresholdBytes=*/256,
                             /*chunkPCMFrames=*/2048) == noError,
           "the capture should start");

    soloud_test::releaseBarrier(
        soloud_test::DeviceBarrier::retiredCaptureStopEntered);
    retirement.join();

    EXPECT(retired.load(), "engine A's retirement should be accepted");
    EXPECT(getVisualizationEnabled() == 1,
           "the engine output's visualization should still be enabled");
    EXPECT(busGetVisualizationEnabled(busId) == 1,
           "the bus's visualization should still be enabled");
    EXPECT(isMixerCaptureRunning() == 1, "the capture should still be running");
    const int engine = gEngineVisualizationPackets.load();
    const int bus = gBusVisualizationPackets.load();
    const int mixer = gMixerOutputCalls.load();
    EXPECT(waitFor(
               [&]
               {
                   return gEngineVisualizationPackets.load() > engine &&
                          gBusVisualizationPackets.load() > bus &&
                          gMixerOutputCalls.load() > mixer;
               }),
           "the new owner should keep receiving packets (engine %d, bus %d, "
           "mixer %d new)",
           gEngineVisualizationPackets.load() - engine,
           gBusVisualizationPackets.load() - bus,
           gMixerOutputCalls.load() - mixer);

    stopMixerCapture();
    resetGlobalState();
}

/// A visualization has at most one packet in flight to Dart: nothing more is
/// sent for it until Dart reports that one done, so an isolate that falls
/// behind -- a long frame, a paused debugger -- is not buried under a backlog
/// it then has to chew through. Publishing the callable again abandons the
/// packets in flight, which a closed callable would never report.
void testVisualizationSendsOnePacketAtATime()
{
    std::printf("a visualization has one packet in flight to Dart at a time\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    EXPECT(setVisualizationCallbackForEngine(onVisualization, kEngineA),
           "the owner should publish its visualization callable");
    holdVisualizationPackets(true);
    EXPECT(setVisualizationEnabled(true, 256, VISUALIZATION_WAVE_AND_FFT,
                                   VISUALIZATION_CHANNEL_MERGED) == noError,
           "the engine output's visualization should start");
    const unsigned int busId = createBus();
    unsigned int busHandle = 0;
    EXPECT(busPlayOnEngine(busId, 1.0f, false, &busHandle) == noError,
           "the bus should play");
    EXPECT(busSetVisualizationEnabled(busId, true, 256,
                                      VISUALIZATION_WAVE_AND_FFT,
                                      VISUALIZATION_CHANNEL_MERGED) == noError,
           "the bus's visualization should start");

    EXPECT(waitFor([] { return heldPackets(false) == 1 && heldPackets(true) == 1; }),
           "each visualization should send a packet (engine %d, bus %d)",
           heldPackets(false), heldPackets(true));
    // Over a dozen dispatch intervals.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT(heldPackets(false) == 1 && heldPackets(true) == 1,
           "nothing more should be sent before it is reported done (engine %d, "
           "bus %d)",
           heldPackets(false), heldPackets(true));

    int engine = gEngineVisualizationPackets.load();
    int bus = gBusVisualizationPackets.load();
    holdVisualizationPackets(false);
    EXPECT(waitFor(
               [&]
               {
                   return gEngineVisualizationPackets.load() >= engine + 3 &&
                          gBusVisualizationPackets.load() >= bus + 3;
               }),
           "packets should flow again once reported done (engine %d, bus %d "
           "new)",
           gEngineVisualizationPackets.load() - engine,
           gBusVisualizationPackets.load() - bus);

    holdVisualizationPackets(true);
    EXPECT(waitFor([] { return heldPackets(false) == 1 && heldPackets(true) == 1; }),
           "each visualization should have a packet in flight again");
    EXPECT(setVisualizationCallbackForEngine(onVisualization, kEngineA),
           "the owner should publish its callable again");
    EXPECT(waitFor([] { return heldPackets(false) == 2 && heldPackets(true) == 2; }),
           "publishing again should abandon the packets in flight (engine %d, "
           "bus %d)",
           heldPackets(false), heldPackets(true));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT(heldPackets(false) == 2 && heldPackets(true) == 2,
           "and the new packets should be held back as before (engine %d, bus "
           "%d)",
           heldPackets(false), heldPackets(true));

    // Reporting the abandoned packets late is harmless.
    engine = gEngineVisualizationPackets.load();
    bus = gBusVisualizationPackets.load();
    holdVisualizationPackets(false);
    EXPECT(waitFor(
               [&]
               {
                   return gEngineVisualizationPackets.load() >= engine + 3 &&
                          gBusVisualizationPackets.load() >= bus + 3;
               }),
           "packets should flow once everything is reported done");

    resetGlobalState();
}

/// A capture must not be able to start once teardown has been decided. The
/// window is wide and reachable: requestEngineTeardownForEngine() returns
/// immediately, its worker may not run for a while, and a worker isolate's
/// `isInitialized` still reads true in the meantime -- so `SoLoudIsolate` can
/// legitimately ask to start a capture right inside it. Forced here by parking
/// the teardown worker on the lifecycle lock, which is exactly where the gap
/// lives.
void testCaptureCannotStartAfterTeardownIsDecided()
{
    std::printf("a capture cannot start once teardown has been decided\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kEngineA),
           "the owner should publish its mixer callable");

    // Park the teardown worker before it reaches the mixer, so the test sits
    // inside the window rather than hoping to land in it.
    soloudTestLockInitDeinit();

    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "the owning engine's teardown should be accepted");

    // This is the call a still-running capture isolate would make here.
    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_S16LE, 44100, 2,
                             /*bufferSizeBytes=*/64 * 1024,
                             /*notificationThresholdBytes=*/256,
                             /*chunkPCMFrames=*/2048) == backendNotInited,
           "a capture must be refused once teardown has been decided");
    EXPECT(isMixerCaptureRunning() == 0, "no capture should be running");

    soloudTestUnlockInitDeinit();

    EXPECT(waitFor([] { return soloudTestPlayerIsInited() == 0; }),
           "the native engine should be disposed");
    EXPECT(isMixerCaptureRunning() == 0,
           "no capture may outlive the engine it belonged to");

    resetGlobalState();
}

/// Two stops arriving at once. `MixerOutput::stop()` guards itself with a
/// check-then-act on `m_running`, so unserialized both callers can pass it and
/// then join the same two std::threads and reset the same unique_ptrs -- a
/// double join is undefined behaviour, not a lost update.
///
/// This is reachable without two engines: a capture isolate calling
/// `SoLoudIsolate.stopMixerOutputStream()` while engine teardown stops the same
/// capture from its own worker. Released from a spin so the two land together;
/// a stopper that simply wins never enters the window at all.
///
/// Note for anyone reading a ThreadSanitizer run of this test: restarting a
/// capture while the engine is playing also surfaces a *different*, older race
/// that this branch does not touch. MixerOutput::start() rewrites m_format,
/// m_channels, m_bufferSize and m_buffer, while the audio thread is inside
/// onAudioData() reading them -- it checks m_running on entry, but stop() never
/// waits for a callback already past that check, so the next start() can
/// rewrite the state underneath it. It predates this work (the branch only
/// changed how m_callback is stored) and belongs to the audio path rather than
/// to engine lifecycle, so it is reported rather than fixed here.
void testConcurrentCaptureStopsAreSerialized()
{
    std::printf("concurrent capture stops are serialized\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    EXPECT(setMixerOutputCallbackForEngine(onMixerOutput, kEngineA),
           "the owner should publish its mixer callable");

    constexpr int kRounds = 25;
    int started = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        if (startMixerCapture(MIXER_OUTPUT_PCM_S16LE, 44100, 2,
                              /*bufferSizeBytes=*/64 * 1024,
                              /*notificationThresholdBytes=*/256,
                              /*chunkPCMFrames=*/2048) != noError)
            break;
        ++started;

        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        auto stopper = [&ready, &go]
        {
            ready.fetch_add(1);
            while (!go.load())
            {
            }
            stopMixerCapture();
        };

        std::thread a(stopper);
        std::thread b(stopper);
        while (ready.load() < 2)
        {
        }
        go.store(true);
        a.join();
        b.join();

        if (isMixerCaptureRunning() != 0)
            break;
    }

    EXPECT(started == kRounds,
           "every round should have started a capture (started %d of %d)",
           started, kRounds);
    EXPECT(isMixerCaptureRunning() == 0,
           "simultaneous stops must leave the capture stopped, exactly once");

    // And the same collision against the stop engine teardown performs.
    EXPECT(startMixerCapture(MIXER_OUTPUT_PCM_S16LE, 44100, 2,
                             /*bufferSizeBytes=*/64 * 1024,
                             /*notificationThresholdBytes=*/256,
                             /*chunkPCMFrames=*/2048) == noError,
           "a final capture should start");

    std::atomic<bool> keepStopping{true};
    std::thread stopper([&keepStopping]
                        {
        while (keepStopping.load())
            stopMixerCapture(); });

    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "the owning engine's teardown should be accepted");
    EXPECT(waitFor([] { return soloudTestPlayerIsInited() == 0; }),
           "the native engine should be disposed");

    keepStopping.store(false);
    stopper.join();

    EXPECT(isMixerCaptureRunning() == 0, "the capture should be stopped");

    resetGlobalState();
}

/// The sequence the iOS plugin runs in its lifecycle handshake, which is the
/// only supported point at which iOS can retire a previous isolate's callables.
///
/// iOS has no equivalent of Android's onPreEngineRestart(), so after a hot
/// restart the old isolate's callables are still registered under the *same*
/// engine id when the new isolate starts initializing. The handler retires them
/// and then takes a fresh claim, in that order, on the platform thread.
void testIosLifecycleHandshake()
{
    std::printf("the iOS handshake retires stale callables and reclaims\n");
    resetGlobalState();

    // The old isolate: initialized, callables registered under engine A.
    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    const unsigned int hash = createPullStream();
    EXPECT(hash != 0, "a pull buffer stream should be created");
    EXPECT(stateChangedDelta() == 1, "the old isolate's callables are live");

    // Hot restart: the isolate is gone, the FlutterEngine and its id are not.
    // The replacement isolate's handshake arrives, for the same engine id.
    EXPECT(clearDartCallbackRegistrationsForEngine(kEngineA),
           "the handshake should retire the previous isolate's callables");
    EXPECT(stateChangedDelta() == 0,
           "the old isolate's global callables must be inert");
    EXPECT(streamCallDelta(hash) == 0,
           "the old isolate's stream callables must be inert too");

    prepareEngineInit(kEngineA);

    // The claim is established before the reply, so an engine deallocated while
    // the replacement is opening the device still has something to tear down.
    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "the handshake should leave a claim the detach hook can tear down");
    EXPECT(waitFor([] { return soloudTestPlayerIsInited() == 0; }),
           "that teardown should dispose the engine");

    resetGlobalState();
}

/// A handshake names its own engine, so it can never retire another engine's
/// callables -- the case that matters when two engines overlap and the
/// replacement is the one that owns the registration.
void testIosHandshakeIsScopedToItsEngine()
{
    std::printf("the iOS handshake cannot retire another engine's callables\n");
    resetGlobalState();

    prepareEngineInit(kEngineB);
    registerCallbacksFor(kEngineB);
    EXPECT(stateChangedDelta() == 1, "B's callables should be live");

    // A late handshake from engine A, whose isolate is starting while B holds
    // the registration.
    EXPECT(!clearDartCallbackRegistrationsForEngine(kEngineA),
           "A's handshake must not retire B's callables");
    EXPECT(stateChangedDelta() == 1, "B's callables must still be live");

    resetGlobalState();
}

/// The iOS prepare handshake cannot claim the engine synchronously: Dart is
/// suspended while the request crosses to the platform thread, and `deinit()`
/// can run in that gap. A claim landing on the far side of that teardown would
/// lower the shutdown flag and leave ownership recorded for an engine that no
/// longer exists -- the initialization lost, but its claim would win.
void testSupersededPrepareCannotClaim()
{
    std::printf("a prepare superseded by deinit cannot claim afterwards\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    // A new initialization begins: Dart reads the epoch and sends the request.
    const uint64_t epoch = currentEngineShutdownEpoch();

    // While it is in flight, deinit() runs to completion.
    requestEngineShutdown();
    dispose();

    // The request arrives late.
    EXPECT(!prepareEngineInitForRequest(kEngineA, epoch),
           "a prepare superseded by a shutdown must be refused");
    EXPECT(soloudTestPlayerIsInited() == 0, "the engine must stay disposed");
    EXPECT(isInited() == 0, "readiness must stay false");
    EXPECT(!requestEngineTeardownForEngine(kEngineA),
           "the refused prepare must not have left a lifecycle claim");

    // A later, legitimate initialization still claims normally.
    const uint64_t freshEpoch = currentEngineShutdownEpoch();
    EXPECT(prepareEngineInitForRequest(kEngineA, freshEpoch),
           "a fresh request should claim");
    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "and that claim should be tearable down");

    resetGlobalState();
}

/// Every route that requests a shutdown has to invalidate requests in flight,
/// not just the one Dart calls: an engine destroyed through the detach hook
/// supersedes a pending initialization just as much as deinit() does.
void testEveryShutdownRouteInvalidatesPendingPrepare()
{
    std::printf("every shutdown route invalidates a pending prepare\n");
    resetGlobalState();

    // Route 1: the explicit shutdown request Dart's deinit path uses.
    uint64_t epoch = currentEngineShutdownEpoch();
    requestEngineShutdown();
    EXPECT(!prepareEngineInitForRequest(kEngineA, epoch),
           "requestEngineShutdown() must invalidate a pending prepare");

    // Route 2: dispose().
    epoch = currentEngineShutdownEpoch();
    dispose();
    EXPECT(!prepareEngineInitForRequest(kEngineA, epoch),
           "dispose() must invalidate a pending prepare");

    // Route 3: a FlutterEngine being destroyed.
    prepareEngineInit(kEngineA);
    epoch = currentEngineShutdownEpoch();
    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "the teardown should be accepted");
    EXPECT(!prepareEngineInitForRequest(kEngineA, epoch),
           "an accepted teardown must invalidate a pending prepare");

    resetGlobalState();
}

/// The replacement-ordering case: a request that was cancelled, a newer
/// initialization that succeeded, and then the stale request arriving. It must
/// not disturb the newer engine in any way.
void testStalePrepareCannotDisturbNewerInit()
{
    std::printf("a stale prepare cannot disturb a newer initialization\n");
    resetGlobalState();

    // Request A goes out.
    const uint64_t staleEpoch = currentEngineShutdownEpoch();

    // A is cancelled by a deinit.
    requestEngineShutdown();
    dispose();

    // A newer initialization claims and registers, for a different engine.
    const uint64_t freshEpoch = currentEngineShutdownEpoch();
    EXPECT(prepareEngineInitForRequest(kEngineB, freshEpoch),
           "the newer initialization should claim");
    registerCallbacksFor(kEngineB);
    EXPECT(stateChangedDelta() == 1, "B's callables should be live");

    // Now A arrives.
    EXPECT(!prepareEngineInitForRequest(kEngineA, staleEpoch),
           "the stale request must be refused");
    EXPECT(stateChangedDelta() == 1,
           "the stale request must not retire B's callables");
    EXPECT(requestEngineTeardownForEngine(kEngineB),
           "B must still own its lifecycle claim");
    EXPECT(!requestEngineTeardownForEngine(kEngineA),
           "the stale request must not have claimed anything for A");

    resetGlobalState();
}

/// The ordinary destroy path: callables inert at once, native engine gone
/// shortly after, and the duplicate notification (onEngineWillDestroy() and
/// onDetachedFromEngine() both fire) tears down exactly once.
void testEngineDestroyDisposesTheNativeEngine()
{
    std::printf("engine destroy disposes the native engine exactly once\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    EXPECT(soloudTestPlayerIsInited() == 1, "the player should be initialized");
    EXPECT(isInited() == 1, "readiness should be published");

    const auto start = std::chrono::steady_clock::now();
    const bool accepted = requestEngineTeardownForEngine(kEngineA);
    const long long elapsed = millisSince(start);

    EXPECT(accepted, "the owning engine's teardown should be accepted");
    EXPECT(elapsed < kPlatformThreadBudgetMs,
           "teardown request took %lldms; it must not block the platform thread",
           elapsed);
    EXPECT(stateChangedDelta() == 0,
           "the callables must be inert as soon as the request returns");

    EXPECT(waitFor([] { return soloudTestPlayerIsInited() == 0; }),
           "the native engine should be disposed by the worker");
    EXPECT(isInited() == 0, "readiness must not survive the teardown");

    // onDetachedFromEngine() arriving after onEngineWillDestroy().
    EXPECT(!requestEngineTeardownForEngine(kEngineA),
           "a duplicate destroy/detach must not tear down again");

    resetGlobalState();
}

/// A FlutterEngine destroyed while its initialization is parked inside the
/// device open. On Android that window is seconds long, and it is the one where
/// no callables are registered yet -- so only the lifecycle claim can authorize
/// the teardown.
void testEngineDestroyedDuringInitialization()
{
    std::printf("an engine destroyed mid-initialization leaves nothing\n");
    resetGlobalState();

    soloudTestArmInitBarrier();

    std::atomic<int> initResult{-1};
    std::thread initWorker([&initResult]
                           { initResult = initEngineAs(kEngineA) ? 1 : 0; });

    // Park inside initEngine(), just past the device open.
    soloudTestWaitInitBarrierReached();

    const auto start = std::chrono::steady_clock::now();
    const bool accepted = requestEngineTeardownForEngine(kEngineA);
    const long long elapsed = millisSince(start);

    EXPECT(accepted,
           "an engine still holding the claim must be able to tear down what "
           "its initialization is building");
    EXPECT(elapsed < kPlatformThreadBudgetMs,
           "teardown request took %lldms while an init held the lifecycle lock; "
           "it must not wait for it",
           elapsed);

    soloudTestReleaseInitBarrier();
    initWorker.join();

    EXPECT(initResult.load() == 0,
           "an initialization cannot report ready after its engine was "
           "destroyed");
    EXPECT(waitFor([] { return soloudTestPlayerIsInited() == 0; }),
           "whatever the initialization built must be disposed");
    EXPECT(isInited() == 0, "readiness must not be published");
    EXPECT(!requestEngineTeardownForEngine(kEngineA),
           "the claim must have been released by the teardown");

    resetGlobalState();
}

/// A teardown worker that reaches init_deinit_mutex after a replacement engine
/// has claimed must leave that engine completely alone. This is the scenario
/// the generation exists for, forced rather than raced: the mutex is held for
/// the whole window in which the replacement claims and registers.
void testStaleTeardownCannotDisposeReplacement()
{
    std::printf("a stale teardown cannot dispose the replacement engine\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    // Stand in for an unrelated operation holding the lifecycle lock -- a
    // loadFile(), a device change -- so the teardown worker has to queue.
    soloudTestLockInitDeinit();

    const auto start = std::chrono::steady_clock::now();
    const bool accepted = requestEngineTeardownForEngine(kEngineA);
    const long long elapsed = millisSince(start);

    EXPECT(accepted, "A's teardown should be accepted while A still owns");
    EXPECT(elapsed < kPlatformThreadBudgetMs,
           "teardown request took %lldms with the lifecycle lock held; it must "
           "not wait for it",
           elapsed);
    EXPECT(stateChangedDelta() == 0,
           "A's callables must be inert immediately, not once the lock frees");

    // The replacement claims and publishes its own callables while A's worker
    // is still queued behind the mutex.
    prepareEngineInit(kEngineB);
    registerCallbacksFor(kEngineB);

    soloudTestUnlockInitDeinit();

    // Give the queued worker every chance to run and do damage.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    EXPECT(soloudTestPlayerIsInited() == 1,
           "A's stale worker must not dispose the engine B claimed");
    EXPECT(stateChangedDelta() == 1,
           "B's callables must survive A's teardown");
    EXPECT(requestEngineTeardownForEngine(kEngineB),
           "B's lifecycle claim must still be current");
    EXPECT(waitFor([] { return soloudTestPlayerIsInited() == 0; }),
           "B's own teardown should dispose the engine");

    resetGlobalState();
}

/// Retirement must not wait for the locks that guard Player and its sounds.
/// `sounds_mutex` in particular is held across decoding by addAudioDataStream(),
/// and init_deinit_mutex for the whole of a dispose().
void testRetirementNeverWaitsForNativeWork()
{
    std::printf("retirement never waits for the native lifecycle locks\n");
    resetGlobalState();

    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);
    const unsigned int hash = createPullStream();
    EXPECT(hash != 0, "a pull buffer stream should be created");

    soloudTestLockInitDeinit();

    const auto start = std::chrono::steady_clock::now();
    const bool cleared = clearDartCallbackRegistrationsForEngine(kEngineA);
    const long long elapsed = millisSince(start);

    EXPECT(cleared, "the owner should be allowed to retire its callables");
    EXPECT(elapsed < kPlatformThreadBudgetMs,
           "callback clear took %lldms with the lifecycle lock held; it must "
           "not wait for it",
           elapsed);
    EXPECT(stateChangedDelta() == 0,
           "global callables must be inert before the lock is released");

    soloudTestUnlockInitDeinit();

    // The source-owned callables were inert from the moment the hook returned,
    // with the Player untouched -- nothing was deferred to make that true.
    EXPECT(streamCallDelta(hash) == 0,
           "stream callables must be inert without any deferred cleanup");

    resetGlobalState();
}

/// A decode can take seconds (an M4A/AAC file is decoded in full even with
/// LoadMode.disk), and the calls Dart makes synchronously on the UI thread
/// must not wait for it. Taken to its end, the load still registers.
void testLoadDecodeDoesNotBlockLifecycleCalls()
{
    std::printf("a decode in flight does not block lifecycle calls\n");
    resetGlobalState();

    std::string path = writeWavFile();
    if (path.empty() || !initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine and test file should be set up");
        return;
    }
    registerCallbacksFor(kEngineA);

    std::vector<unsigned char> wav = makeWavBytes();
    unsigned int memHash = 0;
    EXPECT(loadMem(const_cast<char *>("mem"), wav.data(),
                   static_cast<int>(wav.size()), 1, &memHash) == noError,
           "loadMem should succeed");

    // The calls Dart makes, timed. [memHash] is loaded already.
    PlayerErrors memError = noError;
    const auto lifecycleCalls = [&]
    {
        const auto start = std::chrono::steady_clock::now();
        disposeSound(memHash);
        unsigned int otherHash = 0;
        memError = loadMem(const_cast<char *>("other"), wav.data(),
                           static_cast<int>(wav.size()), 1, &otherHash);
        disposeAllSound();
        return millisSince(start);
    };

    // First with no decode in flight: what the calls cost on this machine
    // right now. disposeAllSound() hands over to the device thread and back,
    // which a loaded machine (a CI runner, a sanitizer build) can take tens of
    // milliseconds to schedule.
    const long long baseline = lifecycleCalls();
    EXPECT(memError == noError, "loadMem should succeed with no decode");
    EXPECT(loadMem(const_cast<char *>("mem"), wav.data(),
                   static_cast<int>(wav.size()), 1, &memHash) == noError,
           "loadMem should succeed again");

    std::thread loader = startParkedLoad(path);

    // The decode stays parked until releaseParkedLoad() below: calls that
    // waited for it would not return at all, and the watchdog would end the
    // run. What is timed is that they cost no more than without it.
    const long long elapsed = lifecycleCalls();

    EXPECT(elapsed < kPlatformThreadBudgetMs + 3 * baseline,
           "lifecycle calls took %lldms while a decode was in flight (%lldms "
           "with none); they must not wait for it",
           elapsed, baseline);
    EXPECT(memError == noError, "loadMem should not be blocked by the decode");

    releaseParkedLoad(loader);

    EXPECT(gFileLoadedCalls.load() == 1, "the parked load should complete");
    EXPECT(gLastFileLoadedError.load() == noError,
           "the parked load should register, got error %d",
           gLastFileLoadedError.load());
    EXPECT(gLastFileLoadedHash.load() != 0,
           "the parked load should report a hash");
    EXPECT(soloudTestSoundCount() == 1,
           "only the parked load's sound should remain, found %d",
           soloudTestSoundCount());

    resetGlobalState();
}

/// A sound decoded for an engine that was torn down while the decode ran
/// must not land in the engine that replaced it, and its result must not
/// reach the replacement's callable: a new isolate restarts its load counter,
/// so a stale result could complete one of its own loads.
void testTeardownDuringDecodeDropsTheSound()
{
    std::printf("a teardown during a decode drops the decoded sound\n");
    resetGlobalState();

    std::string path = writeWavFile();
    if (path.empty() || !initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine and test file should be set up");
        return;
    }
    registerCallbacksFor(kEngineA);

    std::thread loader = startParkedLoad(path);

    const auto start = std::chrono::steady_clock::now();
    dispose();
    const long long elapsed = millisSince(start);
    EXPECT(elapsed < 2000,
           "dispose took %lldms while a decode was in flight", elapsed);

    EXPECT(initEngineAs(kEngineB), "the replacement engine should initialize");
    registerCallbacksFor(kEngineB);

    releaseParkedLoad(loader);

    EXPECT(gFileLoadedCalls.load() == 0,
           "the stale result must not reach the replacement's callable");
    EXPECT(soloudTestSoundCount() == 0,
           "the stale sound must not land in the replacement engine");

    resetGlobalState();
}

/// LoadMode.disk M4A goes through NativeStream on platforms with a streaming
/// backend: loading decodes only a short head, each voice decodes on its own
/// worker, and disposing the sound or the engine stops the voices without
/// waiting for those workers, which then exit by themselves.
void testDiskStreamedM4aNeverBlocksLifecycle()
{
#if NATIVE_STREAM_SUPPORTED
    std::printf("an M4A loaded from disk streams, and disposal never waits on "
                "its decoders\n");
    resetGlobalState();
    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    std::string path = "example/assets/audio/sample-AAC.m4a";
    loadFile(&path[0], false, 1);
    const unsigned int hash = gLastFileLoadedHash.load();
    EXPECT(gFileLoadedCalls.load() == 1 && gLastFileLoadedError.load() == noError &&
               hash != 0,
           "loading the M4A should succeed (error %d)",
           gLastFileLoadedError.load());
    EXPECT(std::fabs(getLength(hash) - 15.0) < 1e-6,
           "length should come from the container: %f", getLength(hash));

    for (int i = 0; i < 3; i++)
    {
        unsigned int handle = 0;
        EXPECT(play(hash, 0, 1.0f, 0.0f, false, i == 0, 0, 0, -1, -1, 1.0f,
                    &handle) == noError,
               "play should succeed");
    }
    EXPECT(SoLoud::NativeStream::liveWorkerCount() == 3,
           "each voice should stream on its own worker, found %d",
           SoLoud::NativeStream::liveWorkerCount());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    auto start = std::chrono::steady_clock::now();
    disposeSound(hash);
    long long elapsed = millisSince(start);
    EXPECT(elapsed < kPlatformThreadBudgetMs,
           "disposeSound took %lldms with streaming voices", elapsed);
    EXPECT(waitFor([] { return SoLoud::NativeStream::liveWorkerCount() == 0; }),
           "the disposed sound's workers should exit, %d left",
           SoLoud::NativeStream::liveWorkerCount());

    // Engine disposal with voices still streaming.
    loadFile(&path[0], false, 2);
    unsigned int handle = 0;
    play(gLastFileLoadedHash.load(), 0, 1.0f, 0.0f, false, true, 0, 0, -1, -1,
         1.0f, &handle);
    play(gLastFileLoadedHash.load(), 0, 1.0f, 0.0f, false, false, 0, 0, -1, -1,
         1.0f, &handle);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    start = std::chrono::steady_clock::now();
    dispose();
    elapsed = millisSince(start);
    EXPECT(elapsed < 2000, "dispose took %lldms with streaming voices", elapsed);
    EXPECT(waitFor([] { return SoLoud::NativeStream::liveWorkerCount() == 0; }),
           "workers should exit after dispose, %d left",
           SoLoud::NativeStream::liveWorkerCount());

    resetGlobalState();
#endif
}

/// Stopping a voice dispatches its voice-ended callback synchronously, and
/// that callback removes the handle from the sound's handle list. Disposing a
/// sound playing on several voices must not walk that list while the
/// callbacks shrink it (AddressSanitizer reports the overflow).
void testDisposeSoundWithSeveralVoices()
{
    std::printf("disposing a sound playing on several voices stops them all\n");
    resetGlobalState();
    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    std::vector<unsigned char> wav = makeWavBytes();
    unsigned int hash = 0;
    EXPECT(loadMem(const_cast<char *>("voices"), wav.data(),
                   static_cast<int>(wav.size()), 1, &hash) == noError,
           "loadMem should succeed");

    constexpr int kVoices = 4;
    for (int i = 0; i < kVoices; i++)
    {
        unsigned int handle = 0;
        EXPECT(play(hash, 0, 1.0f, 0.0f, false, true, 0, 0, -1, -1, 1.0f,
                    &handle) == noError,
               "play %d should succeed", i);
    }

    gVoiceEndedCalls = 0;
    disposeSound(hash);

    EXPECT(gVoiceEndedCalls.load() == kVoices,
           "every voice should end once, got %d", gVoiceEndedCalls.load());
    EXPECT(soloudTestSoundCount() == 0,
           "the sound should be gone, found %d", soloudTestSoundCount());

    resetGlobalState();
}

// ---------------------------------------------------------------------------
// disposeSound()/disposeAllSound() vs device operations in flight

/// Budget for disposeSound()/disposeAllSound(), measured around the call itself
/// on the calling thread. Dart makes both synchronously on the UI thread. What
/// this excludes is waiting for a device operation, which has been seen to
/// take 46 s; the work the calls do themselves is a few voice stops and frees.
/// (A call that waits for the parked operation does not return at all until
/// the test releases it.)
#ifdef SOLOUD_TEST_SANITIZED
constexpr long long kDisposeBudgetMs = 500;
#else
constexpr long long kDisposeBudgetMs = 50;
#endif

/// Runs a call on its own thread and times the call itself, not the thread
/// start. A call that wrongly waits for a parked device operation blocks until
/// the test releases it, so it must not run on the test's own thread.
class TimedCall
{
public:
    explicit TimedCall(std::function<void()> call)
        : mThread([this, call]
                  {
                      const auto start = std::chrono::steady_clock::now();
                      call();
                      mElapsedMs.store(millisSince(start));
                  })
    {
    }

    ~TimedCall()
    {
        if (mThread.joinable())
            mThread.join();
    }

    TimedCall(const TimedCall &) = delete;
    TimedCall &operator=(const TimedCall &) = delete;

    /// How long the call took, or -1 while it is still blocked after
    /// [timeoutMs]. Release whatever it waits on before destroying this.
    long long waitMs(int timeoutMs = 2000)
    {
        waitFor([this]
                { return mElapsedMs.load() >= 0; },
                timeoutMs);
        return mElapsedMs.load();
    }

private:
    std::atomic<long long> mElapsedMs{-1};
    std::thread mThread; // Last: it reads mElapsedMs.
};

/// A loaded sound with two looping voices, so "its voices are stopped" has
/// something to be true about.
struct PlayingSound
{
    unsigned int hash = 0;
    unsigned int voices[2] = {0, 0};
};

PlayingSound playWaveform()
{
    PlayingSound sound;
    if (loadWaveform(0, false, 1.0f, 1.0f, &sound.hash) != noError)
        return PlayingSound();
    for (unsigned int &voice : sound.voices)
        play(sound.hash, 0, 0.0f, 0.0f, /*paused*/ false, /*looping*/ true, 0,
             0, -1, -1, 1.0f, &voice);
    return sound;
}

bool isLoadedAndPlaying(const PlayingSound &sound)
{
    return sound.hash != 0 && soloudTestSoundIsLoaded(sound.hash) == 1 &&
           soloudTestVoiceIsValid(sound.voices[0]) == 1 &&
           soloudTestVoiceIsValid(sound.voices[1]) == 1;
}

/// The Dart contract: once the call returns the sound is gone and none of its
/// voices is left. Read through operation pins, which a parked device
/// operation does not hold up.
void expectDisposed(const PlayingSound &sound, const char *call,
                    const char *scenario)
{
    EXPECT(soloudTestSoundIsLoaded(sound.hash) == 0,
           "%s returned with the sound still loaded (%s)", call, scenario);
    EXPECT(soloudTestVoiceIsValid(sound.voices[0]) == 0 &&
               soloudTestVoiceIsValid(sound.voices[1]) == 0,
           "%s returned with the sound's voices still playing (%s)", call,
           scenario);
}

/// Times disposeSound() of [target], then disposeAllSound() for [other], while
/// whatever the caller parked stays parked, and checks what each left behind.
/// [release] un-parks it; it runs before the timed calls are joined, so a call
/// that wrongly waits for the parked operation fails the test instead of
/// wedging it.
void expectPromptDisposal(const PlayingSound &target, const PlayingSound &other,
                          const char *scenario,
                          const std::function<void()> &release)
{
    TimedCall disposeOne([&target]
                         { disposeSound(target.hash); });
    const long long oneMs = disposeOne.waitMs();
    EXPECT(oneMs >= 0 && oneMs < kDisposeBudgetMs,
           "disposeSound() %s with %s (budget %lldms)",
           oneMs < 0 ? "was still blocked after 2s" : "took too long", scenario,
           kDisposeBudgetMs);
    if (oneMs >= 0)
    {
        expectDisposed(target, "disposeSound()", scenario);
        EXPECT(isLoadedAndPlaying(other),
               "disposeSound() disposed more than its own sound (%s)", scenario);
    }

    TimedCall disposeAll([]
                         { disposeAllSound(); });
    const long long allMs = disposeAll.waitMs();
    EXPECT(allMs >= 0 && allMs < kDisposeBudgetMs,
           "disposeAllSound() %s with %s (budget %lldms)",
           allMs < 0 ? "was still blocked after 2s" : "took too long", scenario,
           kDisposeBudgetMs);
    if (allMs >= 0)
        expectDisposed(other, "disposeAllSound()", scenario);

    std::printf("  %s: disposeSound %lldms, disposeAllSound %lldms\n", scenario,
                oneMs, allMs);

    release();
}

/// The dispose calls must not wait for a device operation in flight, wherever
/// that operation is parked: pinned at its export (where it used to hold
/// init_deinit_mutex), inside Player under the device-operation mutex, or on
/// the lifecycle scheduler.
void testDisposeDoesNotWaitForDeviceOperations()
{
    std::printf("dispose calls never wait for a device operation in flight\n");

    using soloud_test::DeviceBarrier;
    struct Scenario
    {
        const char *name;
        DeviceBarrier barrier;
        // Runs on its own thread and parks on [barrier], directly or by
        // having the scheduler do so. [spare] is a loaded, idle sound.
        std::function<void(unsigned int spare)> run;
        // How long [run] needs after the barrier is reached to block where it
        // means to, when that is not the barrier itself.
        int settleMs = 0;
    };
    const Scenario scenarios[] = {
        {"changeDevice() pinned at its export",
         DeviceBarrier::changeDeviceEntered,
         [](unsigned int)
         { changeDevice(-1); }},
        {"changeDevice() holding the device-operation mutex",
         DeviceBarrier::changeDeviceStartDecided,
         [](unsigned int)
         { changeDevice(-1); }},
        {"startAudioDevice() pinned at its export",
         DeviceBarrier::startAudioDeviceEntered,
         [](unsigned int)
         { startAudioDevice(); }},
        {"startAudioDevice() holding the device-operation mutex",
         DeviceBarrier::startAudioDeviceLatchCleared,
         [](unsigned int)
         { startAudioDevice(); }},
        {"stopAudioDevice() pinned at its export",
         DeviceBarrier::stopAudioDeviceEntered,
         [](unsigned int)
         { stopAudioDevice(1); }},
        {"stopAudioDevice() holding the device-operation mutex",
         DeviceBarrier::stopAudioDeviceVoiceCountObserved,
         [](unsigned int)
         { stopAudioDevice(1); }},
        // play() hands the start to the scheduler, which parks in
        // performAudioDeviceStart() holding the device-operation mutex -- where
        // a stale-device rebuild would run.
        {"a scheduler-driven device start",
         DeviceBarrier::performAudioDeviceStartEntered,
         [](unsigned int spare)
         {
             stopAudioDevice(1);
             unsigned int voice = 0;
             play(spare, 0, 0.0f, 0.0f, false, true, 0, 0, -1, -1, 1.0f,
                  &voice);
         }},
        // The chain that used to reach the UI thread: an explicit stop queued
        // on the device-operation mutex behind the scheduler's start. It used
        // to wait there holding init_deinit_mutex, which disposeSound() took.
        {"an explicit stop queued behind a scheduler-driven start",
         DeviceBarrier::performAudioDeviceStartEntered,
         [](unsigned int spare)
         {
             stopAudioDevice(1);
             unsigned int voice = 0;
             play(spare, 0, 0.0f, 0.0f, false, true, 0, 0, -1, -1, 1.0f,
                  &voice);
             soloud_test::waitBarrierReached(
                 DeviceBarrier::performAudioDeviceStartEntered);
             stopAudioDevice(1);
         },
         /*settleMs*/ 50},
    };

    for (const Scenario &scenario : scenarios)
    {
        resetGlobalState();
        if (!initEngineAs(kEngineA))
        {
            EXPECT(false, "the engine should initialize");
            return;
        }
        registerCallbacksFor(kEngineA);

        const PlayingSound target = playWaveform();
        const PlayingSound other = playWaveform();
        unsigned int spare = 0;
        loadWaveform(0, false, 1.0f, 1.0f, &spare);
        EXPECT(isLoadedAndPlaying(target) && isLoadedAndPlaying(other) &&
                   spare != 0,
               "the test sounds should load and play (%s)", scenario.name);

        soloud_test::armBarrier(scenario.barrier);
        std::thread operation([&scenario, spare]
                              { scenario.run(spare); });
        soloud_test::waitBarrierReached(scenario.barrier);
        if (scenario.settleMs > 0)
            std::this_thread::sleep_for(
                std::chrono::milliseconds(scenario.settleMs));

        expectPromptDisposal(target, other, scenario.name, [&scenario]
                             { soloud_test::releaseBarrier(scenario.barrier); });
        operation.join();
    }

    resetGlobalState();
}

/// The same while a device change is blocked inside the backend call itself,
/// holding the backend's device lock: it is replacing the device and waits for
/// a notification still admitted to the old one.
void testDisposeDoesNotWaitForADeviceSwapInTheBackend()
{
    std::printf("dispose calls never wait for a device swap inside the "
                "backend\n");
    resetGlobalState();
    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    const PlayingSound target = playWaveform();
    const PlayingSound other = playWaveform();
    EXPECT(isLoadedAndPlaying(target) && isLoadedAndPlaying(other),
           "the test sounds should load and play");

    // miniaudio's worker reports the device as started once ma_device_start()
    // may have returned already, and mixes after that. On a loaded machine the
    // report could reach the barrier below before the interruption does, and
    // park the worker there: the stop that the interruption asks for would
    // then wait for the worker, and the device change for the stop, for good.
    EXPECT(waitFor([&target] { return getPosition(target.voices[0]) > 0.0; }),
           "the device should mix the test sounds");

    using soloud_test::DeviceBarrier;
    soloud_test::armBarrier(DeviceBarrier::deviceNotificationAdmitted);
    std::thread notifier([]
                         { SoLoud::miniaudio_debugTriggerAudioInterruption(
                               true); });
    soloud_test::waitBarrierReached(DeviceBarrier::deviceNotificationAdmitted);

    // Park the change at its decision first, so the sleep below only has to
    // cover the few instructions between there and the backend's drain.
    soloud_test::armBarrier(DeviceBarrier::changeDeviceStartDecided);
    std::atomic<bool> swapped{false};
    std::thread changer([&swapped]
                        {
                            changeDevice(-1);
                            swapped = true; });
    soloud_test::waitBarrierReached(DeviceBarrier::changeDeviceStartDecided);
    soloud_test::releaseBarrier(DeviceBarrier::changeDeviceStartDecided);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT(!swapped.load(),
           "the swap should be held inside the backend by the notification");

    expectPromptDisposal(target, other, "a device swap blocked in the backend",
                         []
                         { soloud_test::releaseBarrier(
                               DeviceBarrier::deviceNotificationAdmitted); });
    notifier.join();
    changer.join();
    // Clear the latch the interruption set.
    SoLoud::miniaudio_debugTriggerAudioInterruption(false);

    resetGlobalState();
}

/// An initialization holds init_deinit_mutex and loadMutex across the whole
/// device open. Neither dispose call takes them any more.
void testDisposeDoesNotWaitForInitialization()
{
    std::printf("dispose calls never wait for an initialization's device "
                "open\n");
    resetGlobalState();

    soloudTestArmInitBarrier();
    std::atomic<int> initResult{-1};
    std::thread initWorker([&initResult]
                           { initResult = initEngineAs(kEngineA) ? 1 : 0; });
    soloudTestWaitInitBarrierReached();

    TimedCall disposeOne([]
                         { disposeSound(12345); });
    const long long oneMs = disposeOne.waitMs();
    TimedCall disposeAll([]
                         { disposeAllSound(); });
    const long long allMs = disposeAll.waitMs();

    soloudTestReleaseInitBarrier();
    initWorker.join();

    EXPECT(oneMs >= 0 && oneMs < kDisposeBudgetMs,
           "disposeSound() took %lldms (-1: blocked) while an initialization "
           "held the lifecycle locks",
           oneMs);
    EXPECT(allMs >= 0 && allMs < kDisposeBudgetMs,
           "disposeAllSound() took %lldms (-1: blocked) while an "
           "initialization held the lifecycle locks",
           allMs);
    EXPECT(initResult.load() == 1, "the initialization should still succeed");

    resetGlobalState();
}

/// A teardown that arrives while a device operation is pinned waits for it --
/// that is what keeps the operation off a freed Player -- but the dispose
/// calls must not wait with it, and must still do their job: teardown has not
/// touched the Player yet. Device operations arriving meanwhile are refused.
void testDisposeDuringTeardownWaitingForADeviceOperation()
{
    std::printf("dispose calls work while teardown waits out a device "
                "operation\n");
    resetGlobalState();
    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    const PlayingSound target = playWaveform();
    const PlayingSound other = playWaveform();
    EXPECT(isLoadedAndPlaying(target) && isLoadedAndPlaying(other),
           "the test sounds should load and play");

    using soloud_test::DeviceBarrier;
    soloud_test::armBarrier(DeviceBarrier::changeDeviceEntered);
    std::thread changer([]
                        { changeDevice(-1); });
    soloud_test::waitBarrierReached(DeviceBarrier::changeDeviceEntered);

    std::atomic<bool> disposed{false};
    std::thread teardown([&disposed]
                         {
                             dispose();
                             disposed = true; });

    // Device pins refused, operation pins still accepted: teardown is waiting
    // for the parked change and has not started on the Player.
    EXPECT(waitFor([]
                   { return soloudTestRefusedPlayerPins() == 1; }),
           "teardown should be waiting for the pinned device change (pins "
           "refused: %d)",
           soloudTestRefusedPlayerPins());

    TimedCall disposeOne([&target]
                         { disposeSound(target.hash); });
    const long long oneMs = disposeOne.waitMs();
    EXPECT(oneMs >= 0 && oneMs < kDisposeBudgetMs,
           "disposeSound() took %lldms (-1: blocked) while teardown waited for "
           "a device change",
           oneMs);
    if (oneMs >= 0)
    {
        expectDisposed(target, "disposeSound()", "teardown waiting");
        EXPECT(isLoadedAndPlaying(other),
               "disposeSound() disposed more than its own sound");
    }

    std::atomic<int> startResult{-1};
    TimedCall start([&startResult]
                    { startResult = startAudioDevice(); });
    const long long startMs = start.waitMs();
    EXPECT(startMs >= 0 && startMs < kDisposeBudgetMs &&
               startResult.load() == backendNotInited,
           "a device operation arriving once teardown has begun should be "
           "refused at once: %lldms, result %d",
           startMs, startResult.load());

    EXPECT(!disposed.load(), "teardown must wait for the pinned device change");

    soloud_test::releaseBarrier(DeviceBarrier::changeDeviceEntered);
    changer.join();
    teardown.join();

    EXPECT(isInited() == 0 && soloudTestPlayerIsInited() == 0,
           "the engine should be torn down");
    EXPECT(soloudTestSoundCount() == 0,
           "teardown should have destroyed the remaining sound, %d left",
           soloudTestSoundCount());
    EXPECT(soloudTestRefusedPlayerPins() == 0,
           "pins should be accepted again after teardown");

    TimedCall late([&other]
                   { disposeSound(other.hash); });
    const long long lateMs = late.waitMs();
    EXPECT(lateMs >= 0 && lateMs < kDisposeBudgetMs,
           "disposeSound() after teardown took %lldms", lateMs);

    resetGlobalState();
}

/// Once teardown is disposing the Player, the dispose calls are refused and
/// return at once; teardown destroys the sound instead. Nothing is queued, so
/// nothing can reach a later engine -- whose sound, loaded under the same
/// name, has the very same hash.
void testDisposeWhileTeardownDisposesThePlayer()
{
    std::printf("dispose calls during Player teardown return at once and "
                "leave nothing behind\n");
    resetGlobalState();
    if (!initEngineAs(kEngineA))
    {
        EXPECT(false, "the engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineA);

    const std::vector<unsigned char> wav = makeWavBytes();
    char name[] = "dispose-generation-check";
    unsigned int hash = 0;
    EXPECT(loadMem(name, const_cast<unsigned char *>(wav.data()),
                   static_cast<int>(wav.size()), 1, &hash) == noError,
           "loadMem should succeed");
    unsigned int voice = 0;
    play(hash, 0, 0.0f, 0.0f, false, true, 0, 0, -1, -1, 1.0f, &voice);
    EXPECT(soloudTestVoiceIsValid(voice) == 1, "the sound should be playing");

    using soloud_test::DeviceBarrier;
    soloud_test::armBarrier(DeviceBarrier::playerDisposeEntered);
    const int teardownsBefore = soloudTestEngineTeardownCompletedCount();
    EXPECT(requestEngineTeardownForEngine(kEngineA),
           "the owning engine should be allowed to tear down");
    soloud_test::waitBarrierReached(DeviceBarrier::playerDisposeEntered);

    EXPECT(soloudTestRefusedPlayerPins() == 3,
           "every pin should be refused while the Player is disposed, got %d",
           soloudTestRefusedPlayerPins());

    TimedCall disposeOne([hash]
                         { disposeSound(hash); });
    const long long oneMs = disposeOne.waitMs();
    TimedCall disposeAll([]
                         { disposeAllSound(); });
    const long long allMs = disposeAll.waitMs();

    soloud_test::releaseBarrier(DeviceBarrier::playerDisposeEntered);

    EXPECT(oneMs >= 0 && oneMs < kDisposeBudgetMs,
           "disposeSound() took %lldms (-1: blocked) during Player teardown",
           oneMs);
    EXPECT(allMs >= 0 && allMs < kDisposeBudgetMs,
           "disposeAllSound() took %lldms (-1: blocked) during Player teardown",
           allMs);

    EXPECT(waitFor([teardownsBefore]
                   { return soloudTestEngineTeardownCompletedCount() >
                            teardownsBefore; }),
           "the teardown worker should complete");
    EXPECT(soloudTestPlayerIsInited() == 0, "the engine should be torn down");
    EXPECT(soloudTestSoundCount() == 0,
           "the teardown must destroy the sound itself, %d left",
           soloudTestSoundCount());

    // The next engine loads the same name and gets the same hash.
    if (!initEngineAs(kEngineB))
    {
        EXPECT(false, "the replacement engine should initialize");
        return;
    }
    registerCallbacksFor(kEngineB);
    unsigned int nextHash = 0;
    loadMem(name, const_cast<unsigned char *>(wav.data()),
            static_cast<int>(wav.size()), 1, &nextHash);
    EXPECT(nextHash == hash,
           "the hash should recur for the same name (%u vs %u), or this test "
           "proves nothing",
           nextHash, hash);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT(soloudTestSoundIsLoaded(nextHash) == 1,
           "a dispose refused during the previous engine's teardown reached "
           "the next engine's sound");

    resetGlobalState();
}

/// How long a teardown is given to finish while a call it must wait for is
/// parked. One that does not wait finishes well within it.
constexpr int kTeardownGraceMs = 100;

/// Like playWaveform(), but a sampled sound, which unlike a waveform can be
/// seeked.
PlayingSound playSampled()
{
    PlayingSound sound;
    const std::vector<unsigned char> wav = makeWavBytes();
    char name[] = "control-call-check";
    if (loadMem(name, const_cast<unsigned char *>(wav.data()),
                static_cast<int>(wav.size()), 1, &sound.hash) != noError)
        return PlayingSound();
    for (unsigned int &voice : sound.voices)
        play(sound.hash, 0, 0.0f, 0.0f, /*paused*/ false, /*looping*/ true, 0,
             0, -1, -1, 1.0f, &voice);
    return sound;
}

/// An export a teardown has to wait for, and how to tell what it ran against.
struct ControlCall
{
    const char *name;
    /// Run before the call is parked, to give it something to observe.
    std::function<void(const PlayingSound &)> prepare;
    /// Makes the call; true when its result is a live engine's.
    std::function<bool(const PlayingSound &)> live;
    /// Makes it again; true when its result is a torn-down engine's.
    std::function<bool(const PlayingSound &)> tornDown;
};

/// The calls Dart makes synchronously to control playback -- setVolume(),
/// getPosition(), seek(), play() and the rest -- pin the Player. A teardown
/// started while one is running waits for it before disposing, destroying or
/// replacing that Player, and a call made meanwhile is refused at once. Each
/// call is parked right after taking its pin: before pins covered them, a
/// teardown on another thread could destroy the Player under a call that had
/// already found it initialized.
void testControlCallsKeepThePlayerAcrossTeardown()
{
    std::printf("control calls keep the Player alive across a teardown\n");

    const auto nothing = [](const PlayingSound &) {};
    const auto playOnce = [](const PlayingSound &sound, unsigned int &voice)
    {
        return play(sound.hash, 0, 0.0f, 0.0f, /*paused*/ false,
                    /*looping*/ true, 0, 0, -1, -1, 1.0f, &voice);
    };
    const std::vector<ControlCall> calls = {
        {"setVolume()", nothing,
         [](const PlayingSound &s)
         { return setVolume(s.voices[0], 0.5f) == noError; },
         [](const PlayingSound &s)
         { return setVolume(s.voices[0], 0.5f) == backendNotInited; }},
        {"getVolume()",
         [](const PlayingSound &s)
         { setVolume(s.voices[0], 0.25f); },
         [](const PlayingSound &s)
         { return std::fabs(getVolume(s.voices[0]) - 0.25) < 1e-6; },
         [](const PlayingSound &s)
         { return getVolume(s.voices[0]) == 0.0; }},
        {"setPause()", nothing,
         [](const PlayingSound &s)
         { return setPause(s.voices[0], true) == noError; },
         [](const PlayingSound &s)
         { return setPause(s.voices[0], true) == backendNotInited; }},
        {"seek()", nothing,
         [](const PlayingSound &s)
         { return seek(s.voices[0], 0.05f) == noError; },
         [](const PlayingSound &s)
         { return seek(s.voices[0], 0.05f) == backendNotInited; }},
        {"getPosition()",
         [](const PlayingSound &s)
         {
             // Paused, so the position stays where the seek put it.
             setPause(s.voices[0], true);
             seek(s.voices[0], 0.05f);
         },
         [](const PlayingSound &s)
         { return std::fabs(getPosition(s.voices[0]) - 0.05) < 1e-3; },
         [](const PlayingSound &s)
         { return getPosition(s.voices[0]) == 0.0; }},
        {"play()", nothing,
         [playOnce](const PlayingSound &s)
         {
             unsigned int voice = 0;
             return playOnce(s, voice) == noError && voice != 0;
         },
         [playOnce](const PlayingSound &s)
         {
             unsigned int voice = 0;
             return playOnce(s, voice) == backendNotInited;
         }},
        {"countAudioSource()", nothing,
         [](const PlayingSound &s)
         { return countAudioSource(s.hash) == 2; },
         [](const PlayingSound &s)
         { return countAudioSource(s.hash) == 0; }},
    };

    using soloud_test::DeviceBarrier;
    for (const ControlCall &call : calls)
    {
        resetGlobalState();
        if (!initEngineAs(kEngineA))
        {
            EXPECT(false, "the engine should initialize");
            return;
        }
        registerCallbacksFor(kEngineA);
        const PlayingSound sound = playSampled();
        EXPECT(isLoadedAndPlaying(sound),
               "%s: the test sound should load and play", call.name);
        call.prepare(sound);

        soloud_test::armBarrier(DeviceBarrier::playerOperationPinned);
        std::atomic<bool> ranLive{false};
        std::thread caller([&]
                           { ranLive = call.live(sound); });
        soloud_test::waitBarrierReached(DeviceBarrier::playerOperationPinned);

        std::atomic<bool> tornDown{false};
        std::thread teardown([&tornDown]
                             {
                                 dispose();
                                 tornDown = true; });

        // Both kinds refused: teardown has nothing left to wait for but the
        // parked call.
        EXPECT(waitFor([]
                       { return soloudTestRefusedPlayerPins() == 3; }),
               "%s: teardown should be waiting for the parked call (pins "
               "refused: %d)",
               call.name, soloudTestRefusedPlayerPins());
        std::this_thread::sleep_for(
            std::chrono::milliseconds(kTeardownGraceMs));
        EXPECT(!tornDown.load(), "%s: teardown must wait for the parked call",
               call.name);

        std::atomic<bool> refused{false};
        TimedCall late([&]
                       { refused = call.tornDown(sound); });
        const long long lateMs = late.waitMs();
        EXPECT(lateMs >= 0 && lateMs < kDisposeBudgetMs && refused.load(),
               "%s: a call made while teardown waits should be refused at "
               "once: %lldms (-1: blocked), %s",
               call.name, lateMs, refused.load() ? "refused" : "not refused");

        soloud_test::releaseBarrier(DeviceBarrier::playerOperationPinned);
        caller.join();
        teardown.join();

        EXPECT(ranLive.load(),
               "%s, parked across the teardown, should have run against the "
               "live engine",
               call.name);
        EXPECT(isInited() == 0 && soloudTestPlayerIsInited() == 0 &&
                   soloudTestSoundCount() == 0,
               "%s: the engine should be torn down once the call returned",
               call.name);
        EXPECT(soloudTestRefusedPlayerPins() == 0,
               "%s: pins should be accepted again after teardown", call.name);
        std::printf("  %s: teardown waited; a call meanwhile took %lldms\n",
                    call.name, lateMs);
    }

    resetGlobalState();
}

/// Pins against teardown and re-initialization under ThreadSanitizer: device
/// operations, dispose calls and control calls hammer the engine while it is
/// torn down and brought back up. Nothing here is asserted beyond completing;
/// a pin that let any of them reach a freed or replaced Player is a crash, an
/// ASan report or a TSan report.
void testPinsSurviveConcurrentTeardownAndInit()
{
    std::printf("pinned calls race teardown and re-initialization\n");
    resetGlobalState();

    std::atomic<bool> stop{false};
    std::atomic<int> deviceCalls{0};
    std::atomic<int> disposeCalls{0};
    std::atomic<int> controlCalls{0};

    std::thread devices([&]
                        {
                            while (!stop.load())
                            {
                                changeDevice(-1);
                                startAudioDevice();
                                stopAudioDevice(1);
                                deviceCalls += 3;
                            } });
    std::thread sounds([&]
                       {
                           unsigned int hash = 1;
                           while (!stop.load())
                           {
                               disposeSound(hash++);
                               disposeAllSound();
                               soloudTestSoundIsLoaded(hash);
                               disposeCalls += 2;
                           } });
    std::thread controls([&]
                         {
                             while (!stop.load())
                             {
                                 // play() and countAudioSource() race the
                                 // dispose calls above for the sound
                                 // itself. The voice calls get a handle no
                                 // voice has.
                                 unsigned int hash = 0;
                                 unsigned int played = 0;
                                 const unsigned int voice = 1;
                                 loadWaveform(0, false, 1.0f, 1.0f, &hash);
                                 play(hash, 0, 0.0f, 0.0f, false, false, 0, 0,
                                      -1, -1, 1.0f, &played);
                                 countAudioSource(hash);
                                 setVolume(voice, 0.5f);
                                 getVolume(voice);
                                 setPause(voice, true);
                                 setPause(voice, false);
                                 seek(voice, 0.1f);
                                 getPosition(voice);
                                 set3dListenerPosition(1.0f, 0.0f, 0.0f);
                                 ::stop(voice); // `stop` is the flag here.
                                 controlCalls += 11;
                             } });

    for (int round = 0; round < 4; ++round)
    {
        initEngineAs(kEngineA);
        registerCallbacksFor(kEngineA);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        dispose();
    }

    stop = true;
    devices.join();
    sounds.join();
    controls.join();

    EXPECT(soloudTestRefusedPlayerPins() == 0,
           "pins should be accepted again once teardown is done");
    std::printf("  ok: %d device calls, %d dispose calls and %d control "
                "calls raced 4 teardowns\n",
                deviceCalls.load(), disposeCalls.load(), controlCalls.load());
    resetGlobalState();
}

} // namespace

int main()
{
    startWatchdog(180);

    // Every scenario below needs an engine that can actually initialize. A
    // deliberate failure beats a green run that skipped the substance: on a
    // machine with no output device at all, miniaudio still opens its null
    // backend, so this failing means something is wrong with the build or the
    // environment, not merely that the box is headless.
    const bool canInit = initEngineAs(kEngineA);
    dispose();
    if (!canInit)
    {
        std::fprintf(stderr,
                     "FATAL: no output device could be opened, not even a null "
                     "backend; the lifecycle scenarios cannot run.\n"
                     "Set SOLOUD_LIFECYCLE_TEST_ALLOW_NO_DEVICE=1 to downgrade "
                     "this to a skip.\n");
        return std::getenv("SOLOUD_LIFECYCLE_TEST_ALLOW_NO_DEVICE") ? 0 : 1;
    }

    std::thread dartLoop(runDartLoop);

    testHotRestartRetiresEveryCallable();
    testFinalizerRetiresEveryCallable();
    testIosLifecycleHandshake();
    testSupersededPrepareCannotClaim();
    testEveryShutdownRouteInvalidatesPendingPrepare();
    testStalePrepareCannotDisturbNewerInit();
    testIosHandshakeIsScopedToItsEngine();
    testReplacementDoesNotResurrectRetiredSources();
    testCallbackRetirementIsScopedToTheOwner();
    testCallbackOwnerDiffersFromLifecycleOwner();
    testTeardownRefusedWithoutAClaim();
    testMixerCallbackPublicationIsOwnerScoped();
    testStaleWorkerMixerCallbackCannotBeRevived();
    testTeardownDuringActiveMixerCapture();
    testCaptureRefusesAFormatTheMixDoesNotProduce();
    testCaptureDeliversToTheStartingPort();
    testRefusedStartLeavesTheRunningPortAlone();
    testStoppedCaptureTailSurvivesARestart();
    testWavHeaderCopyIsSerializedWithRestarts();
    testRetirementWhileVisualizationsDispatch();
    testRetirementSparesWhatANewerRegistrationStarted();
    testVisualizationSendsOnePacketAtATime();
    testCaptureCannotStartAfterTeardownIsDecided();
    testConcurrentCaptureStopsAreSerialized();
    testEngineDestroyDisposesTheNativeEngine();
    testEngineDestroyedDuringInitialization();
    testStaleTeardownCannotDisposeReplacement();
    testRetirementNeverWaitsForNativeWork();
    testLoadDecodeDoesNotBlockLifecycleCalls();
    testTeardownDuringDecodeDropsTheSound();
    testDiskStreamedM4aNeverBlocksLifecycle();
    testDisposeSoundWithSeveralVoices();
    testDisposeDoesNotWaitForDeviceOperations();
    testDisposeDoesNotWaitForADeviceSwapInTheBackend();
    testDisposeDoesNotWaitForInitialization();
    testDisposeDuringTeardownWaitingForADeviceOperation();
    testDisposeWhileTeardownDisposesThePlayer();
    testControlCallsKeepThePlayerAcrossTeardown();
    testPinsSurviveConcurrentTeardownAndInit();

    {
        std::lock_guard<std::mutex> lock(gDartLoopMutex);
        gDartLoopStop = true;
    }
    gDartLoopWake.notify_one();
    dartLoop.join();

    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
