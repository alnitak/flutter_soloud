// Standalone native tests for a sound's filters changed while a play starts
// a voice of the sound.
//
// A play creates its voice's filter instances from the sound's filter
// pointers with SoLoud's audio mutex held (Soloud::insertVoice_internal()),
// and the voice is in the sound's handle list only once the play registers
// it, after that. addFilter(), moveFilter() and removeFilter() on the sound
// change the pointers and the instances of the voices playing it. Each
// scenario parks a play holding the audio mutex, right after it has read the
// sound's first filter pointer and before it creates the voice's instance of
// it (voiceFilterInstancing), and changes the sound's filters on another
// thread meanwhile:
//
//   * remove: removeFilter() of the filter the play has read.
//   * add: addFilter() after it.
//   * insert: addFilter() in front of it.
//   * move: moveFilter() of it behind the next one.
//
// The filter call must not finish while the play is parked: it changes the
// pointers under the audio mutex. Once the play is released, both return,
// and the play's voice holds an instance of each of the sound's filters, in
// the sound's order; so does the voice of a play made afterwards, which
// reads the sound's pointers as the call left them. Without the audio mutex
// the call finishes at once, and the play, released, creates its instance
// of the filter the removal freed (a heap-use-after-free under
// AddressSanitizer). A call that changes the pointers under the mutex but
// only the voices in the handle list misses the play's voice: it keeps an
// instance of the removed filter, whose parent is freed, or lacks the added
// one. A call that changes the voices but not the sound's pointers leaves a
// later play the old chain: the removed filter, freed, or no added one.
//
// Each scenario runs with play() and playScheduled().
//
// fade parks a play later, before it registers its voice
// (voiceBeforeRegistration), and adds back a filter of the sound that was
// fading out (addFilterWithFade()), or fades one out (fadeOutFilter()): the
// voice, created before the call, must have the filter, or not, once
// registered.
//
// Build and run with ./test/common/play_filter_race_test.sh [--asan|--tsan]
// [scenario].

#include "bindings.h"
#include "device_lifecycle_test_hooks.h"
#include "enums.h"
#include "soloud/include/soloud.h"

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
    int soloudTestVoiceFilters(unsigned int handle, int *paramCounts);
    float soloudTestVoiceFilterFadeTarget(unsigned int handle, int slot);
}

namespace
{

using soloud_test::DeviceBarrier;

constexpr int64_t kEngineId = 4005;

// How long the test waits for the filter call while the play is parked. With
// the audio mutex the call cannot finish until the play is released; without
// it, it finishes in well under a millisecond.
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

/// How many parameters a filter of [type] has: what an instance of it holds
/// in mNumParams, which tells the filters of a voice apart.
int paramCount(FilterType type)
{
    int count = 0;
    getFilterParamNamesBounded(type, &count, nullptr, 0);
    return count;
}

// ---------------------------------------------------------------------------
// The plays and the filter calls
// ---------------------------------------------------------------------------

struct Play
{
    const char *name;
    std::function<PlayerErrors(unsigned int hash, unsigned int *handle)> run;
};

const Play kPlays[] = {
    {"play()",
     [](unsigned int hash, unsigned int *handle)
     {
         return play(hash, 0, 0.0f, 0.0f, false, false, 0.0, 0.0, -1, -1,
                     1.0f, handle);
     }},
    {"playScheduled()",
     [](unsigned int hash, unsigned int *handle)
     {
         return playScheduled(hash, 0.0, 0.0, 0, 0.0f, 0.0f, 1.0f, false, 0.0,
                              0.0, -1, -1, handle);
     }},
};

/// A change to the sound's filters: the filters the sound has before it,
/// the call, and the filters it has after it. The play parks on the first
/// filter.
struct FilterChange
{
    const char *name;
    std::vector<FilterType> before;
    std::function<PlayerErrors(unsigned int hash)> run;
    std::vector<FilterType> after;
};

const FilterChange kChanges[] = {
    {"remove",
     {EchoFilter, LofiFilter},
     [](unsigned int hash) { return removeFilter(hash, 0, EchoFilter); },
     {LofiFilter}},
    {"add",
     {EchoFilter},
     [](unsigned int hash) { return addFilter(hash, 0, LofiFilter, -1); },
     {EchoFilter, LofiFilter}},
    {"insert",
     {EchoFilter},
     [](unsigned int hash) { return addFilter(hash, 0, LofiFilter, 0); },
     {LofiFilter, EchoFilter}},
    {"move",
     {EchoFilter, LofiFilter},
     [](unsigned int hash) { return moveFilter(hash, 0, EchoFilter, -1, 1); },
     {LofiFilter, EchoFilter}},
};

/// No voice alive, no sound loaded.
void expectNothingLeft(const char *what)
{
    EXPECT(getVoiceCount() == 0, "%s: %u voice(s) still alive", what,
           getVoiceCount());
    EXPECT(soloudTestSoundCount() == 0, "%s: %d sound(s) still loaded", what,
           soloudTestSoundCount());
}

/// The voice [handle] holds an instance of each filter of [filters], in
/// that order, and nothing else.
void expectVoiceFilters(const char *what, unsigned int handle,
                        const std::vector<FilterType> &filters)
{
    int counts[FILTERS_PER_STREAM] = {};
    const int held = soloudTestVoiceFilters(handle, counts);
    EXPECT(held == static_cast<int>(filters.size()),
           "%s: the voice holds %d filter instance(s), the sound has %zu "
           "filter(s)",
           what, held, filters.size());
    for (int i = 0; i < FILTERS_PER_STREAM; i++)
    {
        const int expected =
            i < static_cast<int>(filters.size()) ? paramCount(filters[i]) : 0;
        EXPECT(counts[i] == expected,
               "%s: slot %d of the voice holds an instance with %d "
               "parameter(s), the sound's filter there has %d",
               what, i, counts[i], expected);
    }
}

/// [play] parks holding the audio mutex, about to create its voice's
/// instance of the sound's first filter, and [change] runs meanwhile.
void raceFilterChangeAgainstParkedPlay(const Play &play,
                                       const FilterChange &change)
{
    char what[96];
    std::snprintf(what, sizeof(what), "%s vs %s()", play.name, change.name);
    std::printf("%s, with the play parked in its voice's filters\n", what);

    const unsigned int hash = loadTestWaveform();
    EXPECT(hash != 0, "%s: the test waveform should load", what);
    if (hash == 0)
        return;
    for (const FilterType filter : change.before)
        EXPECT(addFilter(hash, 0, filter, -1) == PlayerErrors::noError,
               "%s: the sound's filters should be added", what);

    soloud_test::armBarrier(DeviceBarrier::voiceFilterInstancing);
    PlayerErrors played = PlayerErrors::unknownError;
    unsigned int handle = 0;
    BackgroundCall parked([&] { played = play.run(hash, &handle); });
    if (!waitBarrierReachedFor(DeviceBarrier::voiceFilterInstancing,
                               kProgressMs))
        endRun("the play never read the sound's filters");

    // The thread is at its call before the wait below starts: one first
    // scheduled only after the play was released and had registered its
    // voice would find the voice in the sound's handle list, and the wait
    // would pass without the race.
    std::atomic<bool> calling{false};
    PlayerErrors changed = PlayerErrors::unknownError;
    BackgroundCall changing([&] {
        calling.store(true);
        changed = change.run(hash);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kProgressMs);
    while (!calling.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!calling.load())
        endRun("the filter call's thread never started");

    const bool finishedWhileParked = changing.finishedWithin(kParkMs);
    EXPECT(!finishedWhileParked,
           "%s: the filter call finished while the play was creating its "
           "voice's filters from the sound's",
           what);

    soloud_test::releaseBarrier(DeviceBarrier::voiceFilterInstancing);
    if (!parked.finishedWithin(kProgressMs))
        endRun("the parked play never returned once released");
    if (!changing.finishedWithin(kProgressMs))
        endRun("the filter call never returned once the play was released");

    EXPECT(changed == PlayerErrors::noError,
           "%s: the filter call should succeed, got %d", what,
           static_cast<int>(changed));
    EXPECT(played == PlayerErrors::noError && handle != 0,
           "%s: the play should succeed, got %d", what,
           static_cast<int>(played));
    if (handle != 0)
        expectVoiceFilters(what, handle, change.after);

    // A play made after the race creates its voice's filters from the
    // sound's own pointers, which the call must have changed too: left as
    // they were, a removed filter would be created from freed memory.
    char later[128];
    std::snprintf(later, sizeof(later), "%s, a play after it", what);
    unsigned int laterHandle = 0;
    const PlayerErrors playedLater = play.run(hash, &laterHandle);
    EXPECT(playedLater == PlayerErrors::noError && laterHandle != 0,
           "%s: the play should succeed, got %d", later,
           static_cast<int>(playedLater));
    if (laterHandle != 0)
        expectVoiceFilters(later, laterHandle, change.after);

    disposeSound(hash);
    expectNothingLeft(what);
}

/// [play] has created its voice and not registered it yet when a filter of
/// the sound fading out to be removed is added back with
/// addFilterWithFade() ([back]; insertVoice_internal() created the voice
/// without it), or one is faded out with fadeOutFilter(). The call fades the
/// filter on the voices in the sound's handle list, which this one is not in
/// yet: once registered it must have the filter, or not, like the sound's
/// other voices, and not play dry, or wet.
void raceFadeAgainstRegistration(const Play &play, bool back)
{
    char what[96];
    std::snprintf(what, sizeof(what), "%s vs %s", play.name,
                  back ? "addFilterWithFade()" : "fadeOutFilter()");
    std::printf("%s, with the play parked before registering its voice\n",
                what);

    const unsigned int hash = loadTestWaveform();
    EXPECT(hash != 0, "%s: the test waveform should load", what);
    if (hash == 0)
        return;
    EXPECT(addFilter(hash, 0, EchoFilter, -1) == PlayerErrors::noError,
           "%s: the sound's filter should be added", what);
    if (back)
        EXPECT(fadeOutFilter(hash, 0, EchoFilter, -1, 0.0) ==
                   PlayerErrors::noError,
               "%s: the filter should fade out", what);

    soloud_test::armBarrier(DeviceBarrier::voiceBeforeRegistration);
    PlayerErrors played = PlayerErrors::unknownError;
    unsigned int handle = 0;
    BackgroundCall parked([&] { played = play.run(hash, &handle); });
    if (!waitBarrierReachedFor(DeviceBarrier::voiceBeforeRegistration,
                               kProgressMs))
        endRun("the play never reached its voice's registration");
    const PlayerErrors faded =
        back ? addFilterWithFade(hash, 0, EchoFilter, -1, -1, 0.25)
             : fadeOutFilter(hash, 0, EchoFilter, -1, 0.25);
    EXPECT(faded == PlayerErrors::noError, "%s: the call should succeed, got %d",
           what, static_cast<int>(faded));
    soloud_test::releaseBarrier(DeviceBarrier::voiceBeforeRegistration);
    if (!parked.finishedWithin(kProgressMs))
        endRun("the parked play never returned once released");

    EXPECT(played == PlayerErrors::noError && handle != 0,
           "%s: the play should succeed, got %d", what,
           static_cast<int>(played));
    if (handle != 0)
    {
        const float target = soloudTestVoiceFilterFadeTarget(handle, 0);
        EXPECT(target == (back ? 1.0f : 0.0f),
               "%s: the voice's filter fades to %g: it plays %s", what,
               target, back ? "dry" : "wet");
    }

    disposeSound(hash);
    expectNothingLeft(what);
}

} // namespace

int main(int argc, char **argv)
{
    startHangGuard(240);

    const char *only = argc > 1 ? argv[1] : nullptr;
    if (only != nullptr)
    {
        bool known = std::strcmp(only, "fade") == 0;
        for (const FilterChange &change : kChanges)
            known = known || std::strcmp(only, change.name) == 0;
        if (!known)
        {
            std::fprintf(stderr, "Unknown scenario '%s'. Scenarios:", only);
            for (const FilterChange &change : kChanges)
                std::fprintf(stderr, " %s", change.name);
            std::fprintf(stderr, " fade\n");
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

    for (const FilterChange &change : kChanges)
    {
        if (only != nullptr && std::strcmp(only, change.name) != 0)
            continue;
        for (const Play &play : kPlays)
            raceFilterChangeAgainstParkedPlay(play, change);
    }
    if (only == nullptr || std::strcmp(only, "fade") == 0)
    {
        for (const Play &play : kPlays)
        {
            raceFadeAgainstRegistration(play, true);
            raceFadeAgainstRegistration(play, false);
        }
    }
    tearDownEngine();

    printSummary();
    return gFailures == 0 ? 0 : 1;
}
