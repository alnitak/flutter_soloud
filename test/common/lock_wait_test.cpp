// Standalone native tests for waits on the locks that the mixing threads and
// an OS interruption's handler share with the threads that control playback.
//
// The mixer runs on the audio thread (or, with the render-ahead ring, on the
// render worker) and must not wait for a lock that a control thread can hold
// for long: while it waits, nothing is mixed, and on the web's AudioWorklet
// thread a wait on a contended lock aborts the program. What these tests pin
// down:
//
//   * idle, idle-ahead: after a mix in which a voice stopped or paused, the
//     mixer asks for a device-idle evaluation. That takes
//     Player::mInterruptionMutex, which an interruption's handler and every
//     lifecycle request hold. The mixer only tries it: while an
//     interruption's handler is parked holding it (audioInterruptionLocked),
//     the mixer keeps mixing (the engine clock advances; with render-ahead,
//     the render worker still reports a voice's end), and once the handler
//     is released the evaluation the mixer could not make still happens.
//   * interruption: an interruption's end is handled by counting the active
//     voices, which waits for SoLoud's audio mutex. The handler must not hold
//     Player::mInterruptionMutex meanwhile, since every lifecycle request
//     takes it: while the mixer is parked holding the audio mutex inside a
//     stream's seek (pullSeekDiscarding) and the handler waits to count, a
//     device start, which clears the interruption latch under that lock,
//     still returns.
//   * recount, recount-stopped: since the count is made without the lock, a
//     voice that stops after it and asks for an idle stop before the
//     handler's start (which supersedes it, or runs first and is undone by
//     it) must not leave the device running with nothing to play: once the
//     handler's start has run, the device runs, then goes idle.
//
// The interruptions are delivered through the backend's notification path,
// as the OS delivers them, holding no lock of the plugin's.
//
// Build and run with ./test/common/lock_wait_test.sh [--asan|--tsan]
// [scenario].

#include "bindings.h"
#include "device_lifecycle_test_hooks.h"
#include "enums.h"
#include "soloud/include/soloud_internal.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

extern "C"
{
    // Test-only exports, compiled in with SOLOUD_LIFECYCLE_TEST_HOOKS.
    int soloudTestSoundCount();
}

namespace
{

using soloud_test::DeviceBarrier;

constexpr int64_t kEngineId = 4003;

// How long a lock is held while the test watches the mixer. Without the fixes
// the mixer does not advance at all in that time.
constexpr long long kParkMs = 300;

// Long enough that the idle policy never stops the device unless a scenario
// shortens it.
constexpr int64_t kQuietIdleTimeoutMs = 600000;
// Short enough that a scenario sees the device go idle in a bounded wait.
constexpr int64_t kShortIdleTimeoutMs = 200;

// Bound on waits for work that needs no lock the test holds back. Generous,
// since passing runs take milliseconds; only a deadlocked run waits this long.
constexpr long long kProgressMs = 5000;

// Depth of the render-ahead ring in the scenarios that use it.
constexpr unsigned int kRenderAheadFrames = 4096;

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

void printSummary()
{
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    std::fflush(stdout);
    std::fflush(stderr);
}

/// End the run now: a thread is parked or wedged where waiting for it cannot
/// end, and static destruction must not run under it.
[[noreturn]] void endRun(const char *why)
{
    ++gFailures;
    std::fprintf(stderr, "  FAIL: %s\n  Ending the run here.\n", why);
    printSummary();
    std::_Exit(1);
}

// ---------------------------------------------------------------------------
// Bounded waits
// ---------------------------------------------------------------------------

/// soloud_test::waitBarrierReached() with a bound, which it does not have: a
/// helper thread waits for the barrier and reports back. The helper stays
/// blocked until the barrier is reached, so after a false return the run
/// either reaches it later or ends (endRun()).
bool waitBarrierReachedFor(DeviceBarrier barrier, long long ms)
{
    struct State
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool reached = false;
    };
    auto state = std::make_shared<State>();
    std::thread(
        [barrier, state]
        {
            soloud_test::waitBarrierReached(barrier);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->reached = true;
            }
            state->cv.notify_all();
        })
        .detach();
    std::unique_lock<std::mutex> lock(state->mutex);
    return state->cv.wait_for(lock, std::chrono::milliseconds(ms),
                              [&] { return state->reached; });
}

/// Runs a call on its own thread, so the test can tell, with a bound, whether
/// it has returned without blocking on whatever the call waits for.
class BackgroundCall
{
public:
    explicit BackgroundCall(std::function<void()> call)
        : mThread(
              [this, call = std::move(call)]
              {
                  call();
                  {
                      std::lock_guard<std::mutex> lock(mMutex);
                      mDone = true;
                  }
                  mCv.notify_all();
              })
    {
    }

    ~BackgroundCall() { join(); }

    bool finishedWithin(long long ms)
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, std::chrono::milliseconds(ms),
                            [&] { return mDone; });
    }

    void join()
    {
        if (mThread.joinable())
            mThread.join();
    }

private:
    // Declared before the thread, which uses them from its first instruction.
    std::mutex mMutex;
    std::condition_variable mCv;
    bool mDone = false;
    std::thread mThread;
};

/// Abort a wedged run instead of hanging. macOS has no `timeout` command.
void startHangGuard(int limitSeconds)
{
    std::thread(
        [limitSeconds]
        {
            std::this_thread::sleep_for(std::chrono::seconds(limitSeconds));
            std::fprintf(stderr,
                         "\n  FAIL: hang guard fired after %ds -- the suite is "
                         "wedged, which is itself the bug.\n",
                         limitSeconds);
            std::fflush(stderr);
            std::fflush(stdout);
            std::_Exit(1);
        })
        .detach();
}

/// Wait, at most [ms], for the output device to be in [state].
bool waitForDeviceState(AudioDeviceState state, long long ms)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (getAudioDeviceState() != state)
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

/// How far the mixer's clock moves in [ms]. It advances at the start of every
/// mix, so it stands still while the mixer is stuck between mixes.
double engineTimeAdvanceOver(long long ms)
{
    const double before = getEngineTime();
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return getEngineTime() - before;
}

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------

std::mutex gEndedMutex;
std::condition_variable gEndedCv;
std::vector<unsigned int> gEndedVoices;

void onVoiceEnded(unsigned int *handle)
{
    {
        std::lock_guard<std::mutex> lock(gEndedMutex);
        gEndedVoices.push_back(*handle);
    }
    gEndedCv.notify_all();
    std::free(handle);
}

/// Wait, at most [ms], for the end of [voice] to be reported to Dart.
bool waitForVoiceEnded(unsigned int voice, long long ms)
{
    std::unique_lock<std::mutex> lock(gEndedMutex);
    return gEndedCv.wait_for(
        lock, std::chrono::milliseconds(ms),
        [&]
        {
            for (const unsigned int ended : gEndedVoices)
                if (ended == voice)
                    return true;
            return false;
        });
}

void onFileLoaded(enum PlayerErrors *e, char *name, unsigned int *hash,
                  uint64_t *counter)
{
    std::free(e);
    std::free(name);
    std::free(hash);
    std::free(counter);
}

void onStateChanged(enum PlayerStateEvents *state) { std::free(state); }

/// [renderAheadFrames] 0 mixes on the device callback; otherwise the render
/// worker fills a ring that deep.
bool bringUpEngine(unsigned int renderAheadFrames)
{
    setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
    prepareEngineInit(kEngineId);
    const PlayerErrors err =
        initEngine(-1, 44100, 2048, 2, 1, 0, renderAheadFrames);
    if (err != PlayerErrors::noError)
        return false;
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, kEngineId);
    return isInited() != 0 &&
           (isRenderAheadEnabled() != 0) == (renderAheadFrames != 0);
}

void tearDownEngine()
{
    if (isInited())
        dispose();
}

/// A waveform needs no asset and no decoder: the cheapest real voice.
unsigned int loadTestWaveform()
{
    unsigned int hash = 0;
    const PlayerErrors err = loadWaveform(0, false, 1.0f, 1.0f, &hash);
    return err == PlayerErrors::noError ? hash : 0;
}

unsigned int playQuietly(unsigned int hash)
{
    unsigned int voice = 0;
    const PlayerErrors err = play(hash, 0, 0.05f, 0.0f, /*paused*/ false,
                                  /*looping*/ false, 0.0, 0.0, -1, -1, 1.0f,
                                  &voice);
    return err == PlayerErrors::noError ? voice : 0;
}

/// No voice alive, no handle registered, no sound loaded.
void expectNothingLeft(const char *what)
{
    EXPECT(getVoiceCount() == 0, "%s: %u voice(s) still alive", what,
           getVoiceCount());
    EXPECT(getActiveVoiceCount() == 0, "%s: %u active voice(s) left", what,
           getActiveVoiceCount());
    EXPECT(soloudTestSoundCount() == 0, "%s: %d sound(s) still loaded", what,
           soloudTestSoundCount());
}

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------

/// After a mix in which a voice stopped or paused, the mixer asks for a
/// device-idle evaluation (SoLoud's voice-inactive callback). That takes
/// mInterruptionMutex, which an OS interruption's handler holds while it
/// handles the interruption and a lifecycle request holds while it queues
/// its request. The mixer must not wait for it. It tries the lock, and when
/// another thread holds it, asks again after its next mix, so the evaluation
/// is not lost.
///
/// An interruption's handler parks holding the lock (audioInterruptionLocked),
/// and the only voice is then paused by the mixer itself (schedulePause()), so
/// the mixer asks. Its clock must keep advancing while the handler is parked.
/// Once the handler is released, the evaluation the mixer could not make must
/// still happen: with a short idle timeout, the device goes idle. Nothing else
/// asks for one here.
void mixerDoesNotWaitForTheLifecycleLock()
{
    const char *what = "the mixer's idle request vs a held lifecycle lock";
    std::printf("%s\n", what);
    setAudioDeviceIdleTimeout(kShortIdleTimeoutMs);
    const unsigned int hash = loadTestWaveform();
    const unsigned int voice = hash != 0 ? playQuietly(hash) : 0;
    EXPECT(hash != 0 && voice != 0, "%s: a waveform should load and play",
           what);
    if (voice == 0)
    {
        setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
        if (hash != 0)
            disposeSound(hash);
        return;
    }
    // Playing restarts a device the short timeout may have stopped already.
    if (!waitForDeviceState(audioDeviceStarted, kProgressMs))
        endRun("the device never started for the voice");
    soloud_test::armBarrier(DeviceBarrier::audioInterruptionLocked);
    BackgroundCall interruption(
        [] { SoLoud::miniaudio_debugTriggerAudioInterruption(false); });
    if (!waitBarrierReachedFor(DeviceBarrier::audioInterruptionLocked,
                               kProgressMs))
        endRun("the interruption never reached its handler");
    // Paused by the mixer at its next mix, which then asks for an idle
    // evaluation.
    schedulePause(voice, 0.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const double advanced = engineTimeAdvanceOver(kParkMs);
    EXPECT(advanced >= kParkMs / 3000.0,
           "%s: the mixer stopped mixing while an interruption held the "
           "lifecycle lock (its clock moved %.3f s in %.3f s)",
           what, advanced, kParkMs / 1000.0);
    soloud_test::releaseBarrier(DeviceBarrier::audioInterruptionLocked);
    interruption.join();
    EXPECT(waitForDeviceState(audioDeviceStopped, kProgressMs),
           "%s: the device should go idle once the lock is free (state %d): "
           "the idle request the mixer could not make was lost",
           what, static_cast<int>(getAudioDeviceState()));
    setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
    disposeSound(hash);
    expectNothingLeft(what);
    EXPECT(startAudioDevice() == PlayerErrors::noError &&
               waitForDeviceState(audioDeviceStarted, kProgressMs),
           "%s: the device should start again", what);
}

/// The same with the render-ahead ring, where the render worker mixes and
/// makes the request, and also reports the voices that end in the quanta the
/// device callback mixes. While the worker waited for the lock, the device
/// callback would keep the ring filled itself, so the clock says little here:
/// what stops is the worker's reporting. A voice that ends while the handler
/// is parked must still be reported (the test thread takes no SoLoud lock
/// meanwhile, so only the worker can report it), and once the handler is
/// released the device must go idle.
void renderWorkerDoesNotWaitForTheLifecycleLock()
{
    const char *what = "the render worker's idle request vs a held lifecycle "
                       "lock";
    std::printf("%s\n", what);
    setAudioDeviceIdleTimeout(kShortIdleTimeoutMs);
    const unsigned int hash = loadTestWaveform();
    const unsigned int paused = hash != 0 ? playQuietly(hash) : 0;
    const unsigned int ending = hash != 0 ? playQuietly(hash) : 0;
    EXPECT(hash != 0 && paused != 0 && ending != 0,
           "%s: a waveform should load and play twice", what);
    if (paused == 0 || ending == 0)
    {
        setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
        if (hash != 0)
            disposeSound(hash);
        return;
    }
    if (!waitForDeviceState(audioDeviceStarted, kProgressMs))
        endRun("the device never started for the voices");
    soloud_test::armBarrier(DeviceBarrier::audioInterruptionLocked);
    BackgroundCall interruption(
        [] { SoLoud::miniaudio_debugTriggerAudioInterruption(false); });
    if (!waitBarrierReachedFor(DeviceBarrier::audioInterruptionLocked,
                               kProgressMs))
        endRun("the interruption never reached its handler");
    // The pause makes the idle request due; the stop, 100 ms of mixing
    // later, ends the other voice.
    schedulePause(paused, 0.0f);
    scheduleStop(ending, 0.1f);
    EXPECT(waitForVoiceEnded(ending, kParkMs + 200),
           "%s: the voice's end should be reported while an interruption "
           "holds the lifecycle lock (the render worker is waiting for it)",
           what);
    soloud_test::releaseBarrier(DeviceBarrier::audioInterruptionLocked);
    interruption.join();
    EXPECT(waitForVoiceEnded(ending, kProgressMs),
           "%s: the voice's end should be reported", what);
    EXPECT(waitForDeviceState(audioDeviceStopped, kProgressMs),
           "%s: the device should go idle once the lock is free (state %d): "
           "the idle request the worker could not make was lost",
           what, static_cast<int>(getAudioDeviceState()));
    setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
    disposeSound(hash);
    expectNothingLeft(what);
    EXPECT(startAudioDevice() == PlayerErrors::noError &&
               waitForDeviceState(audioDeviceStarted, kProgressMs),
           "%s: the device should start again", what);
}

/// When an OS interruption ends and the idle timeout is finite, the handler
/// restarts the device only if voices are active. Counting them waits for
/// SoLoud's audio mutex: for the mixer's mix, or a stream's seek or decode
/// inside it. The handler must not hold mInterruptionMutex while it waits,
/// since every lifecycle request takes it, and some take nothing else that
/// the mixer holds: an explicit device start (Dart runs it on a worker
/// isolate) clears the interruption latch under it.
///
/// The mixer parks holding the audio mutex, inside a pull stream's seek out
/// of its buffer (pullSeekDiscarding). The interruption's end is then
/// handled up to its count (audioInterruptionCounting), and released into
/// it: it now waits for the parked mixer. A device start must still return.
void deviceStartDoesNotWaitForAnInterruptionsCount()
{
    const char *what = "a device start vs an interruption's voice count";
    std::printf("%s\n", what);

    unsigned int stream = 0;
    const PlayerErrors created =
        setPullBufferStream(&stream, /*maxBufferSize*/ 1u << 20,
                            /*bufferTriggerPosition*/ 0.5, 44100, 2,
                            static_cast<int>(PCM_F32LE),
                            /*audioSizeBytes*/ 64u << 20, nullptr, nullptr,
                            nullptr, nullptr);
    const unsigned int streamVoice =
        created == PlayerErrors::noError && stream != 0 ? playQuietly(stream)
                                                        : 0;
    EXPECT(streamVoice != 0, "%s: a pull stream should play", what);
    if (streamVoice == 0)
    {
        if (stream != 0)
            disposeSound(stream);
        return;
    }
    if (!waitForDeviceState(audioDeviceStarted, kProgressMs))
        endRun("the device never started for the stream");

    // The mixer parks inside the stream's seek, holding the audio mutex. The
    // seek call gets its own thread: with no mixer running it would apply
    // the seek itself, and park.
    soloud_test::armBarrier(DeviceBarrier::pullSeekDiscarding);
    BackgroundCall seeker([&] { seek(streamVoice, 10.0f); });
    if (!waitBarrierReachedFor(DeviceBarrier::pullSeekDiscarding, kProgressMs))
        endRun("the stream's seek never got to discarding its buffer");

    soloud_test::armBarrier(DeviceBarrier::audioInterruptionCounting);
    BackgroundCall interruption(
        [] { SoLoud::miniaudio_debugTriggerAudioInterruption(false); });
    if (!waitBarrierReachedFor(DeviceBarrier::audioInterruptionCounting,
                               kProgressMs))
        endRun("the interruption's end never got to counting the voices");
    soloud_test::releaseBarrier(DeviceBarrier::audioInterruptionCounting);
    EXPECT(!interruption.finishedWithin(kParkMs / 3),
           "%s: the count should wait for the parked mixer", what);

    PlayerErrors started = PlayerErrors::unknownError;
    BackgroundCall start([&] { started = startAudioDevice(); });
    EXPECT(start.finishedWithin(kParkMs),
           "%s: the device start waited for the interruption's handler, "
           "which held the lifecycle lock while it waited for the mixer",
           what);

    soloud_test::releaseBarrier(DeviceBarrier::pullSeekDiscarding);
    EXPECT(interruption.finishedWithin(kProgressMs) &&
               start.finishedWithin(kProgressMs) &&
               seeker.finishedWithin(kProgressMs),
           "%s: everything should finish once the mixer is released", what);
    interruption.join();
    start.join();
    seeker.join();

    EXPECT(started == PlayerErrors::noError,
           "%s: the device start should succeed (%d)", what,
           static_cast<int>(started));
    EXPECT(waitForDeviceState(audioDeviceStarted, kProgressMs),
           "%s: the device should be running (state %d)", what,
           static_cast<int>(getAudioDeviceState()));

    disposeSound(stream);
    expectNothingLeft(what);
}

/// The handler counts the active voices without mInterruptionMutex, then
/// takes it again to ask for the device to start. A voice may stop in
/// between and ask for an idle stop, which that start then supersedes (a
/// start supersedes all idle work), or which stops the device before the
/// start starts it again. The handler must ask for an idle evaluation again
/// after its start, or the device keeps running with nothing to play.
///
/// With a short idle timeout, the handler parks after counting the only
/// voice (audioInterruptionCounted), and the mixer ends that voice and asks
/// for an idle evaluation. The handler is then released: in recount most
/// likely while that idle stop is still pending, in recount-stopped once it
/// has stopped the device. The device going idle at the end proves nothing
/// unless it comes after the handler's start: the scheduler parks in that
/// start (performAudioDeviceStartEntered), the device must run once it is
/// released, and only then go idle.
void deviceGoesIdleWhenAVoiceStopsAfterTheCount(bool idleStopFirst)
{
    const char *what = idleStopFirst
                           ? "a voice stopping after an interruption's count, "
                             "its idle stop done before the recovery"
                           : "a voice stopping after an interruption's count";
    std::printf("%s\n", what);

    setAudioDeviceIdleTimeout(kShortIdleTimeoutMs);
    const unsigned int hash = loadTestWaveform();
    const unsigned int voice = hash != 0 ? playQuietly(hash) : 0;
    EXPECT(hash != 0 && voice != 0, "%s: a waveform should load and play",
           what);
    if (voice == 0)
    {
        setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
        if (hash != 0)
            disposeSound(hash);
        return;
    }
    if (!waitForDeviceState(audioDeviceStarted, kProgressMs))
        endRun("the device never started for the voice");

    soloud_test::armBarrier(DeviceBarrier::audioInterruptionCounted);
    BackgroundCall interruption(
        [] { SoLoud::miniaudio_debugTriggerAudioInterruption(false); });
    if (!waitBarrierReachedFor(DeviceBarrier::audioInterruptionCounted,
                               kProgressMs))
        endRun("the interruption's end never counted the voice");

    // Ended by the mixer, which then asks for an idle evaluation, right after
    // it reports the end on the same thread.
    scheduleStop(voice, 0.02f);
    EXPECT(waitForVoiceEnded(voice, kProgressMs),
           "%s: the voice's end should be reported", what);
    if (idleStopFirst)
        EXPECT(waitForDeviceState(audioDeviceStopped, kProgressMs),
               "%s: the ended voice's idle stop should stop the device "
               "(state %d)",
               what, static_cast<int>(getAudioDeviceState()));
    else
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const int startsBefore = soloud_test::backendDeviceStartCount();
    soloud_test::armBarrier(DeviceBarrier::performAudioDeviceStartEntered);
    soloud_test::releaseBarrier(DeviceBarrier::audioInterruptionCounted);
    interruption.join();
    if (!waitBarrierReachedFor(DeviceBarrier::performAudioDeviceStartEntered,
                               kProgressMs))
        endRun("the interruption's end never had the device started");
    // No idle stop runs while the scheduler is parked in the start.
    const bool stoppedAtStart = getAudioDeviceState() == audioDeviceStopped;
    if (idleStopFirst)
        EXPECT(stoppedAtStart,
               "%s: the device should be stopped when the recovery starts it",
               what);
    soloud_test::releaseBarrier(DeviceBarrier::performAudioDeviceStartEntered);

    EXPECT(waitForDeviceState(audioDeviceStarted, kProgressMs),
           "%s: the device should run after the interruption's start "
           "(state %d)",
           what, static_cast<int>(getAudioDeviceState()));
    if (stoppedAtStart)
        EXPECT(soloud_test::backendDeviceStartCount() > startsBefore,
               "%s: the interruption's start should start the stopped device",
               what);
    EXPECT(waitForDeviceState(audioDeviceStopped, kProgressMs),
           "%s: the device should then go idle (state %d): nothing asked "
           "for an idle stop after the handler's start",
           what, static_cast<int>(getAudioDeviceState()));

    setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
    disposeSound(hash);
    expectNothingLeft(what);
    EXPECT(startAudioDevice() == PlayerErrors::noError &&
               waitForDeviceState(audioDeviceStarted, kProgressMs),
           "%s: the device should start again", what);
}

void deviceGoesIdleWhenAVoiceStopsAfterTheCountPending()
{
    deviceGoesIdleWhenAVoiceStopsAfterTheCount(false);
}

void deviceGoesIdleWhenAVoiceStopsAfterTheCountStopped()
{
    deviceGoesIdleWhenAVoiceStopsAfterTheCount(true);
}

} // namespace

int main(int argc, char **argv)
{
    startHangGuard(120);

    struct Scenario
    {
        const char *name;
        bool renderAhead;
        void (*run)();
    };
    const Scenario kScenarios[] = {
        {"idle", false, mixerDoesNotWaitForTheLifecycleLock},
        {"idle-ahead", true, renderWorkerDoesNotWaitForTheLifecycleLock},
        {"interruption", false, deviceStartDoesNotWaitForAnInterruptionsCount},
        {"recount", false, deviceGoesIdleWhenAVoiceStopsAfterTheCountPending},
        {"recount-stopped", false,
         deviceGoesIdleWhenAVoiceStopsAfterTheCountStopped},
    };

    const char *only = argc > 1 ? argv[1] : nullptr;
    if (only != nullptr)
    {
        bool known = false;
        for (const Scenario &scenario : kScenarios)
            known = known || std::strcmp(only, scenario.name) == 0;
        if (!known)
        {
            std::fprintf(stderr, "Unknown scenario '%s'. Scenarios:", only);
            for (const Scenario &scenario : kScenarios)
                std::fprintf(stderr, " %s", scenario.name);
            std::fprintf(stderr, "\n");
            return 2;
        }
    }

    // Direct mixing first, then the render-ahead ring, each on its own
    // engine.
    for (const bool renderAhead : {false, true})
    {
        bool engineUp = false;
        for (const Scenario &scenario : kScenarios)
        {
            if (scenario.renderAhead != renderAhead ||
                (only != nullptr && std::strcmp(only, scenario.name) != 0))
                continue;
            if (!engineUp)
            {
                // miniaudio opens its null backend on a machine with no
                // audio hardware, so a failure here means a broken
                // environment, not merely a headless one.
                if (!bringUpEngine(renderAhead ? kRenderAheadFrames : 0))
                {
                    tearDownEngine();
                    std::fprintf(
                        stderr,
                        "FATAL: no output device could be opened, not even a "
                        "null backend; the scenarios cannot run.\n"
                        "Set SOLOUD_LIFECYCLE_TEST_ALLOW_NO_DEVICE=1 to "
                        "downgrade this to a skip.\n");
                    if (std::getenv("SOLOUD_LIFECYCLE_TEST_ALLOW_NO_DEVICE"))
                    {
                        std::printf("SKIPPED: no output device\n");
                        return 0;
                    }
                    return 1;
                }
                engineUp = true;
            }
            scenario.run();
        }
        tearDownEngine();
    }

    printSummary();
    return gFailures == 0 ? 0 : 1;
}
