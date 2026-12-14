// Standalone native tests of the voice reads that do not take the audio mutex
// (flutter_soloud local patch "published voice state").
//
// The mixer holds SoLoud's audio mutex for a whole mix block, and a block
// runs every voice's getAudio(): file reads and decoding for streamed
// sources. getVolume(), getPan(), getPause(), getStreamPosition(),
// isValidVoiceHandle(), isVoiceGroup(), getFadeOutTimeLeft() and
// getEngineTime() took that mutex, so a read made from the UI thread waited
// for the rest of the block. They now read a copy of each voice that every
// release of the mutex refreshes, and must still answer what the locked read
// answered. Cases (run one by naming it):
//
//   stalled-mix      A source stalls 400 ms inside getAudio(), in the middle
//                    of a block. Every read, of that voice, of another one
//                    fading to a pause, of a voice group, and the engine
//                    time, returns at once with the state from before the
//                    block. Direct mix and render-ahead ring.
//   locked-answers   A seeded run of plays, stops, sets, fades, pauses with a
//                    fade, holds for a seek, seeks, scheduled pauses and
//                    stops, voice groups and mixed blocks, with voices that
//                    end and slots that are reused (and retired voices, with
//                    the ring). After every step, every read of every handle
//                    (live, stale, a group, made up) returns what the same
//                    read made under the audio mutex returns. Every read
//                    of a step is made before the first locked one, whose
//                    release publishes again. Direct mix and render-ahead
//                    ring.
//   no-wait-top-up   With the render worker running but parked, so that it
//                    mixes nothing, the device's read finds the ring short
//                    and mixes a quantum itself
//                    (renderRingTopUpNoWait_internal()), which releases the
//                    mutex on its own. Every read made right after it
//                    returns what the locked read returns.
//   read-after-set   With a mixer running, a read right after a set returns
//                    the value set.
//   global-volume    With the mixer running a global volume fade, fades
//                    started from another thread and getGlobalVolume()
//                    read only what the mutex's releases published (meant
//                    for ThreadSanitizer: the mixer writes the volume during
//                    a fade); a read right after a set returns the value
//                    set, and a fade ends at its target. The same with the
//                    AudioWorklet's getter, whose read also returns at once
//                    while the audio mutex is held. A fade that
//                    replaces a running one while a block that has moved the
//                    volume on is stalled starts from the volume the block
//                    reached, not the one published before it.
//   voice-limit      getMaxActiveVoiceCount() read while the limit changes
//                    reads one of the limits set (meant for ThreadSanitizer),
//                    and returns at once while the audio mutex is held.
//   stale-handle     A handle whose slot holds another voice now reads as no
//                    voice, never as the other one.
//   bit-exact        A paused voice's volume and pan set from 0 to -0 read
//                    -0, and a volume set to NaN is published once, not
//                    again on every release of the mutex.
//   mid-block-pause  A source pauses its own voice inside getAudio() and
//                    tells another thread, as a pull stream that runs out of
//                    data does. A read made on its word, before the block
//                    ends, reads the voice paused, and at once. A test
//                    source, and the plugin's BufferStream and
//                    PullBufferStream running dry, whose word is their
//                    buffering callback.
//   stress           Plays, stops, sets and voice groups on one thread, the
//                    mixer on another (direct; ring with its device-thread
//                    top-up), and readers that check every value they read
//                    is the one of the handle they asked about. Meant for
//                    ThreadSanitizer.
//
// Null backend, no audio device, no assets: the tests mix by hand, from a
// mixer thread where they need one. The cases on the plugin's streams start
// its engine (bindings.cpp) on miniaudio's null backend, and stop its
// device. The render worker is held with a test barrier
// (device_lifecycle_test_hooks.h). Build and run from the flutter_soloud
// repository root with:
//
//   ./test/common/published_voice_state_test.sh [--asan|--tsan] [case]

#include "bindings.h"
#include "device_lifecycle_test_hooks.h"
#include "enums.h"
#include "player.h"
#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

// The plugin's Player (bindings.cpp), for the cases on its streams.
extern "C" std::unique_ptr<Player> &player;

namespace {

constexpr unsigned int kSampleRate = 44100;
constexpr unsigned int kQuantum = 512;
constexpr unsigned int kDevicePeriod = 256;
constexpr unsigned int kRenderAhead = 2048;
// How long a source stalls inside getAudio(), and how long a read may take
// meanwhile: a read that waited for the block takes the whole stall.
constexpr int kStallMs = 400;
constexpr double kMaxReadMs = 50.0;

std::atomic<int> gFailures{0};
std::atomic<int> gAssertions{0};

#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::fprintf(stderr, "  FAIL [%s:%d] " format "\n", \
                     __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

// Ends the run, failed: the mixer is still busy past a wait, and the case
// would go on, and deinit() the engine, under it. The cases after it don't
// run.
[[noreturn]] void endRun(const char *aWhy)
{
    ++gAssertions;
    ++gFailures;
    std::fprintf(stderr, "  FAIL: %s\n  Ending the run here, without deinit().\n", aWhy);
    std::printf("\n%d assertions, %d failures\n", gAssertions.load(), gFailures.load());
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(1);
}

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point aStart)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - aStart).count();
}

template <typename Predicate>
bool waitFor(Predicate aPredicate, int aLimitMs)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(aLimitMs);
    while (!aPredicate())
    {
        if (Clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    return true;
}

// ---- Test source --------------------------------------------------------------

// What a test does to a source from outside: stall its next getAudio().
struct Stall
{
    std::atomic<bool> armed{false};
    std::atomic<bool> inside{false};
};

class ToneSnapshot final : public SoLoud::SourceStateSnapshot {
public:
    unsigned int offset = 0;
};

class Tone;

// Mono, a constant level, endless or `frames` long. Restorable, so the ring
// re-mixes it and keeps it for a while after it ends (a retired voice). Seeks
// are exact. With a Stall armed, the next getAudio() sleeps kStallMs first,
// like a slow file read inside the mix.
class ToneInstance final : public SoLoud::AudioSourceInstance {
public:
    explicit ToneInstance(const Tone &aParent) : mParent(aParent) {}
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize) override;
    bool hasEnded() override;
    SoLoud::result seek(double aSeconds, float *, unsigned int) override
    {
        mOffset = static_cast<unsigned int>(std::floor(aSeconds * mBaseSamplerate));
        mStreamPosition = aSeconds;
        return SoLoud::SO_NO_ERROR;
    }
    SoLoud::result rewind() override
    {
        mOffset = 0;
        mStreamPosition = 0;
        return SoLoud::SO_NO_ERROR;
    }
    bool canBeRetired() override { return true; }
    SoLoud::SourceStateSnapshot *captureSourceState() override
    {
        ToneSnapshot *snapshot = new ToneSnapshot();
        snapshot->offset = mOffset;
        return snapshot;
    }
    void restoreSourceState(SoLoud::SourceStateSnapshot *aState) override
    {
        mOffset = static_cast<ToneSnapshot *>(aState)->offset;
    }

private:
    const Tone &mParent;
    unsigned int mOffset = 0;
};

class Tone final : public SoLoud::AudioSource {
public:
    explicit Tone(float aLevel = 0.25f, unsigned int aFrames = 0, Stall *aStall = nullptr)
        : level(aLevel), frames(aFrames), stall(aStall)
    {
        mBaseSamplerate = static_cast<float>(kSampleRate);
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance *createInstance() override { return new ToneInstance(*this); }

    const float level;
    const unsigned int frames;
    Stall *const stall;
};

unsigned int ToneInstance::getAudio(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize)
{
    if (mParent.stall != nullptr && mParent.stall->armed.exchange(false))
    {
        mParent.stall->inside.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(kStallMs));
        mParent.stall->inside.store(false);
    }
    unsigned int count = aSamples;
    if (mParent.frames != 0)
        count = std::min(aSamples, mParent.frames - std::min(mOffset, mParent.frames));
    for (unsigned int ch = 0; ch < mChannels; ch++)
        for (unsigned int i = 0; i < count; i++)
            aBuffer[ch * aBufferSize + i] = mParent.level;
    mOffset += count;
    return count;
}

bool ToneInstance::hasEnded()
{
    return mParent.frames != 0 && mOffset >= mParent.frames;
}

// ---- Engine helpers -----------------------------------------------------------

bool initEngine(SoLoud::Soloud &aSoloud, bool aRing)
{
    if (aRing)
        aSoloud.setRenderAheadConfig(kDevicePeriod, kRenderAhead);
    const SoLoud::result result =
        aSoloud.init(0, SoLoud::Soloud::NULLDRIVER, kSampleRate, kQuantum, 2);
    EXPECT(result == SoLoud::SO_NO_ERROR, "init failed: %u", result);
    if (aRing)
        EXPECT(aSoloud.isRenderAheadEnabled(), "the render-ahead ring must be on");
    aSoloud.setMaxActiveVoiceCount(64);
    return result == SoLoud::SO_NO_ERROR;
}

// One block of the mixer. With the ring, the device takes a block's worth
// of frames and the render worker mixes one quantum to refill it.
void mixBlock(SoLoud::Soloud &aSoloud, bool aRing)
{
    std::vector<float> out(kRenderAhead * 2);
    if (aRing)
    {
        aSoloud.mRenderRing.read(out.data(), std::min(kQuantum, aSoloud.mRenderRing.availableToRead()));
        aSoloud.renderRingTopUp_internal();
    }
    else
    {
        aSoloud.mix(out.data(), kQuantum);
    }
}

// Mixes blocks on a thread of its own: a number of them on request, or
// without pause. The thread decides to mix a block and marks itself busy in
// one hold of mMutex, so once setFree(false) has returned, waitIdle() either
// sees that block or no block starts: the test may then deinit() the engine.
// A wait that the mixer outlasts, still in a block, ends the run
// (requireIdle()) instead.
class Mixer {
public:
    Mixer(SoLoud::Soloud &aSoloud, bool aRing) : mSoloud(aSoloud), mRing(aRing)
    {
        if (mRing)
            mSoloud.renderRingTopUp_internal();
        mThread = std::thread([this] { run(); });
    }
    ~Mixer()
    {
        mStop.store(true);
        mThread.join();
    }
    void request(int aBlocks)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mPending += aBlocks;
    }
    bool waitIdle(int aLimitMs = 5000)
    {
        return waitFor([this]
                       {
                           std::lock_guard<std::mutex> lock(mMutex);
                           return mPending == 0 && !mBusy;
                       },
                       aLimitMs);
    }
    // waitIdle(), and the run ends if the mixer is still busy after it: the
    // test would go on, and deinit() the engine, under a block.
    void requireIdle(const char *aWhat)
    {
        if (!waitIdle())
        {
            char why[200];
            std::snprintf(why, sizeof(why), "%s (the mixer is still busy after 5 s)", aWhat);
            endRun(why);
        }
    }
    void setFree(bool aFree)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mFree = aFree;
    }
    unsigned int blocks() const { return mBlocks.load(); }
    std::thread::id threadId() const { return mThread.get_id(); }

private:
    void run()
    {
        while (!mStop.load())
        {
            bool mix = false;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mix = mFree || mPending > 0;
                mBusy = mix;
            }
            if (!mix)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                continue;
            }
            mixBlock(mSoloud, mRing);
            mBlocks.fetch_add(1);
            bool free = false;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                if (mPending > 0)
                    mPending--;
                mBusy = false;
                free = mFree;
            }
            if (free)
                std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
    }

    SoLoud::Soloud &mSoloud;
    const bool mRing;
    std::atomic<bool> mStop{false};
    // Whether to mix and whether a block is under way, under mMutex.
    std::mutex mMutex;
    bool mFree = false;
    bool mBusy = false;
    int mPending = 0;
    std::atomic<unsigned int> mBlocks{0};
    std::thread mThread;
};

// ---- The reads ----------------------------------------------------------------

struct Reads
{
    float volume = 0;
    float pan = 0;
    double position = 0;
    bool paused = false;
    bool valid = false;
    bool group = false;
    double fadeOutTimeLeft = 0;
};

bool operator==(const Reads &a, const Reads &b)
{
    return a.volume == b.volume && a.pan == b.pan && a.position == b.position &&
           a.paused == b.paused && a.valid == b.valid && a.group == b.group &&
           a.fadeOutTimeLeft == b.fadeOutTimeLeft;
}

std::string describe(const Reads &r)
{
    char text[256];
    std::snprintf(text, sizeof(text),
                  "volume %.9g pan %.9g position %.12g paused %d valid %d group %d fade left %.12g",
                  r.volume, r.pan, r.position, r.paused, r.valid, r.group, r.fadeOutTimeLeft);
    return text;
}

// The reads through the API.
Reads apiReads(SoLoud::Soloud &aSoloud, SoLoud::handle aHandle)
{
    Reads r;
    r.volume = aSoloud.getVolume(aHandle);
    r.pan = aSoloud.getPan(aHandle);
    r.position = aSoloud.getStreamPosition(aHandle);
    r.paused = aSoloud.getPause(aHandle);
    r.valid = aSoloud.isValidVoiceHandle(aHandle);
    r.group = aSoloud.isVoiceGroup(aHandle);
    r.fadeOutTimeLeft = aSoloud.getFadeOutTimeLeft(aHandle);
    return r;
}

// The same reads as the getters made them under the audio mutex, before the
// reads stopped taking it (the bodies of the locked getters).
Reads lockedReads(SoLoud::Soloud &aSoloud, SoLoud::handle aHandle)
{
    Reads r;
    aSoloud.lockAudioMutex_internal();
    const int ch = aSoloud.getVoiceFromHandle_internal(aHandle);
    if (ch != -1)
    {
        const SoLoud::AudioSourceInstance *voice = aSoloud.mVoice[ch];
        r.volume = voice->mSetVolume;
        r.pan = voice->mPan;
        r.position = voice->mStreamPosition;
        r.paused = (voice->mFlags & SoLoud::AudioSourceInstance::PAUSED) != 0 ||
                   voice->goesToPause();
    }
    const bool groupMask = (aHandle & 0xfffff000) == 0xfffff000;
    r.valid = !groupMask && ch != -1;
    const unsigned int c = aHandle & 0xfff;
    r.group = groupMask && c < aSoloud.mVoiceGroupCount && aSoloud.mVoiceGroup[c] != nullptr;
    SoLoud::handle single[2] = {aHandle, 0};
    SoLoud::handle *list = aSoloud.voiceGroupHandleToArray_internal(aHandle);
    if (list == nullptr)
        list = single;
    for (; *list; list++)
    {
        const int v = aSoloud.getVoiceFromHandle_internal(*list);
        if (v == -1)
            continue;
        const SoLoud::AudioSourceInstance *voice = aSoloud.mVoice[v];
        const double samples = voice->fadeOutSamplesLeft();
        if (aSoloud.mSamplerate > 0 && samples / aSoloud.mSamplerate > r.fadeOutTimeLeft)
            r.fadeOutTimeLeft = samples / aSoloud.mSamplerate;
    }
    aSoloud.unlockAudioMutex_internal();
    return r;
}

double lockedEngineTime(SoLoud::Soloud &aSoloud)
{
    aSoloud.lockAudioMutex_internal();
    const double t = aSoloud.mStreamTime;
    aSoloud.unlockAudioMutex_internal();
    return t;
}

// ---- stalled-mix ----------------------------------------------------------------

// Times one read and checks the bound.
template <typename Read>
auto timed(const char *aWhat, Read aRead) -> decltype(aRead())
{
    const auto start = Clock::now();
    auto value = aRead();
    const double ms = msSince(start);
    EXPECT(ms < kMaxReadMs, "%s took %.1f ms while the mix was stalled", aWhat, ms);
    return value;
}

void testStalledMix(bool aRing)
{
    std::printf("stalled-mix (%s): reads during a block stalled in getAudio()\n",
                aRing ? "render-ahead ring" : "direct mix");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, aRing))
        return;
    Stall stall;
    Tone slowTone(0.25f, 0, &stall);
    Tone tone(0.25f);
    const SoLoud::handle slow = soloud.play(slowTone, 0.5f, -0.25f);
    const SoLoud::handle other = soloud.play(tone, 0.75f, 0.5f);
    const SoLoud::handle group = soloud.createVoiceGroup();
    soloud.addVoiceToGroup(group, other);
    soloud.addVoiceToGroup(group, slow);

    Mixer mixer(soloud, aRing);
    mixer.request(4);
    mixer.requireIdle("the mixer did not mix");
    // A voice that is heard, fading to its pause: paused for the reads, with
    // fade time left.
    soloud.setPauseWithFade(other, true, 5.0);
    soloud.seek(slow, 0.5);

    const SoLoud::handle handles[] = {slow, other, group};
    const char *names[] = {"stalled voice", "voice fading to a pause", "voice group"};
    Reads before[3];
    for (int i = 0; i < 3; i++)
        before[i] = lockedReads(soloud, handles[i]);
    const double engineTimeBefore = lockedEngineTime(soloud);
    EXPECT(before[1].paused && before[1].fadeOutTimeLeft > 0,
           "setup: the other voice must be fading to its pause (%s)", describe(before[1]).c_str());

    stall.armed.store(true);
    mixer.request(1);
    EXPECT(waitFor([&] { return stall.inside.load(); }, 5000), "the mix never reached the stalled source");
    const auto stallStart = Clock::now();

    for (int i = 0; i < 3; i++)
    {
        const SoLoud::handle h = handles[i];
        Reads now;
        now.volume = timed("getVolume", [&] { return soloud.getVolume(h); });
        now.pan = timed("getPan", [&] { return soloud.getPan(h); });
        now.position = timed("getStreamPosition", [&] { return soloud.getStreamPosition(h); });
        now.paused = timed("getPause", [&] { return soloud.getPause(h); });
        now.valid = timed("isValidVoiceHandle", [&] { return soloud.isValidVoiceHandle(h); });
        now.group = timed("isVoiceGroup", [&] { return soloud.isVoiceGroup(h); });
        now.fadeOutTimeLeft = timed("getFadeOutTimeLeft", [&] { return soloud.getFadeOutTimeLeft(h); });
        EXPECT(now == before[i], "%s: read %s while the block mixed, expected the state before it, %s",
               names[i], describe(now).c_str(), describe(before[i]).c_str());
    }
    const double engineTime = timed("getEngineTime", [&] { return soloud.getEngineTime(); });
    EXPECT(engineTime == engineTimeBefore, "getEngineTime read %.9f while the block mixed, expected %.9f",
           engineTime, engineTimeBefore);
    const double elapsed = msSince(stallStart);
    EXPECT(stall.inside.load(), "the reads outlasted the stalled block (%.1f ms): they waited for it", elapsed);
    std::printf("  every read done %.2f ms into the %d ms stall\n", elapsed, kStallMs);

    // Once the block is mixed, the reads give the state it left.
    mixer.requireIdle("the stalled block never ended");
    EXPECT(soloud.getStreamPosition(slow) > before[0].position, "the stalled voice's position did not move on");
    EXPECT(soloud.getEngineTime() > engineTimeBefore, "the engine time did not move on");
    for (int i = 0; i < 3; i++)
    {
        const Reads now = apiReads(soloud, handles[i]);
        const Reads locked = lockedReads(soloud, handles[i]);
        EXPECT(now == locked, "%s after the block: read %s, locked read %s", names[i],
               describe(now).c_str(), describe(locked).c_str());
    }
    soloud.deinit();
}

// ---- locked-answers -------------------------------------------------------------

void testLockedAnswers(bool aRing, unsigned int aSeed, int aSteps)
{
    std::printf("locked-answers (%s): %d steps, seed %u\n",
                aRing ? "render-ahead ring" : "direct mix", aSteps, aSeed);
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, aRing))
        return;
    if (aRing)
        soloud.renderRingTopUp_internal();
    Tone endless(0.25f);
    Tone shortest(0.25f, 300);
    Tone shorter(0.25f, 1500);
    Tone longer(0.25f, 6000);
    Tone *shortTones[] = {&shortest, &shorter, &longer};
    std::mt19937 random(aSeed);
    auto chance = [&](int aPercent) { return static_cast<int>(random() % 100) < aPercent; };
    auto uniform = [&](double aLow, double aHigh) {
        return aLow + (aHigh - aLow) * std::uniform_real_distribution<double>(0, 1)(random);
    };

    std::vector<SoLoud::handle> voices; // live and stale
    std::vector<SoLoud::handle> groups; // live and destroyed
    auto pick = [&](const std::vector<SoLoud::handle> &aFrom) {
        return aFrom.empty() ? SoLoud::handle(0) : aFrom[random() % aFrom.size()];
    };
    auto anyHandle = [&]() { return !groups.empty() && chance(20) ? pick(groups) : pick(voices); };
    unsigned int live = 0;
    int mismatches = 0;
    int validReads = 0;
    int pausedReads = 0;
    int fadingReads = 0;
    std::vector<float> device(kRenderAhead * 2);

    for (int step = 0; step < aSteps; step++)
    {
        const int op = static_cast<int>(random() % 18);
        const char *what = "";
        switch (op)
        {
        case 0:
        case 1:
        {
            what = "play";
            Tone &source = chance(50) ? endless : *shortTones[random() % 3];
            const SoLoud::handle h = soloud.play(source, static_cast<float>(uniform(0.1, 1)),
                                                 static_cast<float>(uniform(-1, 1)), chance(15));
            if (h != 0)
                voices.push_back(h);
            break;
        }
        case 2:
            what = "stop";
            if (live > 24 || chance(50))
                soloud.stop(anyHandle());
            break;
        case 3:
            what = "stopWithFade";
            soloud.stopWithFade(anyHandle(), uniform(0.005, 0.1));
            break;
        case 4:
            what = "setVolume";
            soloud.setVolume(anyHandle(), static_cast<float>(uniform(0, 1)));
            break;
        case 5:
            what = "setPan";
            soloud.setPan(anyHandle(), static_cast<float>(uniform(-1, 1)));
            break;
        case 6:
            what = "setPause";
            soloud.setPause(anyHandle(), chance(50));
            break;
        case 7:
            what = "setPauseWithFade";
            soloud.setPauseWithFade(anyHandle(), chance(50), uniform(0.005, 0.2));
            break;
        case 8:
            what = "fadeOutAndHold";
            soloud.fadeOutAndHold(anyHandle(), uniform(0.005, 0.1));
            break;
        case 9:
            what = "fadeIn";
            soloud.fadeIn(anyHandle(), uniform(0.005, 0.1));
            break;
        case 10:
            what = "seek";
            soloud.seek(anyHandle(), uniform(0, 0.2));
            break;
        case 11:
            what = "fadeVolume/schedule";
            if (chance(40))
                soloud.fadeVolume(anyHandle(), static_cast<float>(uniform(0, 1)), uniform(0.01, 0.1));
            else if (chance(50))
                soloud.schedulePause(anyHandle(), uniform(0.005, 0.05));
            else
                soloud.scheduleStop(anyHandle(), uniform(0.005, 0.05), chance(50) ? uniform(0.005, 0.05) : 0);
            break;
        case 12:
            what = "voice group";
            if (groups.size() < 6 || chance(30))
            {
                const SoLoud::handle g = soloud.createVoiceGroup();
                if (g != 0)
                    groups.push_back(g);
            }
            else if (chance(70))
            {
                soloud.addVoiceToGroup(pick(groups), pick(voices));
            }
            else
            {
                soloud.destroyVoiceGroup(pick(groups));
            }
            break;
        default:
        {
            what = "mix";
            const int blocks = 1 + static_cast<int>(random() % 4);
            for (int b = 0; b < blocks; b++)
            {
                if (aRing && chance(30))
                {
                    // The device's own read, which tops the ring up from its
                    // thread when the worker fell behind.
                    soloud.readRenderRingForDevice_internal(device.data(), kDevicePeriod * 4);
                }
                else
                {
                    mixBlock(soloud, aRing);
                }
            }
            break;
        }
        }

        // Every handle ever seen, plus made-up ones: no slot, slot 0 with
        // another play index, group handles that were never made.
        std::vector<SoLoud::handle> handles = voices;
        handles.insert(handles.end(), groups.begin(), groups.end());
        const SoLoud::handle madeUp[] = {0, 1, 0xfff, 0x1001, 0xfffff000, 0xfffff000 | 77, 0xffffffff};
        handles.insert(handles.end(), std::begin(madeUp), std::end(madeUp));
        if (!voices.empty())
        {
            const SoLoud::handle h = voices.back();
            handles.push_back((h & 0xfff) | (((h >> 12) + 1) << 12));
        }
        // Every read before the first locked one: the release of the mutex
        // after a locked read publishes again, and would hide a step that
        // left something unpublished from the reads after it.
        std::vector<Reads> now(handles.size());
        for (size_t i = 0; i < handles.size(); i++)
            now[i] = apiReads(soloud, handles[i]);
        const double engineTime = soloud.getEngineTime();
        const double lockedTime = lockedEngineTime(soloud);
        if (engineTime != lockedTime && ++mismatches <= 10)
            EXPECT(false, "step %d (%s): getEngineTime read %.9f, locked read %.9f", step, what,
                   engineTime, lockedTime);
        live = 0;
        for (size_t i = 0; i < handles.size(); i++)
        {
            const SoLoud::handle h = handles[i];
            const Reads locked = lockedReads(soloud, h);
            if (!(now[i] == locked))
            {
                if (++mismatches <= 10)
                    EXPECT(false, "step %d (%s), handle 0x%08x: read %s, locked read %s", step, what, h,
                           describe(now[i]).c_str(), describe(locked).c_str());
            }
            if (locked.valid)
            {
                validReads++;
                live++;
            }
            pausedReads += locked.paused;
            fadingReads += locked.fadeOutTimeLeft > 0;
        }

        // Forget the oldest stale handles now and then.
        if (voices.size() > 80)
            voices.erase(voices.begin(), voices.begin() + 20);
    }
    EXPECT(mismatches == 0, "%d reads differed from the locked reads", mismatches);
    // The run must have gone through the states it is about.
    EXPECT(validReads > aSteps && pausedReads > 50 && fadingReads > 20,
           "the run read too few live (%d), paused (%d) or fading (%d) voices",
           validReads, pausedReads, fadingReads);
    std::printf("  %d reads of live voices, %d paused, %d fading out\n", validReads, pausedReads, fadingReads);
    soloud.deinit();
}

// ---- no-wait-top-up -------------------------------------------------------------

// With the render worker running, a device read that finds the ring short
// mixes what it needs itself if the audio mutex is free
// (renderRingTopUpNoWait_internal()), and releases the mutex without
// unlockAudioMutex_internal(), so it publishes the voices itself. The
// render-ahead depth here is shorter than a quantum: the worker mixes one
// quantum and then stays out of the mutex while the ring holds more than
// that depth. Each device read asks for 100 frames more than the ring
// holds, and the device path mixes the next quantum; 412 frames are left.
// Each read empties the ring first, though, and a worker that came round
// its loop just then would mix that quantum, and publish it with its own
// unlock: the reads would pass without the device's publication. So the
// worker is parked at the top of its loop for the reads, and every quantum
// mixed during them is the device's.
void testNoWaitTopUp()
{
    std::printf("no-wait-top-up: reads after the device mixed a quantum itself\n");
    SoLoud::Soloud soloud;
    soloud.setRenderAheadConfig(kDevicePeriod, kDevicePeriod);
    // What a device backend sets: init() starts the render worker.
    soloud.mRenderWorkerWanted = true;
    const SoLoud::result result = soloud.init(0, SoLoud::Soloud::NULLDRIVER, kSampleRate, kQuantum, 2);
    EXPECT(result == SoLoud::SO_NO_ERROR, "init failed: %u", result);
    if (result != SoLoud::SO_NO_ERROR)
        return;
    EXPECT(soloud.isRenderWorkerRunning_internal(), "the render worker did not start");
    EXPECT(waitFor([&] { return soloud.mRenderRing.availableToRead() >= kQuantum; }, 5000),
           "the render worker did not mix its quantum");
    // Woken, the worker comes round its loop to the barrier and parks there.
    soloud_test::armBarrier(soloud_test::DeviceBarrier::renderWorkerPass);
    std::atomic<bool> parked{false};
    std::thread waiter([&parked] {
        soloud_test::waitBarrierReached(soloud_test::DeviceBarrier::renderWorkerPass);
        parked.store(true);
    });
    soloud.wakeRenderWorker_internal();
    if (!waitFor([&] { return parked.load(); }, 5000))
    {
        EXPECT(false, "the render worker did not park");
        // The waiter returns only once a thread reaches the barrier: reach
        // it here (or pass it, if the worker got there since), then release
        // whichever thread parked on it.
        std::thread reaching([] { soloud_test::hitBarrier(soloud_test::DeviceBarrier::renderWorkerPass); });
        waiter.join();
        soloud_test::releaseBarrier(soloud_test::DeviceBarrier::renderWorkerPass);
        reaching.join();
        soloud.deinit();
        return;
    }
    waiter.join();
    Tone tone(0.25f);
    const SoLoud::handle handles[] = {soloud.play(tone, 0.5f, -0.25f), soloud.play(tone, 0.25f, 0.5f),
                                      soloud.play(tone, 0.75f)};
    const char *names[] = {"playing voice", "voice fading its volume", "voice fading to a pause"};
    std::vector<float> device(kRenderAhead * 2);
    auto deviceRead = [&] {
        const unsigned int frames = soloud.mRenderRing.availableToRead() + 100;
        return soloud.readRenderRingForDevice_internal(device.data(), frames) == frames;
    };
    EXPECT(deviceRead(), "the first device read came back short");
    // Heard now, so the pause fades instead of pausing at once. Neither fade
    // ends in the reads below: a voice paused or ended in the device's
    // quantum would wake the worker to deliver its callbacks, which takes
    // the mutex and publishes, and the reads would not depend on the
    // device's own publication.
    soloud.fadeVolume(handles[1], 1.0f, 5.0);
    soloud.setPauseWithFade(handles[2], true, 5.0);

    int mismatches = 0;
    double lastPosition = soloud.getStreamPosition(handles[0]);
    double lastTime = soloud.getEngineTime();
    for (int i = 0; i < 20; i++)
    {
        const unsigned long long written = soloud.mRenderRing.getWritePosition();
        EXPECT(deviceRead(), "device read %d came back short", i);
        // Every read before the first locked one, whose release publishes.
        Reads now[3];
        for (int k = 0; k < 3; k++)
            now[k] = apiReads(soloud, handles[k]);
        const double engineTime = soloud.getEngineTime();
        const unsigned long long mixed = soloud.mRenderRing.getWritePosition() - written;
        EXPECT(mixed == kQuantum, "device read %d: %llu frames were mixed, not the device's one quantum", i,
               mixed);
        EXPECT(now[0].position > lastPosition && engineTime > lastTime,
               "device read %d: the position (%.6f, then %.6f) or the engine time (%.6f, then %.6f) did not move on",
               i, lastPosition, now[0].position, lastTime, engineTime);
        lastPosition = now[0].position;
        lastTime = engineTime;
        const double lockedTime = lockedEngineTime(soloud);
        if (engineTime != lockedTime && ++mismatches <= 6)
            EXPECT(false, "device read %d: getEngineTime read %.9f, locked read %.9f", i, engineTime, lockedTime);
        for (int k = 0; k < 3; k++)
        {
            const Reads locked = lockedReads(soloud, handles[k]);
            if (!(now[k] == locked) && ++mismatches <= 6)
                EXPECT(false, "device read %d, %s: read %s, locked read %s", i, names[k],
                       describe(now[k]).c_str(), describe(locked).c_str());
        }
    }
    EXPECT(mismatches == 0, "%d reads after the device's own quantum differed from the locked reads", mismatches);
    const Reads pausing = lockedReads(soloud, handles[2]);
    EXPECT(pausing.paused && pausing.fadeOutTimeLeft > 4.0,
           "setup: the third voice must still be fading to its pause (%s)", describe(pausing).c_str());
    // deinit() joins the worker.
    soloud_test::releaseBarrier(soloud_test::DeviceBarrier::renderWorkerPass);
    soloud.deinit();
}

// ---- read-after-set -------------------------------------------------------------

void testReadAfterSet()
{
    std::printf("read-after-set: reads right after sets, with the mixer running\n");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    Tone tone(0.25f);
    const SoLoud::handle h = soloud.play(tone);
    const SoLoud::handle group = soloud.createVoiceGroup();
    soloud.addVoiceToGroup(group, h);
    Mixer mixer(soloud, false);
    mixer.setFree(true);
    EXPECT(waitFor([&] { return mixer.blocks() >= 4; }, 5000), "the mixer did not mix");

    std::mt19937 random(7);
    double lastEngineTime = soloud.getEngineTime();
    for (int i = 0; i < 300; i++)
    {
        const float volume = static_cast<float>(random() % 1000) / 1000.0f;
        soloud.setVolume(i % 3 == 0 ? group : h, volume);
        EXPECT(soloud.getVolume(h) == volume, "getVolume after setVolume(%f): %f", volume, soloud.getVolume(h));
        EXPECT(soloud.getVolume(group) == volume, "getVolume(group) after setVolume(%f): %f", volume,
               soloud.getVolume(group));
        const float pan = static_cast<float>(random() % 1000) / 500.0f - 1.0f;
        soloud.setPan(h, pan);
        EXPECT(soloud.getPan(h) == pan, "getPan after setPan(%f): %f", pan, soloud.getPan(h));
        const bool pause = i % 2 == 0;
        soloud.setPause(h, pause);
        EXPECT(soloud.getPause(h) == pause, "getPause after setPause(%d)", pause);
        const double target = static_cast<double>(random() % 1000) / 100.0;
        soloud.seek(h, target);
        const double position = soloud.getStreamPosition(h);
        // The mixer may have mixed a block since the seek.
        EXPECT(position >= target && position < target + 0.1, "getStreamPosition after seek(%f): %f",
               target, position);
        const double engineTime = soloud.getEngineTime();
        EXPECT(engineTime >= lastEngineTime, "the engine time went back: %f after %f", engineTime,
               lastEngineTime);
        lastEngineTime = engineTime;
    }
    // Heard again before the fades: a voice that is not heard pauses at once.
    soloud.setVolume(h, 1.0f);
    soloud.setPause(h, false);
    unsigned int blocks = mixer.blocks();
    EXPECT(waitFor([&] { return mixer.blocks() >= blocks + 8; }, 5000), "the mixer stopped");
    soloud.setPauseWithFade(h, true, 5.0);
    EXPECT(soloud.getPause(h), "getPause after setPauseWithFade(true)");
    EXPECT(soloud.getFadeOutTimeLeft(h) > 4.0, "getFadeOutTimeLeft after setPauseWithFade(true, 5 s): %f",
           soloud.getFadeOutTimeLeft(h));
    soloud.setPauseWithFade(h, false, 0.01);
    EXPECT(!soloud.getPause(h), "getPause after setPauseWithFade(false)");
    EXPECT(soloud.getFadeOutTimeLeft(h) == 0, "getFadeOutTimeLeft after the resume: %f",
           soloud.getFadeOutTimeLeft(h));
    blocks = mixer.blocks();
    EXPECT(waitFor([&] { return mixer.blocks() >= blocks + 8; }, 5000), "the mixer stopped");
    soloud.fadeOutAndHold(h, 5.0);
    EXPECT(soloud.getFadeOutTimeLeft(group) > 4.0, "getFadeOutTimeLeft(group) after fadeOutAndHold: %f",
           soloud.getFadeOutTimeLeft(group));

    soloud.stop(h);
    EXPECT(!soloud.isValidVoiceHandle(h), "isValidVoiceHandle after stop");
    const SoLoud::handle next = soloud.play(tone);
    EXPECT(soloud.isValidVoiceHandle(next), "isValidVoiceHandle after play");
    soloud.destroyVoiceGroup(group);
    EXPECT(!soloud.isVoiceGroup(group), "isVoiceGroup after destroyVoiceGroup");
    const SoLoud::handle another = soloud.createVoiceGroup();
    EXPECT(soloud.isVoiceGroup(another), "isVoiceGroup after createVoiceGroup");
    mixer.setFree(false);
    mixer.requireIdle("the mixer never stopped");
    soloud.deinit();
}

// ---- global-volume --------------------------------------------------------------

void testGlobalVolume()
{
    std::printf("global-volume: global volume fades and reads, with the mixer fading\n");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    Tone tone(0.25f);
    soloud.play(tone);
    Mixer mixer(soloud, false);
    mixer.setFree(true);
    EXPECT(waitFor([&] { return mixer.blocks() >= 4; }, 5000), "the mixer did not mix");

    std::mt19937 random(11);
    for (int i = 0; i < 400; i++)
    {
        // A fade the mixer runs while the next ones start from where it is.
        const float to = static_cast<float>(random() % 1000) / 1000.0f;
        soloud.fadeGlobalVolume(to, 0.02 + static_cast<double>(random() % 50) / 1000.0);
        const float read = soloud.getGlobalVolume();
        EXPECT(std::isfinite(read) && read >= 0.0f && read <= 1.0f, "getGlobalVolume during a fade: %f", read);
        if (i % 50 == 49)
        {
            const float set = static_cast<float>(random() % 1000) / 1000.0f;
            soloud.setGlobalVolume(set);
            EXPECT(soloud.getGlobalVolume() == set, "getGlobalVolume after setGlobalVolume(%f): %f", set,
                   soloud.getGlobalVolume());
        }
    }
    soloud.fadeGlobalVolume(0.5f, 0.02);
    const unsigned int blocks = mixer.blocks();
    // 0.02 s is a few blocks; give it many more.
    EXPECT(waitFor([&] { return mixer.blocks() >= blocks + 40; }, 5000), "the mixer stopped");
    EXPECT(soloud.getGlobalVolume() == 0.5f, "getGlobalVolume after the fade to 0.5 ended: %f",
           soloud.getGlobalVolume());
    soloud.fadeGlobalVolume(0.25f, 0);
    EXPECT(soloud.getGlobalVolume() == 0.25f, "getGlobalVolume after a fade of 0 s to 0.25: %f",
           soloud.getGlobalVolume());
    mixer.setFree(false);
    mixer.requireIdle("the mixer never stopped");
    soloud.deinit();
}

// The volume an engine starts with, read before any other call: init
// publishes it itself. (initEngine() calls setMaxActiveVoiceCount(), which
// publishes it again, and would hide a missing store.) A second init starts
// from 1 too, not from the volume the first engine had.
void testGlobalVolumeAfterInit()
{
    std::printf("global-volume: the volume read right after init\n");
    SoLoud::Soloud soloud;
    for (int round = 1; round <= 2; round++)
    {
        const SoLoud::result result =
            soloud.init(0, SoLoud::Soloud::NULLDRIVER, kSampleRate, kQuantum, 2);
        EXPECT(result == SoLoud::SO_NO_ERROR, "init %d failed: %u", round, result);
        if (result != SoLoud::SO_NO_ERROR)
            return;
        const float read = soloud.getGlobalVolume();
        EXPECT(read == 1.0f, "getGlobalVolume right after init %d: %f", round, read);
        soloud.setGlobalVolume(0.25f);
        soloud.deinit();
    }
}

// The AudioWorklet's getter (useWebGlobalVolumeGetter on this thread): the
// worklet's callback outputs a block of silence when it finds the audio
// mutex held, so a read made while another thread holds it returns at once,
// with the volume last set, instead of holding the mutex itself.
void testWebGlobalVolumeWhileHeld()
{
    std::printf("global-volume: the worklet's read while the audio mutex is held\n");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    soloud.setGlobalVolume(0.75f);
    std::atomic<bool> holding{false};
    std::atomic<bool> read{false};
    std::thread holder([&] {
        soloud.lockAudioMutex_internal();
        holding = true;
        waitFor([&] { return read.load(); }, kStallMs);
        soloud.unlockAudioMutex_internal();
    });
    EXPECT(waitFor([&] { return holding.load(); }, 5000), "setup: the mutex was not taken");
    const auto start = Clock::now();
    const float held = soloud.getGlobalVolume();
    const double ms = msSince(start);
    read = true;
    holder.join();
    EXPECT(held == 0.75f && ms < kMaxReadMs,
           "the worklet's getGlobalVolume() read %g in %.1f ms while the audio mutex was held", held, ms);
    soloud.deinit();
}

// A fade that replaces a running one while a block is under way. The block
// moves the volume on (mix_internal()) before it mixes the voices, and a
// source then stalls in getAudio(): the volume published before the block
// is stale. The replacement waits for the block and must start from the
// volume the block reached.
void testGlobalVolumeReplacedMidBlock()
{
    std::printf("global-volume: a fade replaced while a block is under way\n");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    Stall stall;
    Tone slowTone(0.25f, 0, &stall);
    soloud.play(slowTone);
    Mixer mixer(soloud, false);
    // Slow enough that a block moves the volume by about 0.001.
    soloud.fadeGlobalVolume(0.0f, 10.0);
    mixer.request(4);
    mixer.requireIdle("the mixer did not mix");
    const float published = soloud.getGlobalVolume();

    stall.armed.store(true);
    mixer.request(1);
    EXPECT(waitFor([&] { return stall.inside.load(); }, 5000), "the mix never reached the stalled source");
    // The wait below starts once the thread is at the call: a thread that
    // started late would otherwise make the call after it, and pass the
    // check with a fade that read the volume before it took the mutex.
    std::atomic<bool> calling{false};
    std::atomic<bool> replaced{false};
    std::thread replacing([&]
                          {
                              calling.store(true);
                              soloud.fadeGlobalVolume(1.0f, 10.0);
                              replaced.store(true);
                          });
    EXPECT(waitFor([&] { return calling.load(); }, 5000), "setup: the replacing thread never started");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT(stall.inside.load() && !replaced.load(),
           "setup: the replacing fade must be made while the block is under way, and wait for it");
    mixer.requireIdle("the stalled block never ended");
    replacing.join();

    soloud.lockAudioMutex_internal();
    const float reached = soloud.mGlobalVolume;
    const SoLoud::Fader fader = soloud.mGlobalVolumeFader;
    soloud.unlockAudioMutex_internal();
    EXPECT(reached < published, "setup: the block must move the volume on (%.9g, %.9g before it)", reached,
           published);
    EXPECT(fader.mActive == 1 && fader.mTo == 1.0f, "the replacing fade is not running (active %d, to %.9g)",
           fader.mActive, fader.mTo);
    EXPECT(fader.mFrom == reached,
           "the replacing fade starts from %.9g, not from %.9g, the volume the block reached (%.9g was "
           "published before it)",
           fader.mFrom, reached, published);
    soloud.deinit();
}

// BusInstance reads its source's engine pointer on the mixer. Replaying
// the bus must not race that read, even when the pointer stays the same.
void testBusReplay()
{
    SoLoud::Soloud soloud;
    SoLoud::Bus bus;
    if (!initEngine(soloud, false))
        return;
    Stall stall;
    Tone tone(0.2f, 0, &stall);
    const auto voice = soloud.play(bus);
    EXPECT(voice && bus.play(tone), "could not play through the bus");
    stall.armed.store(true);
    std::thread mixer([&] { mixBlock(soloud, false); });
    // Observe the mix without synchronizing the bus read with the
    // upcoming write. Only the engine's own locking should order them.
    EXPECT(waitFor([&] { return stall.inside.load(std::memory_order_relaxed); }, 5000),
           "the mixer never entered the bus");
    const auto next = soloud.play(bus);
    mixer.join();
    EXPECT(next && !soloud.isValidVoiceHandle(voice), "bus replay failed");
    soloud.deinit();
}

void testPausedBirth()
{
    SoLoud::Soloud soloud;
    Tone source;
    if (!initEngine(soloud, true))
        return;
    // initEngine changes the voice limit, invalidating any prefill checkpoints.
    soloud.renderRingTopUp_internal();
    mixBlock(soloud, true);
    EXPECT(soloud.getEngineTime() > soloud.getPlayheadTime(), "ring must have a window to replay");
    const auto paused = soloud.play(source, 1, 0, true);
    Tone silent(0);
    const auto other = soloud.play(silent);
    EXPECT(soloud.getStreamTime(other) > 0, "second voice must trigger a re-mix");
    EXPECT(soloud.getPause(paused), "paused voice was unpaused");
    EXPECT(soloud.getStreamPosition(paused) == 0, "paused position moved to %.9f",
           soloud.getStreamPosition(paused));
    EXPECT(soloud.getStreamTime(paused) == 0, "paused clock moved to %.9f",
           soloud.getStreamTime(paused));
    soloud.setPause(paused, false);
    std::vector<float> output(kRenderAhead * 2);
    soloud.mRenderRing.read(output.data(), kRenderAhead);
    soloud.renderRingTopUp_internal();
    soloud.mRenderRing.read(output.data(), kQuantum);
    EXPECT(output[(kQuantum - 1) * 2] > 0.01f, "resume inherited the re-mix delay");
    EXPECT(std::fabs(soloud.getStreamPosition(paused) - double(kRenderAhead) / kSampleRate) < 1e-9,
           "position after resuming: %.9f", soloud.getStreamPosition(paused));
    soloud.deinit();
}

void testUnmixedBirth(bool onBus)
{
    SoLoud::Soloud soloud;
    Tone source, silent(0);
    SoLoud::Bus bus;
    if (!initEngine(soloud, true))
        return;
    if (!onBus)
        soloud.setMaxActiveVoiceCount(1);
    const auto parent = onBus ? soloud.play(bus, 1, 0, true) : 0;
    soloud.renderRingTopUp_internal();
    mixBlock(soloud, true);
    // A scheduled voice born at the write head has not ticked yet. Replay
    // that window while the voice cannot mix or consume its start delay.
    const unsigned int delay = onBus ? 32 : 0;
    const auto start = soloud.getEngineTime() + double(delay) / kSampleRate;
    const auto child = onBus ? bus.playScheduled(start, source, 0.25f)
                             : soloud.playScheduled(start, source, 0.25f);
    const auto other = soloud.play(silent);
    EXPECT(child && soloud.getStreamTime(other) > 0, "expected a re-mix");
    EXPECT(std::fabs(soloud.getStreamPosition(child)) < 1e-9,
           "%s position %.9f", onBus ? "paused bus" : "virtual", soloud.getStreamPosition(child));
    std::vector<float> output(kRenderAhead * 2);
    soloud.mRenderRing.read(output.data(), kRenderAhead);
    if (onBus)
        soloud.setPause(parent, false);
    else
        soloud.stop(other);
    soloud.renderRingTopUp_internal();
    soloud.mRenderRing.read(output.data(), kQuantum);
    if (delay)
        EXPECT(output[(delay - 1) * 2] == 0, "lost the requested start delay");
    EXPECT(output[(kQuantum - 1) * 2] > 0.001f, "%s voice inherited delay",
           onBus ? "paused bus" : "virtual");
    soloud.deinit();
}

// A voice under a paused bus or beyond the active voice count, scheduled two
// quanta past the write head, is in the checkpoint a re-mix inside the second
// quantum starts from. Its birth is not replayed over it: the voice has not
// played, and keeps the whole of its start delay for when it can.
void testHeldBirth(bool onBus)
{
    SoLoud::Soloud soloud;
    Tone source, silent(0);
    SoLoud::Bus bus;
    if (!initEngine(soloud, true))
        return;
    if (!onBus)
        soloud.setMaxActiveVoiceCount(1);
    const auto parent = onBus ? soloud.play(bus, 1, 0, true) : soloud.play(silent);
    soloud.renderRingTopUp_internal();
    mixBlock(soloud, true);
    const double quantum = double(kQuantum) / kSampleRate;
    const double head = soloud.getEngineTime();
    const auto child = onBus ? bus.playScheduled(head + 2 * quantum, source, 0.25f)
                             : soloud.playScheduled(head + 2 * quantum, source, 0.25f);
    mixBlock(soloud, true);
    mixBlock(soloud, true);
    const auto other = soloud.playScheduled(head + quantum + 16.0 / kSampleRate, silent);
    EXPECT(child && soloud.getStreamTime(other) > 0, "expected a re-mix");
    EXPECT(std::fabs(soloud.getStreamPosition(child)) < 1e-9, "%s voice moved to %.9f",
           onBus ? "a paused bus's" : "a virtual", soloud.getStreamPosition(child));
    std::vector<float> output(kRenderAhead * 2);
    soloud.mRenderRing.read(output.data(), kRenderAhead);
    if (onBus)
        soloud.setPause(parent, false);
    else
    {
        soloud.stop(parent);
        soloud.stop(other);
    }
    soloud.renderRingTopUp_internal();
    soloud.mRenderRing.read(output.data(), kRenderAhead);
    EXPECT(output[(2 * kQuantum - 1) * 2] == 0 && output[(2 * kQuantum + 16) * 2] > 0.001f,
           "%s voice started %s its two quanta of delay", onBus ? "a paused bus's" : "a virtual",
           output[(2 * kQuantum - 1) * 2] != 0 ? "before" : "after");
    soloud.deinit();
}

// A concurrent play checks the limit when deciding whether to make room.
void testVoiceLimitReads()
{
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    soloud.setMaxActiveVoiceCount(1);
    std::atomic<bool> done{false};
    std::atomic<unsigned> reads{0};
    unsigned wrong = 0;
    std::thread reader([&] {
        while (!done.load())
        {
            const auto limit = soloud.getMaxActiveVoiceCount();
            if (limit != 1 && limit != 2)
                ++wrong;
            ++reads;
        }
    });
    EXPECT(waitFor([&] { return reads.load() > 0; }, 5000), "limit reader did not start");
    for (int i = 0; i < 200; ++i)
        soloud.setMaxActiveVoiceCount(i % 2 ? 1 : 2);
    done = true;
    reader.join();
    EXPECT(!wrong && soloud.getMaxActiveVoiceCount() == 1, "inconsistent voice limit");

    // A mix block holds the audio mutex: a read made meanwhile returns at
    // once.
    std::atomic<bool> holding{false};
    std::atomic<bool> read{false};
    std::thread holder([&] {
        soloud.lockAudioMutex_internal();
        holding = true;
        waitFor([&] { return read.load(); }, kStallMs);
        soloud.unlockAudioMutex_internal();
    });
    EXPECT(waitFor([&] { return holding.load(); }, 5000), "setup: the mutex was not taken");
    const auto start = Clock::now();
    const unsigned int held = soloud.getMaxActiveVoiceCount();
    const double ms = msSince(start);
    read = true;
    holder.join();
    EXPECT(held == 1 && ms < kMaxReadMs,
           "getMaxActiveVoiceCount() read %u in %.1f ms while the audio mutex was held", held, ms);
    soloud.deinit();
}

// ---- group-destroy --------------------------------------------------------------

// An add, or an emptiness check, finds its group and uses it in one hold
// of the audio mutex: a destroy made after it has found the group waits for
// it to be done. (Found under one hold and used under another, the group
// could be freed in between.)
void testGroupDestruction()
{
    SoLoud::Soloud soloud;
    Tone source;
    if (!initEngine(soloud, false))
        return;
    const auto first = soloud.play(source);
    const auto second = soloud.play(source);
    const auto barrier = soloud_test::DeviceBarrier::voiceGroupFound;
    for (bool add : {true, false})
    {
        const auto group = soloud.createVoiceGroup();
        EXPECT(soloud.addVoiceToGroup(group, first) == SoLoud::SO_NO_ERROR,
               "could not seed the group");
        soloud_test::armBarrier(barrier);
        bool ok = false;
        std::thread caller([&] {
            ok = add ? soloud.addVoiceToGroup(group, second) == SoLoud::SO_NO_ERROR
                     : !soloud.isVoiceGroupEmpty(group);
        });
        soloud_test::waitBarrierReached(barrier);
        std::atomic<bool> destroyed{false};
        SoLoud::result destroyResult = SoLoud::UNKNOWN_ERROR;
        std::thread destroyer([&] {
            destroyResult = soloud.destroyVoiceGroup(group);
            destroyed = true;
        });
        // One that doesn't wait is done well within this.
        EXPECT(!waitFor([&] { return destroyed.load(); }, 300),
               "the group was destroyed between its lookup and its use (add=%d)", add);
        soloud_test::releaseBarrier(barrier);
        caller.join();
        destroyer.join();
        EXPECT(ok, "the operation on the group it found failed (add=%d)", add);
        EXPECT(destroyResult == SoLoud::SO_NO_ERROR && !soloud.isVoiceGroup(group),
               "the destroy that waited did not destroy the group (add=%d)", add);
    }
    const auto group = soloud.createVoiceGroup();
    soloud.addVoiceToGroup(group, first);
    soloud.addVoiceToGroup(group, second);
    soloud.stop(first);
    EXPECT(!soloud.isVoiceGroupEmpty(group), "trim lost a live member");
    soloud.stop(second);
    EXPECT(soloud.isVoiceGroupEmpty(group), "trim kept a dead member");
    soloud.deinit();
}

// ---- stale-handle ---------------------------------------------------------------

void testStaleHandle()
{
    std::printf("stale-handle: a handle whose slot holds another voice\n");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    Tone tone(0.25f);
    const SoLoud::handle first = soloud.play(tone, 0.3f, -0.5f);
    for (int i = 0; i < 4; i++)
        mixBlock(soloud, false);
    soloud.setPauseWithFade(first, true, 1.0);
    EXPECT(soloud.getFadeOutTimeLeft(first) > 0.5, "setup: the first voice must fade to its pause");
    mixBlock(soloud, false);
    soloud.stop(first);
    const SoLoud::handle second = soloud.play(tone, 0.7f, 0.5f, true);
    EXPECT((first & 0xfff) == (second & 0xfff) && first != second,
           "setup: the second voice must take the first one's slot (0x%08x, 0x%08x)", first, second);
    EXPECT(!soloud.isValidVoiceHandle(first), "the first handle is still valid");
    EXPECT(soloud.getVolume(first) == 0, "getVolume of the first handle: %f", soloud.getVolume(first));
    EXPECT(soloud.getPan(first) == 0, "getPan of the first handle: %f", soloud.getPan(first));
    EXPECT(!soloud.getPause(first), "getPause of the first handle reads the second voice, paused");
    EXPECT(soloud.getStreamPosition(first) == 0, "getStreamPosition of the first handle: %f",
           soloud.getStreamPosition(first));
    EXPECT(soloud.getFadeOutTimeLeft(first) == 0, "getFadeOutTimeLeft of the first handle: %f",
           soloud.getFadeOutTimeLeft(first));
    EXPECT(soloud.isValidVoiceHandle(second) && soloud.getVolume(second) == 0.7f &&
               soloud.getPan(second) == 0.5f && soloud.getPause(second),
           "the second voice reads wrong");
    soloud.deinit();
    EXPECT(!soloud.isValidVoiceHandle(second), "a handle is still valid after deinit()");
}

// ---- bit-exact ------------------------------------------------------------------

void testBitExact()
{
    std::printf("bit-exact: values that differ from the published ones only in their bits\n");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    Tone tone(0.25f);
    const SoLoud::handle h = soloud.play(tone, 0.0f, 0.0f, true);
    EXPECT(soloud.getVolume(h) == 0 && !std::signbit(soloud.getVolume(h)) &&
               soloud.getPan(h) == 0 && !std::signbit(soloud.getPan(h)),
           "setup: the voice must start with a volume and a pan of +0");
    // -0 equals +0 as a number.
    soloud.setVolume(h, -0.0f);
    soloud.setPan(h, -0.0f);
    EXPECT(std::signbit(soloud.getVolume(h)), "getVolume after setVolume(-0.0) read %g", soloud.getVolume(h));
    EXPECT(std::signbit(soloud.getPan(h)), "getPan after setPan(-0.0) read %g", soloud.getPan(h));
    const Reads now = apiReads(soloud, h);
    const Reads locked = lockedReads(soloud, h);
    EXPECT(std::signbit(now.volume) == std::signbit(locked.volume) &&
               std::signbit(now.pan) == std::signbit(locked.pan),
           "read %s, locked read %s", describe(now).c_str(), describe(locked).c_str());

    // A NaN equals nothing: published again on every release of the mutex,
    // it would make every reader of the slot retry for nothing.
    soloud.setVolume(h, std::nanf(""));
    EXPECT(std::isnan(soloud.getVolume(h)), "getVolume after setVolume(NaN) read %g", soloud.getVolume(h));
    const unsigned int slot = (h & 0xfff) - 1;
    const unsigned int seq = soloud.mPublishedVoice[slot].mSeq.load();
    for (int i = 0; i < 3; i++)
    {
        soloud.lockAudioMutex_internal();
        soloud.unlockAudioMutex_internal();
    }
    EXPECT(soloud.mPublishedVoice[slot].mSeq.load() == seq,
           "3 releases of the mutex that changed nothing wrote the voice's slot %u times",
           (soloud.mPublishedVoice[slot].mSeq.load() - seq) / 2);
    soloud.deinit();
}

// ---- mid-block-pause ------------------------------------------------------------

// Pauses its own voice inside its n-th getAudio(), as
// PullBufferStreamInstance::pauseForBuffering() does when the data runs out,
// tells the test so, and stalls the rest of the block.
class SelfPausing;

class SelfPausingInstance final : public SoLoud::AudioSourceInstance {
public:
    explicit SelfPausingInstance(SelfPausing &aParent) : mParent(aParent) {}
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize) override;
    bool hasEnded() override { return false; }

private:
    SelfPausing &mParent;
};

class SelfPausing final : public SoLoud::AudioSource {
public:
    explicit SelfPausing(SoLoud::Soloud &aSoloud) : soloud(aSoloud)
    {
        mBaseSamplerate = static_cast<float>(kSampleRate);
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance *createInstance() override { return new SelfPausingInstance(*this); }

    SoLoud::Soloud &soloud;
    std::atomic<int> pauseAt{-1};
    std::atomic<int> reads{0};
    std::atomic<bool> told{false};
    std::atomic<bool> stalling{false};
};

unsigned int SelfPausingInstance::getAudio(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize)
{
    for (unsigned int ch = 0; ch < mChannels; ch++)
        std::memset(aBuffer + ch * aBufferSize, 0, sizeof(float) * aSamples);
    if (mParent.reads.fetch_add(1) != mParent.pauseAt.load())
        return aSamples;
    mFlags |= SoLoud::AudioSourceInstance::PAUSED;
    mParent.soloud.mActiveVoiceDirty = true;
#if defined(SOLOUD_PUBLISHED_VOICE_STATE)
    mParent.soloud.publishVoiceStateOf_internal(this);
#endif
    mParent.stalling.store(true);
    mParent.told.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(kStallMs));
    mParent.stalling.store(false);
    return 0;
}

void testMidBlockPause()
{
    std::printf("mid-block-pause: a voice that pauses itself inside getAudio()\n");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, false))
        return;
    SelfPausing source(soloud);
    const SoLoud::handle h = soloud.play(source);
    Mixer mixer(soloud, false);
    mixer.request(2);
    mixer.requireIdle("the mixer did not mix");
    EXPECT(!soloud.getPause(h), "setup: the voice must play");

    source.pauseAt.store(source.reads.load());
    mixer.request(1);
    EXPECT(waitFor([&] { return source.told.load(); }, 5000), "the voice never paused itself");
    const auto start = Clock::now();
    const bool paused = soloud.getPause(h);
    const double ms = msSince(start);
    EXPECT(paused, "getPause read the voice playing after it said it paused");
    EXPECT(ms < kMaxReadMs, "getPause took %.1f ms: it waited for the block", ms);
    EXPECT(source.stalling.load(), "the read outlasted the block: it waited for it");
    mixer.requireIdle("the block never ended");
    EXPECT(soloud.getPause(h), "the voice is not paused after the block");
    soloud.deinit();
}

// The plugin's streams do the same when their data runs out in the mix: a
// BufferStream in its getAudio(), a PullBufferStream in pauseForBuffering().
// Their word is their buffering callback, made from getAudio() right after
// the pause; here it stalls the rest of the block. Made on the mixer's
// thread only: a delivery's buffering check calls it too.
struct StreamWord
{
    std::atomic<std::thread::id> mixer;
    std::atomic<bool> told{false};
    std::atomic<bool> stalling{false};
    std::atomic<unsigned int> handle{0};
};
StreamWord gStreamWord;

void onStreamBuffering(bool aIsBuffering, unsigned int aHandle, double)
{
    if (!aIsBuffering || std::this_thread::get_id() != gStreamWord.mixer.load() || gStreamWord.told.load())
        return;
    gStreamWord.handle.store(aHandle);
    gStreamWord.stalling.store(true);
    gStreamWord.told.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(kStallMs));
    gStreamWord.stalling.store(false);
}

void onVoiceEnded(unsigned int, double) {}
void onFileLoaded(enum PlayerErrors *, char *, unsigned int *, uint64_t *) {}
void onStateChanged(enum PlayerStateEvents *aState) { std::free(aState); }
void onMoreData(uint64_t) {}

// A stream of 0.2 s of mono float PCM, its data not ended, played on the
// plugin's engine (its device stopped) and mixed by hand until it runs dry.
void testMidBlockPauseOfStream(bool aPull)
{
    const char *name = aPull ? "PullBufferStream" : "BufferStream";
    std::printf("mid-block-pause (%s): a stream that runs dry pauses its voice inside getAudio()\n", name);
    const std::vector<float> pcm(kSampleRate / 5, 0.25f);
    const unsigned char *bytes = reinterpret_cast<const unsigned char *>(pcm.data());
    const unsigned int size = static_cast<unsigned int>(pcm.size() * sizeof(float));
    unsigned int hash = 0;
    PlayerErrors err;
    if (aPull)
    {
        // A minute long, with 0.2 s of it delivered.
        err = setPullBufferStream(&hash, 1u << 20, 0.5, kSampleRate, 1, PCM_F32LE,
                                  uint64_t(kSampleRate) * sizeof(float) * 60, onStreamBuffering, nullptr,
                                  onMoreData, nullptr);
        if (err == PlayerErrors::noError)
            err = addPullBufferDataStream(hash, bytes, size, 0);
    }
    else
    {
        // Preserved (0), waiting for 0.1 s of data when it runs dry.
        err = setBufferStream(&hash, 64u << 20, 0, 0.1, kSampleRate, 1, PCM_F32LE, onStreamBuffering, nullptr);
        if (err == PlayerErrors::noError)
            err = addAudioDataStream(hash, bytes, size);
    }
    EXPECT(err == PlayerErrors::noError, "setup: the %s and its data: error %d", name, static_cast<int>(err));
    unsigned int h = 0;
    if (err == PlayerErrors::noError)
        err = ::play(hash, 0, 1.0f, 0.0f, false, false, 0.0, 0.0, -1, -1, 1.0f, &h);
    EXPECT(err == PlayerErrors::noError && h != 0, "setup: the %s plays: error %d", name, static_cast<int>(err));
    if (h == 0)
    {
        disposeSound(hash);
        return;
    }
    // The play asked the device to start: stopped again while the test
    // mixes. A start that ran first mixes nothing (see
    // testMidBlockPauseOfStreams()).
    EXPECT(stopAudioDevice(1) == PlayerErrors::noError && getAudioDeviceState() == audioDeviceStopped,
           "setup: the device must stop for the test to mix alone");
    SoLoud::Soloud &soloud = player->soloud;
    EXPECT(!soloud.getPause(h), "setup: the %s's voice must play", name);
    {
        Mixer mixer(soloud, false);
        gStreamWord.told.store(false);
        gStreamWord.mixer.store(mixer.threadId());
        // 0.46 s: it runs dry in the 18th.
        mixer.request(40);
        EXPECT(waitFor([] { return gStreamWord.told.load(); }, 5000), "%s: the voice never ran dry", name);
        const auto start = Clock::now();
        const bool paused = soloud.getPause(h);
        const double ms = msSince(start);
        EXPECT(gStreamWord.handle.load() == h, "%s: the buffering callback named 0x%08x, the voice is 0x%08x",
               name, gStreamWord.handle.load(), h);
        EXPECT(paused, "%s: getPause read the voice playing after its buffering callback said it paused", name);
        EXPECT(ms < kMaxReadMs, "%s: getPause took %.1f ms: it waited for the block", name, ms);
        EXPECT(gStreamWord.stalling.load(), "%s: the read outlasted the block: it waited for it", name);
        mixer.requireIdle("the block never ended");
        gStreamWord.mixer.store(std::thread::id());
        EXPECT(soloud.getPause(h), "%s: the voice is not paused after the block", name);
    }
    ::stop(h);
    disposeSound(hash);
}

void testMidBlockPauseOfStreams()
{
    constexpr int64_t kEngineId = 4031;
    prepareEngineInit(kEngineId);
    // The last argument, the render-ahead depth: 0 keeps the direct mix
    // that mix() drives.
    if (::initEngine(-1, kSampleRate, 2048, 2, 1, 0, 0) != PlayerErrors::noError)
    {
        EXPECT(false, "the plugin's engine did not start");
        return;
    }
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, kEngineId);
    // A play() posts a device start, which the scheduler thread runs later. A
    // start that ran before the test stopped the device again would let it mix
    // the stream first, a period (2048 frames) at a time: on a slow run it
    // could run the stream dry on the device's thread, not on the test's
    // mixer. The device's callback mixes nothing while the engine is not
    // marked ready (see Soloud::mEngineReady), which mix() does not look at:
    // the test is the only mixer.
    player->soloud.mEngineReady.store(0);
    testMidBlockPauseOfStream(false);
    testMidBlockPauseOfStream(true);
    dispose();
}

// ---- stress ---------------------------------------------------------------------

// Every voice the controller plays gets a volume and a pan of its own,
// derived from a serial number, and keeps them. A reader that reads anything
// else for a handle read another voice.
float volumeOf(unsigned int aSerial) { return 0.001f * static_cast<float>(1 + aSerial % 997); }
float panOf(unsigned int aSerial) { return -1.0f + 0.002f * static_cast<float>(aSerial % 991); }

void testStress(bool aRing)
{
    std::printf("stress (%s): reads against plays, stops, sets and the mixer\n",
                aRing ? "render-ahead ring" : "direct mix");
    SoLoud::Soloud soloud;
    if (!initEngine(soloud, aRing))
        return;
    Tone endless(0.25f);
    Tone shortTone(0.25f, 700);
    constexpr int kTable = 48;
    // handle << 32 | serial, for the readers.
    std::atomic<unsigned long long> table[kTable];
    for (auto &entry : table)
        entry.store(0);
    std::atomic<unsigned long long> groupTable[4];
    for (auto &entry : groupTable)
        entry.store(0);
    std::atomic<bool> stop{false};
    std::atomic<long long> reads{0};
    std::atomic<int> wrong{0};

    std::vector<std::thread> threads;
    // The mixer. With the ring: the render worker, and the device callback,
    // the ring's only reader, which tops the ring up itself when the worker
    // falls behind.
    threads.emplace_back([&] {
        std::vector<float> out(kRenderAhead * 2);
        while (!stop.load())
        {
            if (aRing)
                soloud.renderRingTopUp_internal();
            else
                soloud.mix(out.data(), kQuantum);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });
    if (aRing)
    {
        threads.emplace_back([&] {
            std::vector<float> out(kRenderAhead * 2);
            while (!stop.load())
            {
                soloud.readRenderRingForDevice_internal(out.data(), kDevicePeriod);
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        });
    }
    for (int r = 0; r < 2; r++)
    {
        threads.emplace_back([&, r] {
            std::mt19937 random(100 + r);
            while (!stop.load())
            {
                const unsigned long long entry = table[random() % kTable].load();
                if (entry == 0)
                    continue;
                const SoLoud::handle h = static_cast<SoLoud::handle>(entry >> 32);
                const unsigned int serial = static_cast<unsigned int>(entry);
                const float volume = soloud.getVolume(h);
                const float pan = soloud.getPan(h);
                const double position = soloud.getStreamPosition(h);
                soloud.getPause(h);
                soloud.isValidVoiceHandle(h);
                soloud.getFadeOutTimeLeft(h);
                soloud.getEngineTime();
                // With the ring, a voice paused by a re-mix can read a
                // position a little below 0, as the locked read did.
                if ((volume != 0 && volume != volumeOf(serial)) || (pan != 0 && pan != panOf(serial)) ||
                    position < -1 || position > 30)
                {
                    if (wrong.fetch_add(1) < 5)
                        EXPECT(false, "handle 0x%08x (voice %u) read volume %f pan %f position %f", h, serial,
                               volume, pan, position);
                }
                const SoLoud::handle group = static_cast<SoLoud::handle>(groupTable[random() % 4].load());
                if (group != 0)
                {
                    soloud.isVoiceGroup(group);
                    soloud.getVolume(group);
                    soloud.getFadeOutTimeLeft(group);
                }
                reads.fetch_add(1);
            }
        });
    }

    // The controller.
    std::mt19937 random(aRing ? 11 : 10);
    unsigned int serial = 0;
    SoLoud::handle playing[kTable] = {};
    unsigned int serials[kTable] = {};
    SoLoud::handle groups[4] = {};
    const auto end = Clock::now() + std::chrono::milliseconds(1500);
    while (Clock::now() < end)
    {
        const int i = static_cast<int>(random() % kTable);
        const int op = static_cast<int>(random() % 10);
        if (op < 3 || playing[i] == 0)
        {
            if (playing[i] != 0)
            {
                if (random() % 2)
                    soloud.stop(playing[i]);
                else
                    soloud.stopWithFade(playing[i], 0.01);
            }
            serial++;
            const SoLoud::handle h = soloud.play(random() % 3 ? endless : shortTone, volumeOf(serial),
                                                 panOf(serial), random() % 5 == 0);
            playing[i] = h;
            serials[i] = serial;
            table[i].store(h == 0 ? 0 : (static_cast<unsigned long long>(h) << 32) | serial);
        }
        else if (op == 3)
        {
            // The same values: set again, so the setters run, but nothing
            // a reader could take for another voice.
            soloud.setVolume(playing[i], volumeOf(serials[i]));
            soloud.setPan(playing[i], panOf(serials[i]));
        }
        else if (op == 4)
        {
            soloud.setPause(playing[i], random() % 2);
        }
        else if (op == 5)
        {
            soloud.setPauseWithFade(playing[i], random() % 2, 0.02);
        }
        else if (op == 6)
        {
            soloud.seek(playing[i], 0.001 * (random() % 1000));
        }
        else if (op == 7)
        {
            soloud.fadeOutAndHold(playing[i], 0.02);
            soloud.fadeIn(playing[i], 0.02);
        }
        else
        {
            const int g = static_cast<int>(random() % 4);
            if (groups[g] == 0)
            {
                groups[g] = soloud.createVoiceGroup();
            }
            else if (random() % 8 == 0)
            {
                groupTable[g].store(0);
                soloud.destroyVoiceGroup(groups[g]);
                groups[g] = 0;
            }
            else
            {
                soloud.addVoiceToGroup(groups[g], playing[i]);
            }
            groupTable[g].store(groups[g]);
        }
    }
    stop.store(true);
    for (std::thread &t : threads)
        t.join();
    EXPECT(wrong.load() == 0, "%d reads returned another voice's values", wrong.load());
    EXPECT(reads.load() > 1000, "the readers read too little: %lld", reads.load());
    std::printf("  %lld reads, %u voices played\n", reads.load(), serial);
    soloud.deinit();
}

} // namespace

int main(int argc, char **argv)
{
    const std::string only = argc > 1 ? argv[1] : "";
    auto run = [&](const char *aName) { return only.empty() || only == aName; };

    if (run("stalled-mix"))
    {
        testStalledMix(false);
        testStalledMix(true);
    }
    if (run("locked-answers"))
    {
        testLockedAnswers(false, 12345, 3000);
        testLockedAnswers(true, 54321, 1500);
    }
    if (run("no-wait-top-up"))
        testNoWaitTopUp();
    if (run("read-after-set"))
        testReadAfterSet();
    if (run("global-volume"))
    {
        testGlobalVolumeAfterInit();
        testGlobalVolume();
        // Run the same reads against the non-published AudioWorklet path.
        soloud_test::useWebGlobalVolumeGetter = true;
        testGlobalVolumeAfterInit();
        testGlobalVolume();
        testWebGlobalVolumeWhileHeld();
        soloud_test::useWebGlobalVolumeGetter = false;
        testGlobalVolumeReplacedMidBlock();
    }
    if (run("paused-birth"))
    {
        testPausedBirth();
        testUnmixedBirth(false);
        testUnmixedBirth(true);
        testHeldBirth(true);
        testHeldBirth(false);
    }
    if (run("bus-replay"))
        testBusReplay();
    if (run("group-destroy"))
        testGroupDestruction();
    if (run("voice-limit"))
        testVoiceLimitReads();
    if (run("stale-handle"))
        testStaleHandle();
    if (run("bit-exact"))
        testBitExact();
    if (run("mid-block-pause"))
    {
        testMidBlockPause();
        testMidBlockPauseOfStreams();
    }
    if (run("stress"))
    {
        testStress(false);
        testStress(true);
    }

    if (gFailures.load() == 0)
    {
        std::printf("\nAll %d assertions passed.\n", gAssertions.load());
        return 0;
    }
    std::printf("\n%d assertions, %d failures\n", gAssertions.load(), gFailures.load());
    return 1;
}
