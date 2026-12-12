// Standalone native tests for calls that use a sound while it is disposed on
// another thread.
//
// A play, a filter call or any other call that addresses a sound looks it up
// under Player::sounds_mutex and goes on using it once that mutex is released.
// disposeSound() and disposeAllSound() take the sound out of the Player under
// the same mutex and destroy it. Each call pins the sound when it looks it up
// (Player::SoundUse), and a disposal waits, holding no lock, for the pins to
// go before it destroys the sound. A play registers its voice under
// sounds_mutex and stops the voice instead when the sound was disposed
// meanwhile: the disposal has already stopped the voices it could see.
//
// Each scenario parks one call right after its lookup (soundUseLookedUp) and
// starts a disposal meanwhile:
//
//   * play: every play variant, against disposeSound() and disposeAllSound().
//   * lookup: the calls that address a sound by its hash or by one of its
//     voices: the filter calls on a sound or a voice, the waveform and 3D
//     defaults, getLength(), countAudioSource() and seek().
//   * pause: setPause(), setPauseWithFade() and pauseSwitch() on a voice of a
//     BufferStream, which go on to take the stream's buffering pause for the
//     user's (BufferStream::takeBufferingPause()) after the lookup.
//
// The disposal must not finish while the call is parked. Once the call is
// released, both return, and no voice, handle (in a sound's list or in the
// Player's handle index) or sound is left. Without the
// pins the disposal frees the sound at once and the call, released, uses it:
// a heap-use-after-free under AddressSanitizer, and with a play a voice on a
// destroyed sound.
//
// Build and run with ./test/common/play_dispose_race_test.sh [--asan|--tsan]
// [scenario].

#include "bindings.h"
#include "device_lifecycle_test_hooks.h"
#include "enums.h"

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
    unsigned int soloudTestEngineGeneration();
    void soloudTestForwardVoiceEnd(unsigned int handle, unsigned int generation);
    int soloudTestSoundCount();
    int soloudTestSoundHandleCount();
    int soloudTestVoiceIsValid(unsigned int handle);
}

namespace
{

using soloud_test::DeviceBarrier;

constexpr int64_t kEngineId = 4004;

// How long the test waits for a disposal while a call is parked with the
// sound looked up. With the pins the disposal cannot finish until the call is
// released; without them it finishes in well under a millisecond.
constexpr long long kParkMs = 300;

// Long enough that the idle policy never stops the device during a test.
constexpr int64_t kQuietIdleTimeoutMs = 600000;

// Bound on waits for work that needs no lock the test holds back. Generous,
// since passing runs take milliseconds; only a deadlocked run waits this long.
constexpr long long kProgressMs = 5000;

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

// ---------------------------------------------------------------------------
// Bounded waits
// ---------------------------------------------------------------------------

/// soloud_test::waitBarrierReached() with a bound, which it does not have: a
/// helper thread waits for the barrier and reports back. The helper stays
/// blocked until the barrier is reached, so after a false return the run
/// ends (endRun()).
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

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------

void onVoiceEnded(unsigned int *handle) { std::free(handle); }

void onFileLoaded(enum PlayerErrors *e, char *name, unsigned int *hash,
                  uint64_t *counter)
{
    std::free(e);
    std::free(name);
    std::free(hash);
    std::free(counter);
}

void onStateChanged(enum PlayerStateEvents *state) { std::free(state); }

bool bringUpEngine()
{
    setAudioDeviceIdleTimeout(kQuietIdleTimeoutMs);
    prepareEngineInit(kEngineId);
    const PlayerErrors err = initEngine(-1, 44100, 2048, 2, 1, 0, 0);
    if (err != PlayerErrors::noError)
        return false;
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, kEngineId);
    return isInited() != 0;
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

// ---------------------------------------------------------------------------
// The calls and the disposals
// ---------------------------------------------------------------------------

/// The sound a call addresses, and a voice of it.
struct Target
{
    unsigned int hash;
    unsigned int voice;
};

/// A call that looks a sound up and uses it, through its FFI export as Dart
/// reaches it. [result] is its error code, 0 for a call that has none.
struct Call
{
    const char *name;
    std::function<int(const Target &, unsigned int *handle)> run;
};

int playCall(PlayerErrors err) { return static_cast<int>(err); }

const Call kPlays[] = {
    {"play()",
     [](const Target &t, unsigned int *handle)
     {
         return playCall(play(t.hash, 0, 0.0f, 0.0f, false, false, 0.0, 0.0,
                              -1, -1, 1.0f, handle));
     }},
    {"playClocked()",
     [](const Target &t, unsigned int *handle)
     {
         return playCall(playClocked(t.hash, 0.0, 0, 0.0f, 0.0f, 1.0f, false,
                                     0.0, 0.0, -1, -1, handle));
     }},
    {"playScheduled()",
     [](const Target &t, unsigned int *handle)
     {
         return playCall(playScheduled(t.hash, 0.0, 0.0, 0, 0.0f, 0.0f, 1.0f,
                                       false, 0.0, 0.0, -1, -1, handle));
     }},
    {"play3d()",
     [](const Target &t, unsigned int *handle)
     {
         return playCall(play3dWithLoopPoints(
             t.hash, 0, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false,
             false, 0.0, 0.0, -1, -1, 1.0f, handle));
     }},
    {"play3dClocked()",
     [](const Target &t, unsigned int *handle)
     {
         return playCall(play3dClocked(t.hash, 0.0, 0, 0.0f, 0.0f, 0.0f, 0.0f,
                                       0.0f, 0.0f, 0.0f, 1.0f, false, 0.0,
                                       0.0, -1, -1, handle));
     }},
    {"play3dScheduled()",
     [](const Target &t, unsigned int *handle)
     {
         return playCall(play3dScheduled(t.hash, 0.0, 0.0, 0, 0.0f, 0.0f,
                                         0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                         false, 0.0, 0.0, -1, -1, handle));
     }},
};

constexpr int kCustomFilterId = 0;

const Call kLookups[] = {
    // Filters of a sound, by its hash.
    {"isFilterActive()",
     [](const Target &t, unsigned int *)
     {
         int index = -1;
         return static_cast<int>(
             isFilterActive(t.hash, 0, FilterType::EchoFilter, &index));
     }},
    {"addFilter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             addFilter(t.hash, 0, FilterType::LofiFilter, -1));
     }},
    {"moveFilter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             moveFilter(t.hash, 0, FilterType::EchoFilter, -1, 0));
     }},
    {"removeFilter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             removeFilter(t.hash, 0, FilterType::EchoFilter));
     }},
    {"addFilterWithFade()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(addFilterWithFade(
             t.hash, 0, FilterType::LofiFilter, -1, -1, 0.5));
     }},
    {"fadeOutFilter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             fadeOutFilter(t.hash, 0, FilterType::EchoFilter, -1, 0.5));
     }},
    {"getFilterFadeOutState()",
     [](const Target &t, unsigned int *)
     {
         int state = 0;
         return static_cast<int>(getFilterFadeOutState(
             t.hash, 0, FilterType::EchoFilter, -1, &state));
     }},
    {"addCustomFilter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             addCustomFilter(t.hash, 0, kCustomFilterId + 1, -1));
     }},
    {"removeCustomFilter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             removeCustomFilter(t.hash, 0, kCustomFilterId));
     }},
    {"isCustomFilterActive()",
     [](const Target &t, unsigned int *)
     {
         int index = -1;
         return static_cast<int>(
             isCustomFilterActive(t.hash, 0, kCustomFilterId, &index));
     }},
    {"setCustomFilterCallback()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(setCustomFilterCallback(
             t.hash, 0, kCustomFilterId, nullptr, nullptr, 0, ""));
     }},
    {"setCustomFilterParamDefinition()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(setCustomFilterParamDefinition(
             t.hash, 0, kCustomFilterId, 0, "gain", 0.0f, 1.0f, 0.5f));
     }},
    // Filters of a sound, by one of its voices.
    {"setFilterParams()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             setFilterParams(t.voice, 0, FilterType::EchoFilter, 0, 0.5f));
     }},
    {"getFilterParams()",
     [](const Target &t, unsigned int *)
     {
         float value = 0.0f;
         return static_cast<int>(
             getFilterParams(t.voice, 0, FilterType::EchoFilter, 0, &value));
     }},
    {"fadeFilterParameter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(fadeFilterParameter(
             t.voice, 0, FilterType::EchoFilter, 0, 0.5f, 1.0f));
     }},
    {"oscillateFilterParameter()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(oscillateFilterParameter(
             t.voice, 0, FilterType::EchoFilter, 0, 0.0f, 1.0f, 1.0f));
     }},
    {"setCustomFilterParams()",
     [](const Target &t, unsigned int *)
     {
         return static_cast<int>(
             setCustomFilterParams(t.voice, 0, kCustomFilterId, 0, 0.5f));
     }},
    // The sound itself.
    {"getLength()",
     [](const Target &t, unsigned int *)
     {
         getLength(t.hash);
         return 0;
     }},
    {"setWaveformFreq()",
     [](const Target &t, unsigned int *)
     {
         setWaveformFreq(t.hash, 220.0f);
         return 0;
     }},
    {"set3dDefaultMinMaxDistance()",
     [](const Target &t, unsigned int *)
     {
         set3dDefaultMinMaxDistance(t.hash, 1.0f, 100.0f);
         return 0;
     }},
    {"countAudioSource()",
     [](const Target &t, unsigned int *) { return countAudioSource(t.hash); }},
    {"seek()",
     [](const Target &t, unsigned int *)
     { return static_cast<int>(seek(t.voice, 0.0f)); }},
};

/// The pause calls on a voice of a BufferStream: the user's pause takes the
/// stream's buffering pause, through the stream, after the lookup.
const Call kPauses[] = {
    {"setPause()",
     [](const Target &t, unsigned int *)
     { return static_cast<int>(setPause(t.voice, true)); }},
    {"setPauseWithFade()",
     [](const Target &t, unsigned int *)
     { return static_cast<int>(setPauseWithFade(t.voice, 1, 0.05)); }},
    {"pauseSwitch()",
     [](const Target &t, unsigned int *)
     { return static_cast<int>(pauseSwitch(t.voice)); }},
};

enum class Disposal
{
    oneSound,
    allSounds,
};

const char *disposalName(Disposal disposal)
{
    return disposal == Disposal::allSounds ? "disposeAllSound()"
                                           : "disposeSound(hash)";
}

/// No voice alive, no handle registered, no sound loaded.
void expectNothingLeft(const char *what)
{
    EXPECT(getVoiceCount() == 0, "%s: %u voice(s) still alive", what,
           getVoiceCount());
    EXPECT(getActiveVoiceCount() == 0, "%s: %u handle(s) still registered",
           what, getActiveVoiceCount());
    // getActiveVoiceCount() counts the handles of the sounds still loaded. A
    // voice registered on a sound already taken out of the Player is in the
    // handle index only, and its end does not remove it from there once no
    // sound is left (removeHandle()).
    EXPECT(soloudTestSoundHandleCount() == 0,
           "%s: %d handle(s) still mapped to a sound", what,
           soloudTestSoundHandleCount());
    EXPECT(soloudTestSoundCount() == 0, "%s: %d sound(s) still loaded", what,
           soloudTestSoundCount());
}

/// A waveform with an echo filter and a custom filter, and a voice of it.
bool prepareTarget(const char *what, Target &target)
{
    target = {loadTestWaveform(), 0};
    EXPECT(target.hash != 0, "%s: the test waveform should load", what);
    if (target.hash == 0)
        return false;
    EXPECT(addFilter(target.hash, 0, FilterType::EchoFilter, -1) ==
               PlayerErrors::noError,
           "%s: the echo filter should be added", what);
    EXPECT(addCustomFilter(target.hash, 0, kCustomFilterId, -1) ==
               PlayerErrors::noError,
           "%s: the custom filter should be added", what);
    const PlayerErrors err = play(target.hash, 0, 0.0f, 0.0f, false, true,
                                  0.0, 0.0, -1, -1, 1.0f, &target.voice);
    EXPECT(err == PlayerErrors::noError && target.voice != 0,
           "%s: the sound should play (error %d)", what,
           static_cast<int>(err));
    return target.voice != 0;
}

/// A BufferStream with a second of audio, and a voice of it.
bool prepareStreamTarget(const char *what, Target &target)
{
    constexpr unsigned int kSampleRate = 44100;
    constexpr unsigned int kChannels = 2;
    target = {0, 0};
    PlayerErrors err = setBufferStream(
        &target.hash, 1u << 22, /*bufferingType: preserved*/ 0,
        /*bufferingTimeNeeds*/ 0.0, kSampleRate, kChannels,
        static_cast<int>(PCM_F32LE), nullptr, nullptr);
    EXPECT(err == PlayerErrors::noError && target.hash != 0,
           "%s: the buffer stream should be created (error %d)", what,
           static_cast<int>(err));
    if (target.hash == 0)
        return false;
    const std::vector<float> pcm(kSampleRate * kChannels, 0.01f);
    err = addAudioDataStream(
        target.hash, reinterpret_cast<const unsigned char *>(pcm.data()),
        static_cast<unsigned int>(pcm.size() * sizeof(float)));
    EXPECT(err == PlayerErrors::noError,
           "%s: the stream should take its audio (error %d)", what,
           static_cast<int>(err));
    err = play(target.hash, 0, 0.0f, 0.0f, false, false, 0.0, 0.0, -1, -1,
               1.0f, &target.voice);
    EXPECT(err == PlayerErrors::noError && target.voice != 0,
           "%s: the stream should play (error %d)", what,
           static_cast<int>(err));
    return target.voice != 0;
}

/// [call] parks right after it has looked the sound [prepare] makes up, and
/// [disposal] runs meanwhile. Returns [call]'s result; [handle] is the voice
/// it made, if any.
int raceDisposalAgainstParkedCall(
    const Call &call, Disposal disposal, const char *what,
    unsigned int *handle,
    bool (*prepare)(const char *, Target &) = prepareTarget)
{
    Target target;
    if (!prepare(what, target))
    {
        disposeAllSound();
        return -1;
    }

    soloud_test::armBarrier(DeviceBarrier::soundUseLookedUp);
    int result = -1;
    BackgroundCall parked([&] { result = call.run(target, handle); });
    if (!waitBarrierReachedFor(DeviceBarrier::soundUseLookedUp, kProgressMs))
        endRun("the call never looked the sound up");

    const unsigned int hash = target.hash;
    BackgroundCall disposing(
        [disposal, hash]
        {
            if (disposal == Disposal::allSounds)
                disposeAllSound();
            else
                disposeSound(hash);
        });

    const bool finishedWhileParked = disposing.finishedWithin(kParkMs);
    EXPECT(!finishedWhileParked,
           "%s: the disposal finished while the call was parked between its "
           "lookup and its use of the sound",
           what);

    soloud_test::releaseBarrier(DeviceBarrier::soundUseLookedUp);
    if (!parked.finishedWithin(kProgressMs))
        endRun("the parked call never returned once released");
    if (!disposing.finishedWithin(kProgressMs))
        endRun("the disposal never returned once the call was released");
    return result;
}

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------

void racePlaysAgainstDisposals()
{
    for (const Disposal disposal : {Disposal::oneSound, Disposal::allSounds})
    {
        for (const Call &call : kPlays)
        {
            char what[96];
            std::snprintf(what, sizeof(what), "%s vs %s", call.name,
                          disposalName(disposal));
            std::printf("%s, with the play parked after its lookup\n", what);

            unsigned int handle = 0;
            const int result =
                raceDisposalAgainstParkedCall(call, disposal, what, &handle);
            EXPECT(result == static_cast<int>(PlayerErrors::noError) ||
                       result ==
                           static_cast<int>(PlayerErrors::soundHashNotFound),
                   "%s: the play should succeed or find no sound, got %d",
                   what, result);
            if (result == static_cast<int>(PlayerErrors::noError))
                EXPECT(handle != 0 && soloudTestVoiceIsValid(handle) == 0,
                       "%s: the play's voice should have been stopped", what);
            else
                EXPECT(handle == 0, "%s: a failed play returns no handle",
                       what);
            expectNothingLeft(what);
        }
    }
}

void raceLookupsAgainstDisposals()
{
    for (const Disposal disposal : {Disposal::oneSound, Disposal::allSounds})
    {
        for (const Call &call : kLookups)
        {
            char what[96];
            std::snprintf(what, sizeof(what), "%s vs %s", call.name,
                          disposalName(disposal));
            std::printf("%s, with the call parked after its lookup\n", what);

            unsigned int handle = 0;
            raceDisposalAgainstParkedCall(call, disposal, what, &handle);
            expectNothingLeft(what);
        }
    }
}

/// The main browser thread can process a voice end posted by an
/// AudioWorklet only after a new engine has reused the same handle.
void staleVoiceEnd()
{
    tearDownEngine();
    if (!bringUpEngine())
        endRun("failed to start the old session");
    Target old;
    if (!prepareTarget("old session", old))
        endRun("failed to play in the old session");
    const auto generation = soloudTestEngineGeneration();
    tearDownEngine();
    if (!bringUpEngine())
        endRun("failed to start the new session");
    Target current;
    if (!prepareTarget("new session", current))
        endRun("failed to play in the new session");
    EXPECT(generation != soloudTestEngineGeneration(), "same generation");
    EXPECT(old.voice == current.voice, "handle was not reused");
    soloudTestForwardVoiceEnd(old.voice, generation);
    EXPECT(soloudTestSoundHandleCount() == 1 && getActiveVoiceCount() == 1,
           "stale callback removed the new voice");
    disposeAllSound();
    expectNothingLeft("new session");
}

void endBeforeRegistration()
{
    const auto hash = loadTestWaveform();
    unsigned int voice = 0;
    soloud_test::armBarrier(DeviceBarrier::voiceBeforeRegistration);
    BackgroundCall starting([&] {
        playClocked(hash, 0, 0, 1, 0, 1, false, 0, 0, -1, -1, &voice);
    });
    if (!waitBarrierReachedFor(DeviceBarrier::voiceBeforeRegistration, kProgressMs))
        endRun("clocked play never reached registration");
    EXPECT(getVoiceCount() == 1, "clocked voice did not start");
    // Force the end callback in the same window as a short sound ending
    // on the mixer before playClocked returns.
    stopAll();
    EXPECT(getVoiceCount() == 0, "voice did not end before registration");
    soloud_test::releaseBarrier(DeviceBarrier::voiceBeforeRegistration);
    starting.join();
    EXPECT(soloudTestSoundHandleCount() == 0,
           "registered an ended handle with no callback left to remove it");
    disposeAllSound();
    expectNothingLeft("end before registration");
}

void countDuringDispatch()
{
    const auto limit = getMaxActiveVoiceCount();
    setMaxActiveVoiceCount(1);
    const auto first = loadTestWaveform();
    const auto second = loadTestWaveform();
    unsigned int voice = 0;
    if (play(first, 0, 1, 0, true, false, 0, 0, -1, -1, 1, &voice) != noError)
        endRun("failed to start the paused voice");
    EXPECT(getActiveVoiceCount() == 1, "a paused voice counts");

    soloud_test::armBarrier(DeviceBarrier::voiceEndedBeforeRemoval);
    BackgroundCall stopping([&] { stop(voice); });
    if (!waitBarrierReachedFor(DeviceBarrier::voiceEndedBeforeRemoval, kProgressMs))
        endRun("stop did not reach voice-ended dispatch");
    EXPECT(!soloudTestVoiceIsValid(voice) && soloudTestSoundHandleCount() == 1,
           "the ended handle must still be pending removal");
    EXPECT(getActiveVoiceCount() == 0, "the ended voice still counts");
    unsigned int next = 0;
    EXPECT(play(second, 0, 1, 0, true, false, 0, 0, -1, -1, 1, &next) == noError,
           "an ended voice blocked another sound at the limit");
    soloud_test::releaseBarrier(DeviceBarrier::voiceEndedBeforeRemoval);
    stopping.join();
    EXPECT(next && soloudTestVoiceIsValid(next), "lost the new voice");
    disposeAllSound();
    setMaxActiveVoiceCount(limit);
    expectNothingLeft("count during dispatch");
}

void restartReleasedStream()
{
    unsigned int hash = 0;
    if (setBufferStream(&hash, 1u << 20, /*released*/ 1, 0, 44100, 2,
                        PCM_F32LE, nullptr, nullptr) != noError)
        endRun("failed to create released stream");
    const float frame[2] = {};
    EXPECT(addAudioDataStream(hash, reinterpret_cast<const unsigned char *>(frame),
                              sizeof(frame)) == noError, "delivery failed");
    auto start = [&](unsigned int &h) {
        return play(hash, 0, 1, 0, true, false, 0, 0, -1, -1, 1, &h);
    };
    unsigned int first = 0, next = 0;
    EXPECT(start(first) == noError, "first stream voice failed");
    EXPECT(start(next) == bufferStreamCanBePlayedOnlyOnce,
           "two live voices were allowed on a released stream");
    soloud_test::armBarrier(DeviceBarrier::voiceEndedBeforeRemoval);
    BackgroundCall stopping([&] { stop(first); });
    if (!waitBarrierReachedFor(DeviceBarrier::voiceEndedBeforeRemoval, kProgressMs))
        endRun("stop did not reach voice-ended dispatch");
    EXPECT(!soloudTestVoiceIsValid(first), "old voice still alive");
    EXPECT(start(next) == noError, "the ended voice blocked a released stream restart");
    soloud_test::releaseBarrier(DeviceBarrier::voiceEndedBeforeRemoval);
    stopping.join();
    EXPECT(next && soloudTestVoiceIsValid(next), "lost the restarted stream");
    disposeSound(hash);
}

void deliveryDuringPause()
{
    Target target;
    if (!prepareStreamTarget("delivery during pause", target))
        endRun("could not start stream");
    soloud_test::armBarrier(DeviceBarrier::soundUseLookedUp);
    PlayerErrors result = noError;
    BackgroundCall pausing([&] { result = setPause(target.voice, true); });
    if (!waitBarrierReachedFor(DeviceBarrier::soundUseLookedUp, kProgressMs))
        endRun("pause never looked up the stream");
    const float frame[2] = {};
    EXPECT(addAudioDataStream(target.hash,
                              reinterpret_cast<const unsigned char *>(frame),
                              sizeof(frame)) == noError,
           "delivery failed");
    soloud_test::releaseBarrier(DeviceBarrier::soundUseLookedUp);
    pausing.join();
    EXPECT(result == noError && getPause(target.voice),
           "the delivery resumed a voice the user paused");
    disposeSound(target.hash);
}

void racePausesAgainstDisposals()
{
    for (const Disposal disposal : {Disposal::oneSound, Disposal::allSounds})
    {
        for (const Call &call : kPauses)
        {
            char what[96];
            std::snprintf(what, sizeof(what), "%s on a buffer stream vs %s",
                          call.name, disposalName(disposal));
            std::printf("%s, with the call parked after its lookup\n", what);

            unsigned int handle = 0;
            raceDisposalAgainstParkedCall(call, disposal, what, &handle,
                                          prepareStreamTarget);
            expectNothingLeft(what);
        }
    }
}

} // namespace

int main(int argc, char **argv)
{
    startHangGuard(240);

    struct Scenario
    {
        const char *name;
        void (*run)();
    };
    const Scenario kScenarios[] = {
        {"play", racePlaysAgainstDisposals},
        {"lookup", raceLookupsAgainstDisposals},
        {"pause", racePausesAgainstDisposals},
        {"delivery", deliveryDuringPause},
        {"released", restartReleasedStream},
        {"count", countDuringDispatch},
        {"stale", staleVoiceEnd},
        {"registration", endBeforeRegistration},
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

    // miniaudio opens its null backend on a machine with no audio hardware,
    // so a failure here means a broken environment, not merely a headless
    // one.
    if (!bringUpEngine())
    {
        tearDownEngine();
        std::fprintf(stderr,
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

    for (const Scenario &scenario : kScenarios)
    {
        if (only != nullptr && std::strcmp(only, scenario.name) != 0)
            continue;
        scenario.run();
    }
    tearDownEngine();

    printSummary();
    return gFailures == 0 ? 0 : 1;
}
