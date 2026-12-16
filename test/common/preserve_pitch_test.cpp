// Standalone tests for the speed change that keeps the pitch
// (Soloud::setPreservePitch(), flutter_soloud local patch "time stretch"):
// the relative play speed of a voice goes through its time stretch
// (src/soloud/src/core/soloud_timestretch.cpp) instead of the resampler.
//
// Cases:
//   api       what the switch does on every kind of voice, and its result
//   group     every voice of a group gets it, also when the group changes
//             during the call
//   same      at speed 1 the voice gives the same samples as without it
//   duration  a sound lasts its length divided by the speed
//   pitch     the pitch stays, at any speed; without the switch it moves
//   doppler   the Doppler effect still changes the pitch
//   position  the position advances as without the switch
//   seek      no audio from before a seek after it
//   loop      a loop without gaps, whose position does not drift from the
//             time heard times the speed with the wraps; a loop fade still
//             takes the click out of the wraps
//   end       the voice gives all the stretch holds, then ends, also while
//             inaudible
//   starved   a source without data plays what the stretch holds, then
//             pauses without a click
//   starved-tail  and it fades after the end of what the stretch gives, also
//             at a low rate and when switched off just before
//   stop      a scheduled stop at the same sample as without the switch
//   switch    turned on and off while it plays, without clicks
//   format    a source that takes its format from its data, which changes
//   onset     such a source keeps its pitch from the first frame it gives,
//             in the middle of a block of the mixer
//   alloc     the mixer does not allocate for the stretch
//   ring      with the render-ahead ring, a rollback puts every stretch back
//             as it was: the window mixed again is the same, sample for
//             sample, also across births, speed changes, pauses and a stop
//             placed at the playhead; the checkpoints do not allocate once
//             they have their snapshots
//   retro     a speed change, fade or oscillation, a pause and a stop
//             placed at the playhead while the ring holds frames after it:
//             the same samples as when made with nothing ahead
//   spares    the checkpoints do not give a stretch a spare snapshot too
//             small for it, which a speed change would make them replace
//
// The first output frame of a voice is always silent: the resampler starts
// from the block before the first one, which is empty.
//
// Device: none (SoLoud's null driver, mixed by hand). Assets: none.
//
//   ./test/common/preserve_pitch_test.sh [--asan] [--strict] [case]
//
// --strict makes the checks marked KNOWN BUG fail the run.

#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"
#include "soloud_echofilter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

// ---- Allocation counter ----------------------------------------------------

namespace {
std::atomic<bool> gCountAllocations(false);
std::atomic<long> gAllocations(0);
// Called once, from the next allocation of kHookSize bytes or more: a time
// stretch allocates its buffers with the audio mutex released.
void (*gOnLargeAllocation)(void *) = nullptr;
void *gOnLargeAllocationArg = nullptr;
constexpr std::size_t kHookSize = 4096;

void onAllocation(std::size_t aSize)
{
    if (gCountAllocations.load(std::memory_order_relaxed))
        gAllocations.fetch_add(1, std::memory_order_relaxed);
    if (aSize >= kHookSize && gOnLargeAllocation != nullptr)
    {
        void (*hook)(void *) = gOnLargeAllocation;
        gOnLargeAllocation = nullptr;
        hook(gOnLargeAllocationArg);
    }
}
}

void *operator new(std::size_t aSize)
{
    onAllocation(aSize);
    void *p = std::malloc(aSize ? aSize : 1);
    if (p == nullptr)
        throw std::bad_alloc();
    return p;
}
void *operator new[](std::size_t aSize) { return operator new(aSize); }
void *operator new(std::size_t aSize, const std::nothrow_t &) noexcept
{
    onAllocation(aSize);
    return std::malloc(aSize ? aSize : 1);
}
void *operator new[](std::size_t aSize, const std::nothrow_t &t) noexcept { return operator new(aSize, t); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { std::free(p); }

namespace {

int gFailures = 0;
int gAssertions = 0;
int gKnownBugs = 0;
bool gStrict = false;

#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::fprintf(stderr, "  FAIL [%s:%d] " format "\n", \
                     __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

// Reported, but fails the run only with --strict.
#define KNOWN_BUG(id, condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        if (gStrict) ++gFailures; else ++gKnownBugs; \
        std::fprintf(stderr, "  %s %s [%s:%d] " format "\n", \
                     gStrict ? "FAIL" : "KNOWN BUG", id, \
                     __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

constexpr unsigned int kRate = 48000;   // mixing rate
constexpr unsigned int kBlock = 512;    // frames per mix() call
const double kPi = 3.14159265358979323846;

// ---- Test sounds ------------------------------------------------------------

// Deterministic noise in [0.2, 0.5): never near zero, so a silent output
// frame is a gap, and the stretch, which crossfades it with itself, keeps it
// there too.
float noiseSample(unsigned int i)
{
    unsigned int x = i * 2654435761u + 0x9e3779b9u;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return 0.2f + 0.3f * (float)(x >> 8) / 16777216.0f;
}

enum Kind { NOISE, TONE, MARKED };

// A sound in memory, like a Wav: its frame i of channel c comes from
// sample(). MARKED is a tone over +0.5 before mMark and over -0.5 after it.
struct Sound;

// What a checkpoint saves of a sound in memory: where it reads.
const char kOffsetSnapshotKind = 0;
struct OffsetSnapshot : SoLoud::SourceStateSnapshot
{
    OffsetSnapshot() { mKind = &kOffsetSnapshotKind; }
    unsigned int mOffset = 0;
};

struct SoundInstance : SoLoud::AudioSourceInstance
{
    explicit SoundInstance(const Sound &aSound);
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride) override;
    bool hasEnded() override;
    // Restorable when the sound says so, as a Wav: the render-ahead ring can
    // then roll the voice back.
    SoLoud::SourceStateSnapshot *captureSourceState() override;
    bool captureSourceStateInto(SoLoud::SourceStateSnapshot *aState) override;
    void restoreSourceState(SoLoud::SourceStateSnapshot *aState) override
    {
        mOffset = static_cast<OffsetSnapshot *>(aState)->mOffset;
    }
    SoLoud::result rewind() override
    {
        mOffset = 0;
        mStreamPosition = 0;
        return SoLoud::SO_NO_ERROR;
    }
    const Sound &mSound;
    unsigned int mOffset = 0;
};

struct Sound : SoLoud::AudioSource
{
    Sound(Kind aKind, float aSamplerate, unsigned int aChannels, double aSeconds,
          double aFrequency = 440)
        : mKind(aKind), mFrames((unsigned int)std::lround(aSamplerate * aSeconds)),
          mFrequency(aFrequency)
    {
        mBaseSamplerate = aSamplerate;
        mChannels = aChannels;
        mMark = mFrames / 2;
    }
    ~Sound() override { stop(); }
    SoLoud::AudioSourceInstance *createInstance() override { return new SoundInstance(*this); }
    float sample(unsigned int aFrame, unsigned int aChannel) const
    {
        const double t = aFrame / (double)mBaseSamplerate;
        switch (mKind)
        {
        case NOISE:
            return noiseSample(aFrame * 7 + aChannel);
        case TONE:
            return (float)(0.5 * std::sin(2 * kPi * mFrequency * t + 0.3 * aChannel));
        case MARKED:
            return (aFrame < mMark ? 0.5f : -0.5f) +
                (float)(0.1 * std::sin(2 * kPi * mFrequency * t));
        }
        return 0;
    }
    Kind mKind;
    unsigned int mFrames;
    double mFrequency;
    unsigned int mMark;
    bool mRestorable = false;
};

SoundInstance::SoundInstance(const Sound &aSound) : mSound(aSound) {}

SoLoud::SourceStateSnapshot *SoundInstance::captureSourceState()
{
    if (!mSound.mRestorable)
        return nullptr;
    OffsetSnapshot *s = new OffsetSnapshot;
    s->mOffset = mOffset;
    return s;
}

bool SoundInstance::captureSourceStateInto(SoLoud::SourceStateSnapshot *aState)
{
    if (!mSound.mRestorable || aState == nullptr || aState->mKind != &kOffsetSnapshotKind)
        return false;
    static_cast<OffsetSnapshot *>(aState)->mOffset = mOffset;
    return true;
}

unsigned int SoundInstance::getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride)
{
    const unsigned int n = std::min(aSamples, mSound.mFrames - std::min(mOffset, mSound.mFrames));
    for (unsigned int c = 0; c < mChannels; c++)
        for (unsigned int i = 0; i < n; i++)
            aBuffer[c * aStride + i] = mSound.sample(mOffset + i, c);
    mOffset += n;
    return n;
}

bool SoundInstance::hasEnded() { return mOffset >= mSound.mFrames; }

// A source that writes into the mix directly, as a realtime stream or a
// custom DSP source.
struct DirectInstance : SoLoud::AudioSourceInstance
{
    DirectInstance() { mFlags |= REALTIME_DIRECT; }
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride) override
    {
        for (unsigned int c = 0; c < mChannels; c++)
            std::memset(aBuffer + c * aStride, 0, sizeof(float) * aSamples);
        return aSamples;
    }
    bool hasEnded() override { return false; }
};

struct Direct : SoLoud::AudioSource
{
    Direct() { mBaseSamplerate = 48000; mChannels = 1; }
    ~Direct() override { stop(); }
    SoLoud::AudioSourceInstance *createInstance() override { return new DirectInstance; }
};

// A stream in memory: it runs out of data at mStarveAt until more is given
// (mAvailable), like a buffer stream that waits for data, and then asks the
// engine to pause its voice once it has played what it holds. With mEnds, it
// ends there instead.
struct Stream;

struct StreamInstance : SoLoud::AudioSourceInstance
{
    StreamInstance(Stream &aStream);
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride) override;
    bool hasEnded() override;
    Stream &mStream;
    unsigned int mOffset = 0;
    // With mEnds: a read has come back empty.
    bool mEmpty = false;
};

struct Stream : SoLoud::AudioSource
{
    Stream(SoLoud::Soloud &aSoloud, unsigned int aAvailable, float aSamplerate = 48000,
           bool aEnds = false)
        : mSoloud(aSoloud), mAvailable(aAvailable), mEnds(aEnds)
    {
        mBaseSamplerate = aSamplerate;
        mChannels = 1;
    }
    ~Stream() override { stop(); }
    SoLoud::AudioSourceInstance *createInstance() override { return new StreamInstance(*this); }
    SoLoud::Soloud &mSoloud;
    unsigned int mAvailable;
    bool mEnds;
    int mStarvations = 0;
    int mShortReads = 0;
};

StreamInstance::StreamInstance(Stream &aStream) : mStream(aStream)
{
    // As the streams: the edges of the data fade.
    mFadesGaps = true;
}

unsigned int StreamInstance::getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride)
{
    const unsigned int n = std::min(aSamples, mStream.mAvailable - std::min(mOffset, mStream.mAvailable));
    for (unsigned int i = 0; i < n; i++)
        aBuffer[i] = noiseSample(mOffset + i);
    (void)aStride;
    mOffset += n;
    if (n > 0 && n < aSamples)
        mStream.mShortReads++;
    if (n == 0 && mStream.mEnds)
        mEmpty = true;
    if (n == 0 && !mStream.mEnds)
    {
        mStream.mStarvations++;
        mStream.mSoloud.pauseStarvedVoice_internal(this);
    }
    return n;
}

// Only once a read has come back empty: the short read before it gets the
// gap fade at the end of its data, as when the stream waits for data.
bool StreamInstance::hasEnded()
{
    return mStream.mEnds && mEmpty;
}

// A source that takes its format from its data, as a stream of
// BufferType::AUTO: it learns it in a read, and a script changes it later.
struct Auto;

struct AutoInstance : SoLoud::AudioSourceInstance
{
    explicit AutoInstance(Auto &aAuto) : mAuto(aAuto) {}
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride) override;
    bool hasEnded() override { return false; }
    bool takesFormatFromData() override { return true; }
    Auto &mAuto;
    unsigned int mOffset = 0;
    unsigned int mReads = 0;
};

struct Auto : SoLoud::AudioSource
{
    struct Step { unsigned int mFromRead; float mRate; unsigned int mChannels; };
    Auto(float aDeclaredRate, unsigned int aDeclaredChannels, std::vector<Step> aSteps)
        : mSteps(aSteps)
    {
        mBaseSamplerate = aDeclaredRate;
        mChannels = aDeclaredChannels;
    }
    ~Auto() override { stop(); }
    SoLoud::AudioSourceInstance *createInstance() override { return new AutoInstance(*this); }
    std::vector<Step> mSteps;
};

unsigned int AutoInstance::getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride)
{
    const unsigned int read = mReads++;
    const Auto::Step *step = nullptr;
    for (const Auto::Step &s : mAuto.mSteps)
        if (read >= s.mFromRead)
            step = &s;
    if (step == nullptr)
        return 0;  // no data yet
    if (step->mRate != mBaseSamplerate || step->mChannels != mChannels)
    {
        mBaseSamplerate = step->mRate;
        updateSamplerate_internal();
        mChannels = step->mChannels;
    }
    for (unsigned int c = 0; c < mChannels; c++)
        for (unsigned int i = 0; i < aSamples; i++)
            aBuffer[c * aStride + i] = 0.4f * (float)std::sin(2 * kPi * 300 * (mOffset + i) / mBaseSamplerate + c);
    mOffset += aSamples;
    return aSamples;
}

// ---- Helpers ----------------------------------------------------------------

struct Engine
{
    SoLoud::Soloud s;
    // Count the allocations of mix() alone.
    bool mCountMix = false;
    // When set, render() puts the right channel here.
    std::vector<float> *mRight = nullptr;
    Engine(unsigned int aResampler = SoLoud::Soloud::RESAMPLER_LINEAR)
    {
        s.init(0, SoLoud::Soloud::NULLDRIVER, kRate, kBlock, 2);
        s.setMainResampler(aResampler);
    }
    ~Engine() { s.deinit(); }
    // The left channel of the next aFrames frames, in blocks of kBlock;
    // aEach is called before each block with the first frame of it.
    template <class F>
    std::vector<float> render(unsigned int aFrames, F aEach)
    {
        std::vector<float> left;
        left.reserve(aFrames);
        std::vector<float> block(2 * kBlock);
        for (unsigned int done = 0; done < aFrames; done += kBlock)
        {
            aEach(done);
            gCountAllocations.store(mCountMix);
            s.mix(block.data(), kBlock);
            gCountAllocations.store(false);
            for (unsigned int i = 0; i < kBlock && done + i < aFrames; i++)
            {
                left.push_back(block[2 * i]);
                if (mRight != nullptr)
                    mRight->push_back(block[2 * i + 1]);
            }
        }
        return left;
    }
    std::vector<float> render(unsigned int aFrames)
    {
        return render(aFrames, [](unsigned int) {});
    }
};

// A paused voice of aSound with the switch set and the speed, then resumed.
SoLoud::handle start(SoLoud::Soloud &s, SoLoud::AudioSource &aSound, bool aPreserve,
                     float aSpeed)
{
    const SoLoud::handle h = s.play(aSound, 1, 0, true);
    if (aPreserve)
        s.setPreservePitch(h, true);
    s.setRelativePlaySpeed(h, aSpeed);
    s.setPause(h, false);
    return h;
}

// The longest period the stretch looks for, at 65 Hz, in output frames.
const double kLongestPeriod = kRate / 65.0;

// Silent frames in [1, aTo]: frame 0 always is (see the top).
int silentFrames(const std::vector<float> &aOut, int aTo)
{
    int n = 0;
    for (int i = 1; i <= aTo && i < (int)aOut.size(); i++)
        if (std::fabs(aOut[(size_t)i]) < 1e-6f)
            n++;
    return n;
}

int lastNonSilent(const std::vector<float> &aOut)
{
    for (int i = (int)aOut.size() - 1; i >= 0; i--)
        if (std::fabs(aOut[(size_t)i]) > 1e-6f)
            return i;
    return -1;
}

// The frequency of a tone from its rising zero crossings in [aFrom, aTo).
double frequency(const std::vector<float> &aOut, size_t aFrom, size_t aTo)
{
    double first = -1, last = -1;
    int crossings = 0;
    for (size_t i = aFrom + 1; i < aTo && i < aOut.size(); i++)
    {
        if (aOut[i - 1] < 0 && aOut[i] >= 0)
        {
            const double t = (i - 1) + aOut[i - 1] / (aOut[i - 1] - aOut[i]);
            if (first < 0)
                first = t;
            last = t;
            crossings++;
        }
    }
    if (crossings < 2)
        return 0;
    return (crossings - 1) * (double)kRate / (last - first);
}

double maxStep(const std::vector<float> &aOut, size_t aFrom, size_t aTo)
{
    double most = 0;
    for (size_t i = aFrom + 1; i < aTo && i < aOut.size(); i++)
        most = std::max(most, (double)std::fabs(aOut[i] - aOut[i - 1]));
    return most;
}

unsigned long long hashOf(const std::vector<float> &aOut)
{
    unsigned long long x = 1469598103934665603ull;
    for (float f : aOut)
    {
        unsigned int u;
        std::memcpy(&u, &f, 4);
        x = (x ^ u) * 1099511628211ull;
    }
    return x;
}

// ---- Cases ------------------------------------------------------------------

void testApi()
{
    Engine e;
    SoLoud::Soloud &s = e.s;
    Sound sound(TONE, 44100, 2, 2.0);
    const SoLoud::handle h = s.play(sound, 1, 0, true);
    EXPECT(!s.getPreservePitch(h), "off by default");
    EXPECT(s.setPreservePitch(h, true) == SoLoud::SO_NO_ERROR, "turned on");
    EXPECT(s.getPreservePitch(h), "on");
    EXPECT(s.setPreservePitch(h, true) == SoLoud::SO_NO_ERROR, "turned on twice");
    EXPECT(s.setPreservePitch(h, false) == SoLoud::SO_NO_ERROR, "turned off");
    EXPECT(!s.getPreservePitch(h), "off");
    EXPECT(s.setPreservePitch(h, false) == SoLoud::SO_NO_ERROR, "turned off twice");
    EXPECT(s.setPreservePitch(h, true) == SoLoud::SO_NO_ERROR && s.getPreservePitch(h),
           "on again with the stretch it has");
    EXPECT(s.getRelativePlaySpeed(h) == 1.0f, "the speed is left alone");

    EXPECT(s.setPreservePitch(0xfffffff, true) == SoLoud::INVALID_PARAMETER, "invalid handle");
    EXPECT(!s.getPreservePitch(0xfffffff), "invalid handle reads false");

    // Excluded voices: no effect, and the switch reads false.
    SoLoud::Bus bus;
    const SoLoud::handle hb = s.play(bus);
    EXPECT(s.setPreservePitch(hb, true) == SoLoud::NOT_IMPLEMENTED, "a bus");
    EXPECT(!s.getPreservePitch(hb), "a bus reads false");
    EXPECT(s.setPreservePitch(hb, false) == SoLoud::SO_NO_ERROR, "off on a bus");
    Direct direct;
    const SoLoud::handle hd = s.play(direct, 1, 0, true);
    EXPECT(s.setPreservePitch(hd, true) == SoLoud::NOT_IMPLEMENTED, "a realtime source");
    EXPECT(!s.getPreservePitch(hd), "a realtime source reads false");
    Sound low(TONE, 7999, 1, 0.5);
    const SoLoud::handle hl = s.play(low, 1, 0, true);
    EXPECT(s.setPreservePitch(hl, true) == SoLoud::NOT_IMPLEMENTED, "under 8 kHz");
    EXPECT(!s.getPreservePitch(hl), "under 8 kHz reads false");
    Sound high(TONE, 192001, 1, 0.1);
    const SoLoud::handle hh = s.play(high, 1, 0, true);
    EXPECT(s.setPreservePitch(hh, true) == SoLoud::NOT_IMPLEMENTED, "over 192 kHz");
    Sound edge(TONE, 8000, 8, 0.1);
    const SoLoud::handle he = s.play(edge, 1, 0, true);
    EXPECT(s.setPreservePitch(he, true) == SoLoud::SO_NO_ERROR && s.getPreservePitch(he),
           "8 kHz with 8 channels");

    // A group: every voice of it.
    const SoLoud::handle g = s.createVoiceGroup();
    const SoLoud::handle h1 = s.play(sound, 1, 0, true);
    const SoLoud::handle h2 = s.play(sound, 1, 0, true);
    s.addVoiceToGroup(g, h1);
    s.addVoiceToGroup(g, h2);
    EXPECT(s.setPreservePitch(g, true) == SoLoud::SO_NO_ERROR, "a group");
    EXPECT(s.getPreservePitch(h1) && s.getPreservePitch(h2), "each voice of the group");
    s.addVoiceToGroup(g, hb);
    EXPECT(s.setPreservePitch(g, true) == SoLoud::NOT_IMPLEMENTED, "a group with a bus in it");
    EXPECT(s.setPreservePitch(g, false) == SoLoud::SO_NO_ERROR, "a group off");
    EXPECT(!s.getPreservePitch(h1) && !s.getPreservePitch(h2), "each voice of the group off");
    s.destroyVoiceGroup(g);

    // A source that takes its format from its data and does not know it yet
    // (no channels): the switch waits for it.
    Auto unknown(44100, 0, {{2, 22050, 1}});
    const SoLoud::handle ha = s.play(unknown, 1, 0, true);
    EXPECT(s.setPreservePitch(ha, true) == SoLoud::SO_NO_ERROR, "format still unknown");
    EXPECT(s.getPreservePitch(ha), "reads true while the format is unknown");
    Auto tooHigh(44100, 0, {{1, 250000, 1}});
    const SoLoud::handle hx = s.play(tooHigh, 1, 0, true);
    EXPECT(s.setPreservePitch(hx, true) == SoLoud::SO_NO_ERROR, "format not known yet");
    s.setPause(ha, false);
    s.setPause(hx, false);
    s.setRelativePlaySpeed(hx, 1.5f);
    e.render(8 * kBlock);
    EXPECT(s.getPreservePitch(ha), "a supported format came: on");
    EXPECT(!s.getPreservePitch(hx), "an unsupported format came: no effect");
}

void testSame()
{
    for (float rate : {22050.f, 44100.f, 48000.f})
        for (unsigned int channels : {1u, 2u})
            for (Kind kind : {TONE, NOISE})
            {
                // Both channels: a stereo source sends its second one to the
                // right.
                unsigned long long hash[2][2] = {{0, 0}, {0, 0}};
                for (int on = 0; on < 2; on++)
                {
                    Engine e;
                    std::vector<float> right;
                    e.mRight = &right;
                    Sound sound(kind, rate, channels, 1.5);
                    start(e.s, sound, on != 0, 1.0f);
                    hash[on][0] = hashOf(e.render(kRate * 2));
                    hash[on][1] = hashOf(right);
                }
                EXPECT(hash[0][0] == hash[1][0], "speed 1 is the same at %.0f Hz, %u channels, kind %d",
                       rate, channels, (int)kind);
                EXPECT(hash[0][1] == hash[1][1],
                       "speed 1 is the same on the right at %.0f Hz, %u channels, kind %d",
                       rate, channels, (int)kind);
            }
}

void testDuration()
{
    // The stretch gives the length of its source divided by the speed,
    // within 2 ms away from 0.5x-2x (time_stretch_test checks it). Its last
    // frames can be the silence it puts after the end of the source, so the
    // audible end is checked within the longest period, and gaps only before
    // what the last periods of the source become.
    for (float speed : {0.05f, 0.3f, 0.5f, 0.8f, 1.25f, 2.f, 3.f, 7.f, 20.f})
    {
        const double seconds = speed < 0.1f ? 0.25 : 1.0;
        Engine e;
        Sound sound(NOISE, kRate, 1, seconds);
        const SoLoud::handle h = start(e.s, sound, true, speed);
        const double expected = sound.mFrames / (double)speed;
        unsigned int endedAt = 0;
        const std::vector<float> out = e.render((unsigned int)(expected + kRate), [&](unsigned int frame) {
            if (endedAt == 0 && !e.s.isValidVoiceHandle(h))
                endedAt = frame;
        });
        // Frame 0 is silent: the sound ends one frame late.
        const int last = lastNonSilent(out);
        const double error = (last - expected) / kRate;
        EXPECT(error <= 1.0 / kRate && -error <= kLongestPeriod / kRate,
               "speed %.2f: the audio ends %.1f ms off", speed, error * 1000);
        EXPECT(endedAt > 0 && endedAt <= (unsigned int)expected + 3 * kBlock,
               "speed %.2f: the voice ends at %u, the sound at %.0f", speed, endedAt, expected);
        const int tail = (int)((2 * kLongestPeriod + kBlock) / speed) + (int)kBlock;
        const int gaps = silentFrames(out, (int)expected - tail);
        EXPECT(gaps == 0, "speed %.2f: %d silent frames inside the sound", speed, gaps);
    }
}

void testPitch()
{
    for (float rate : {22050.f, 44100.f, 48000.f})
        for (float speed : {0.5f, 0.75f, 1.5f, 2.f, 3.f})
        {
            for (int on = 0; on < 2; on++)
            {
                Engine e(SoLoud::Soloud::RESAMPLER_CATMULLROM);
                const double f = 220;
                Sound sound(TONE, rate, 1, 4.0, f);
                start(e.s, sound, on != 0, speed);
                const std::vector<float> out = e.render(kRate);
                const double measured = frequency(out, kRate / 4, kRate);
                const double want = on ? f : f * speed;
                // The period is a whole number of source frames.
                const double period = std::floor(rate / f);
                const double tolerance = on
                    ? std::fabs(speed - 1) / (2 * period) + std::pow(2.0, 1 / 1200.0) - 1
                    : 0.001;
                EXPECT(std::fabs(measured / want - 1) <= tolerance,
                       "%s at %.2fx, %.0f Hz: %.2f Hz, want %.2f",
                       on ? "on" : "off", speed, rate, measured, want);
            }
        }
}

void testDoppler()
{
    // A source that comes closer at a third of the speed of sound: the
    // Doppler effect raises the pitch by 1.5, with the switch on too, and
    // the speed does not.
    const double f = 220;
    double measured[2] = {0, 0};
    for (int on = 0; on < 2; on++)
    {
        Engine e(SoLoud::Soloud::RESAMPLER_CATMULLROM);
        Sound sound(TONE, kRate, 1, 4.0, f);
        const SoLoud::handle h = e.s.play3d(sound, 0, 0, -50, 0, 0, 343.0f / 3, 1, true);
        e.s.set3dSourceDopplerFactor(h, 1.0f);
        e.s.set3dSourceMinMaxDistance(h, 1, 1000);
        if (on)
            e.s.setPreservePitch(h, true);
        e.s.setRelativePlaySpeed(h, 2.0f);
        e.s.setPause(h, false);
        e.s.update3dAudio();
        const std::vector<float> out = e.render(kRate / 2);
        measured[on] = frequency(out, kRate / 8, kRate / 2);
    }
    EXPECT(std::fabs(measured[1] / (f * 1.5) - 1) < 0.01, "on: %.2f Hz, want %.2f", measured[1], f * 1.5);
    EXPECT(std::fabs(measured[0] / (f * 3) - 1) < 0.01, "off: %.2f Hz, want %.2f", measured[0], f * 3);
}

void testPosition()
{
    for (float speed : {0.5f, 1.7f})
    {
        double position[2] = {0, 0};
        for (int on = 0; on < 2; on++)
        {
            Engine e;
            Sound sound(TONE, 44100, 1, 4.0);
            const SoLoud::handle h = start(e.s, sound, on != 0, speed);
            e.render(40 * kBlock);
            position[on] = e.s.getStreamPosition(h);
        }
        EXPECT(std::fabs(position[0] - position[1]) < 1e-9,
               "speed %.1f: position %.6f, %.6f without the switch", speed, position[1], position[0]);
    }
}

void testSeek()
{
    for (float speed : {0.6f, 1.0f, 2.2f})
    {
        Engine e;
        Sound sound(MARKED, 44100, 1, 4.0);
        const SoLoud::handle h = start(e.s, sound, true, speed);
        const unsigned int seekAt = 20 * kBlock;
        const std::vector<float> out = e.render(40 * kBlock, [&](unsigned int frame) {
            if (frame == seekAt)
                e.s.seek(h, 3.0);
        });
        // Before: the first half, over +0.4 (+0.27 once panned and scaled).
        // After: the second, under -0.4, but for the first frames the
        // resampler blends.
        int before = 0, after = 0, second = 0, counted = 0;
        for (unsigned int i = seekAt + 2; i < out.size(); i++)
            if (out[i] > 0)
                after++;
        for (unsigned int i = seekAt + kBlock; i < out.size(); i++, counted++)
            if (out[i] < -0.2f)
                second++;
        for (unsigned int i = kBlock; i < seekAt; i++)
            if (out[i] < 0)
                before++;
        EXPECT(before == 0, "speed %.1f: %d frames of the second half before the seek", speed, before);
        EXPECT(after == 0, "speed %.1f: %d frames from before the seek after it", speed, after);
        EXPECT(second == counted, "speed %.1f: %d of %d frames after the seek play the second half",
               speed, second, counted);
    }
}

void testLoop()
{
    for (float speed : {0.7f, 1.7f})
    {
        Engine e;
        Sound sound(NOISE, 44100, 1, 0.3);
        const SoLoud::handle h = e.s.play(sound, 1, 0, true);
        const double loopPoint = 0.05;
        e.s.setLooping(h, true);
        e.s.setLoopPoint(h, loopPoint);
        e.s.setPreservePitch(h, true);
        e.s.setRelativePlaySpeed(h, speed);
        e.s.setPause(h, false);
        // The position against the time heard times the speed, wrapped into
        // the loop region. A wrap seeks the source, which sets the position to
        // the point the stretch reads at: up to 31 ms of the source ahead of
        // what is heard (it reads twice the longest period ahead), plus a
        // block and a period, as the setPreservePitch dartdoc says. It must
        // not drift further with every wrap.
        const double length = sound.mFrames / 44100.0;
        const double region = length - loopPoint;
        double worst = 0;
        const std::vector<float> out = e.render(3 * kRate, [&](unsigned int frame) {
            const double t = frame / (double)kRate * speed;
            const double want = t < length ? t : loopPoint + std::fmod(t - length, region);
            double err = e.s.getStreamPosition(h) - want;
            if (err > region / 2)
                err -= region;
            if (err < -region / 2)
                err += region;
            worst = std::max(worst, std::fabs(err));
        });
        const int gaps = silentFrames(out, (int)out.size() - 1);
        EXPECT(gaps == 0, "speed %.1f: %d silent frames in a loop", speed, gaps);
        EXPECT(e.s.isValidVoiceHandle(h), "speed %.1f: the loop plays on", speed);
        const double limit = 0.031 + (kBlock + kLongestPeriod) / kRate * speed;
        std::printf("  speed %.1f: the position is up to %.1f ms of the sound from the time "
                    "heard times the speed\n",
                    speed, worst * 1000);
        EXPECT(worst <= limit,
               "speed %.1f: the position is up to %.1f ms from the time heard times the speed, "
               "more than %.1f ms",
               speed, worst * 1000, limit * 1000);
    }
    // A loop region whose ends are far apart in the cycle of a tone, with a
    // loop fade: the stretch gets the faded source, so the wraps do not click
    // with the switch on either. Without the fade each wrap jumps.
    for (float speed : {0.7f, 1.7f})
    {
        double steps[2] = {0, 0}, tone = 0;
        for (int fade = 0; fade < 2; fade++)
        {
            Engine e(SoLoud::Soloud::RESAMPLER_CATMULLROM);
            Sound sound(TONE, 44100, 1, 0.3, 300);
            const SoLoud::handle h = e.s.play(sound, 1, 0, true);
            e.s.setLooping(h, true);
            e.s.setLoopPoint(h, 0.0513);
            e.s.setLoopEndPoint(h, 0.24633);
            if (fade)
                e.s.setLoopFadeTime(h, 0.005);
            e.s.setPreservePitch(h, true);
            e.s.setRelativePlaySpeed(h, speed);
            e.s.setPause(h, false);
            const std::vector<float> out = e.render(2 * kRate);
            // The tone's own step, before the first wrap.
            const unsigned int firstWrap = (unsigned int)(0.2 / speed * kRate);
            for (unsigned int i = kBlock + 1; i < firstWrap; i++)
                tone = std::max(tone, (double)std::fabs(out[i] - out[i - 1]));
            for (unsigned int i = kBlock + 1; i < out.size(); i++)
                steps[fade] = std::max(steps[fade], (double)std::fabs(out[i] - out[i - 1]));
        }
        EXPECT(steps[1] <= 1.5 * tone,
               "speed %.1f: a step of %.3f at a faded wrap, the tone steps %.3f (%.3f without "
               "the fade)",
               speed, steps[1], tone, steps[0]);
        EXPECT(steps[0] > 1.5 * tone,
               "speed %.1f: without the fade no wrap jumps (step %.3f, the tone %.3f): the case "
               "shows nothing",
               speed, steps[0], tone);
    }
}

void testEnd()
{
    // A voice whose source ends while the stretch still holds audio, also
    // ticking while inaudible: a 3D voice too quiet to hear, which the mixer
    // does not mix but keeps reading.
    for (int inaudible = 0; inaudible < 2; inaudible++)
    {
        Engine e;
        Sound sound(NOISE, kRate, 1, 0.5);
        const SoLoud::handle h = inaudible
            ? e.s.play3d(sound, 0, 0, 0, 0, 0, 0, 0.0005f, true)
            : e.s.play(sound, 1.0f, 0, true);
        e.s.setInaudibleBehavior(h, true, false);
        e.s.setPreservePitch(h, true);
        e.s.setRelativePlaySpeed(h, 0.5f);
        e.s.setPause(h, false);
        if (inaudible)
            e.s.update3dAudio();
        unsigned int endedAt = 0;
        const std::vector<float> out = e.render(3 * kRate, [&](unsigned int frame) {
            if (endedAt == 0 && !e.s.isValidVoiceHandle(h))
                endedAt = frame;
        });
        const double expected = sound.mFrames / 0.5;
        EXPECT(endedAt >= expected - kLongestPeriod && endedAt <= expected + 3 * kBlock,
               "%s: the voice ends at %u, expected about %.0f",
               inaudible ? "inaudible" : "audible", endedAt, expected);
        if (inaudible)
            EXPECT(lastNonSilent(out) < 0, "inaudible: the voice was mixed, up to frame %d",
                   lastNonSilent(out));
    }
    {
        // Turned off with audio in the stretch: it gives it, and then the
        // source, without a gap.
        Engine e;
        Sound sound(NOISE, kRate, 1, 1.0);
        const SoLoud::handle h = start(e.s, sound, true, 0.5f);
        const unsigned int offAt = 30 * kBlock;
        const std::vector<float> out = e.render(3 * kRate, [&](unsigned int frame) {
            if (frame == offAt)
                e.s.setPreservePitch(h, false);
        });
        const int last = lastNonSilent(out);
        EXPECT(silentFrames(out, last) == 0, "turned off: %d silent frames", silentFrames(out, last));
        // Every frame of the source is played at 0.5x, so the sound lasts
        // twice its length; but the frames the stretch had already made
        // longer come out first, and the resampler makes them longer again:
        // up to its output buffer (a block and two periods) more.
        const double expected = sound.mFrames / 0.5;
        EXPECT(last >= expected - kLongestPeriod && last <= expected + 3 * kLongestPeriod + kBlock,
               "turned off: lasts %d frames, expected %.0f and up to a block more", last, expected);
        EXPECT(!e.s.isValidVoiceHandle(h), "turned off: the voice ended");
    }
}

void testStarved()
{
    // A stream that runs out of data within a read of the mixer: the gap
    // fade fades the end of its data, the stretch plays what it holds, and
    // the voice pauses without a click. Ending exactly at the end of a read,
    // the data has no fade: bug P18, with or without the switch.
    for (int aligned = 0; aligned < 2; aligned++)
        for (int on = 0; on < 2; on++)
            for (float speed : {0.5f, 1.0f, 1.5f})
            {
                Engine e;
                const unsigned int data = 20 * kBlock + (aligned ? 0 : 300);
                Stream stream(e.s, data);
                const SoLoud::handle h = start(e.s, stream, on != 0, speed);
                const unsigned int runsOut = (unsigned int)(data / speed);
                const std::vector<float> out = e.render(runsOut + 20 * kBlock);
                const char *what = on ? "on" : "off";
                EXPECT(stream.mStarvations > 0, "%s, speed %.1f: the stream ran out", what, speed);
                EXPECT(e.s.getPause(h), "%s, speed %.1f: the voice is paused", what, speed);
                // It played what the stretch held: audio up to about where
                // the data ran out, and no gap before.
                const int last = lastNonSilent(out);
                EXPECT(last >= (int)runsOut - (int)kLongestPeriod - (int)kBlock && last <= (int)runsOut + 1,
                       "%s, speed %.1f: plays up to %d, the data lasts to %u", what, speed, last, runsOut);
                const int gaps = silentFrames(out, last - (int)(0.02 * kRate));
                EXPECT(gaps == 0, "%s, speed %.1f: %d silent frames before the data ran out", what, speed, gaps);
                // Without a click: the noise moves by at most 0.3 a frame,
                // scaled by the pan; and its last frames fade to silence,
                // where a cut jumps from at least 0.13 (0.2 panned and
                // scaled) to 0.
                const double step = maxStep(out, (size_t)std::max(1, last - (int)kRate / 10), out.size());
                double tail = 0;
                for (int i = std::max(0, last - 4); i <= last; i++)
                    tail = std::max(tail, (double)std::fabs(out[(size_t)i]));
                if (aligned)
                    KNOWN_BUG("P18", step < 0.3 * 0.71 && tail < 0.02,
                              "%s, speed %.1f: a step of %.3f, last frames up to %.3f where the data "
                              "ends with a read", what, speed, step, tail);
                else
                    EXPECT(step < 0.3 * 0.71 && tail < 0.02,
                           "%s, speed %.1f: a step of %.3f, last frames up to %.3f where it stops",
                           what, speed, step, tail);

                // More data: it plays again.
                stream.mAvailable += 20 * kBlock;
                e.s.setPause(h, false);
                const std::vector<float> more = e.render(10 * kBlock);
                EXPECT(lastNonSilent(more) > (int)(5 * kBlock), "%s, speed %.1f: plays again", what, speed);
            }
}

// A voice that runs out of data fades only after the end of what the stretch
// gives: up to there, the same samples as when its source ends at that point
// instead. The stretch reads the source in the middle of a block, after it
// has given part of it, which at a low rate lasts up to three times as long
// in the output. Switched off just before, the stretch gives what it holds
// to the block, and the source is then read directly.
void testStarvedTail()
{
    int cases = 0, failed = 0;
    for (float rate : {16000.0f, 48000.0f})
        for (float speed : {0.5f, 0.8f, 1.5f, 2.5f})
            for (unsigned int extra : {0u, 130u, 260u, 390u})
                for (int off = 0; off < 2; off++)
                {
                    std::vector<float> out[2];
                    int starvations = 0;
                    bool switched = false;
                    for (int ends = 0; ends < 2; ends++)
                    {
                        Engine e;
                        const unsigned int data = (unsigned int)(rate / 2) + extra;
                        Stream stream(e.s, data, rate, ends != 0);
                        const SoLoud::handle h = start(e.s, stream, true, speed);
                        switched = false;
                        const unsigned int frames =
                            (unsigned int)(data / speed * kRate / rate) + 20 * kBlock;
                        out[ends] = e.render(frames, [&](unsigned int) {
                            if (off && !switched && stream.mShortReads > 0)
                            {
                                e.s.setPreservePitch(h, false);
                                switched = true;
                            }
                        });
                        if (!ends)
                            starvations = stream.mStarvations;
                    }
                    const char *what = off ? ", switched off" : "";
                    EXPECT(starvations > 0 && (switched || !off),
                           "rate %.0f, speed %.1f, %u more frames%s: no starvation", rate, speed,
                           extra, what);
                    const int end = lastNonSilent(out[1]);
                    int differ = -1;
                    for (int i = 0; i <= end && differ < 0; i++)
                        if (std::fabs(out[0][(size_t)i] - out[1][(size_t)i]) > 1e-6f)
                            differ = i;
                    cases++;
                    failed += !(end > 0 && differ < 0);
                    EXPECT(end > 0 && differ < 0,
                           "rate %.0f, speed %.1f, %u more frames%s: the voice fades at %d, before "
                           "the end of what the stretch gives, %d",
                           rate, speed, extra, what, differ, end);
                }
    std::printf("  %d of %d cases fade too early\n", failed, cases);
}

void testStop()
{
    int last[2] = {0, 0};
    for (int on = 0; on < 2; on++)
    {
        Engine e;
        Sound sound(NOISE, kRate, 1, 4.0);
        const SoLoud::handle h = start(e.s, sound, on != 0, 0.7f);
        e.s.scheduleStop(h, 0.3);
        last[on] = lastNonSilent(e.render(kRate));
    }
    EXPECT(last[0] == last[1], "a scheduled stop at %d, %d without the switch", last[1], last[0]);
}

void testSwitch()
{
    for (float speed : {0.6f, 1.5f})
    {
        Engine e(SoLoud::Soloud::RESAMPLER_CATMULLROM);
        const double f = 150;
        Sound sound(TONE, 44100, 1, 6.0, f);
        const SoLoud::handle h = start(e.s, sound, false, speed);
        const std::vector<float> out = e.render(4 * kRate, [&](unsigned int frame) {
            const unsigned int b = frame / kBlock;
            if (b % 37 == 10)
                e.s.setPreservePitch(h, true);
            if (b % 37 == 29)
                e.s.setPreservePitch(h, false);
        });
        // The steepest a tone of f Hz gets, at the highest pitch it has,
        // with room for the crossfades of the stretch.
        const double tone = 0.5 * 0.7072 * 2 * kPi * f * std::max(1.0f, speed) / kRate;
        const double step = maxStep(out, kBlock, out.size());
        EXPECT(step <= 1.5 * tone, "speed %.1f: a step of %.4f, the tone's is %.4f", speed, step, tone);
    }
}

void testFormat()
{
    // Unknown format (no channels), then 22050 Hz mono, then 96 kHz with 8
    // channels, then 300 kHz (unsupported: the resampler applies the speed
    // again), then 16 kHz stereo. The steps count the reads of the source.
    Engine e;
    Auto source(44100, 0, {{2, 22050, 1}, {40, 96000, 8}, {120, 300000, 2}, {300, 16000, 2}});
    const SoLoud::handle h = e.s.play(source, 1, 0, true);
    EXPECT(e.s.setPreservePitch(h, true) == SoLoud::SO_NO_ERROR, "turned on");
    EXPECT(e.s.getPreservePitch(h), "on while the format is unknown");
    e.s.setRelativePlaySpeed(h, 1.5f);
    e.s.setPause(h, false);
    // Each format as the voice had it after a block, and the switch.
    struct Seen { unsigned int mFrame; float mRate; bool mOn; };
    std::vector<Seen> seen;
    const std::vector<float> out = e.render(6 * kRate, [&](unsigned int frame) {
        if (frame > 0)
            seen.push_back({frame, e.s.getSamplerate(h), e.s.getPreservePitch(h)});
    });
    auto saw = [&](float aRate, bool aOn) {
        for (const Seen &x : seen)
            if (std::fabs(x.mRate - aRate) < 1 && x.mOn == aOn)
                return true;
        return false;
    };
    EXPECT(saw(22050, true), "22050 Hz mono: on");
    EXPECT(saw(96000, true), "96 kHz, 8 channels: on");
    EXPECT(saw(300000, false) && !saw(300000, true), "300 kHz: no effect");
    EXPECT(saw(16000, true), "16 kHz stereo: on again");
    // The tone of 300 Hz keeps its pitch where the stretch plays it, and the
    // resampler raises it by the speed at 300 kHz. Measured in the blocks the
    // voice had the format before and after, past the first two.
    auto pitchIn = [&](float aRate) {
        size_t from = 0, to = 0;
        int blocks = 0;
        for (size_t i = 1; i < seen.size(); i++)
            if (std::fabs(seen[i].mRate - aRate) < 1 && std::fabs(seen[i - 1].mRate - aRate) < 1)
            {
                if (++blocks == 3)
                    from = seen[i - 1].mFrame;
                to = seen[i - 1].mFrame;
            }
        return blocks > 6 ? frequency(out, from, to) : 0.0;
    };
    for (float rate : {22050.f, 96000.f, 300000.f, 16000.f})
    {
        const double want = rate == 300000.f ? 450 : 300;
        const double measured = pitchIn(rate);
        EXPECT(std::fabs(measured / want - 1) < 0.03, "%.0f Hz: %.1f Hz, want %.0f", rate, measured, want);
    }
    // The voice gives at most 0.4 a channel, which no downmix raises to the
    // clip level: there, garbage, an infinite value and, on x86, NaN too
    // would come out as 0.95 exactly.
    bool finite = true;
    float most = 0;
    for (float v : out)
    {
        finite = finite && std::isfinite(v);
        most = std::max(most, std::fabs(v));
    }
    EXPECT(finite && most < 0.9f, "the output stays finite and under the clip level: up to %.3f",
           (double)most);
    EXPECT(e.s.isValidVoiceHandle(h), "the voice plays on");

    // A format not supported from the start: the resampler applies the
    // speed, as without the switch.
    {
        Engine e2;
        Auto tooHigh(44100, 0, {{1, 250000, 1}});
        const SoLoud::handle hx = start(e2.s, tooHigh, true, 1.5f);
        const std::vector<float> out2 = e2.render(kRate / 2);
        EXPECT(!e2.s.getPreservePitch(hx), "unsupported from the start: no effect");
        const double measured = frequency(out2, kRate / 8, kRate / 2);
        EXPECT(std::fabs(measured / 450 - 1) < 0.03, "unsupported from the start: %.1f Hz, want 450",
               measured);
    }
}

void testOnset()
{
    // The format comes in the third read, in the middle of a block of the
    // mixer: the stretch takes the speed over from the resampler there, and
    // the rest of the block is resampled at the new rate.
    for (float speed : {0.7f, 1.5f, 2.5f})
    {
        Engine e;
        Auto source(44100, 0, {{2, 22050, 1}});
        start(e.s, source, true, speed);
        const std::vector<float> out = e.render(8 * kBlock);
        size_t first = 0;
        while (first < out.size() && std::fabs(out[first]) < 1e-6f)
            first++;
        const double measured = frequency(out, first, first + 1000);
        EXPECT(std::fabs(measured / 300 - 1) < 0.03, "speed %.1f: %.1f Hz from the first frame, want 300",
               speed, measured);
    }
}

void testAlloc()
{
    Engine e;
    Sound sound(TONE, 44100, 2, 10.0);
    // At 0.6x a block of the mixer takes about 0.55 reads at 44.1 kHz and
    // 0.28 at 22050 Hz: 96 kHz with 8 channels comes around block 75.
    Auto source(44100, 2, {{0, 44100, 2}, {20, 22050, 1}, {30, 96000, 8}});
    const SoLoud::handle h = start(e.s, sound, true, 1.7f);
    const SoLoud::handle ha = start(e.s, source, true, 0.6f);
    e.render(4 * kBlock);
    gAllocations.store(0);
    e.mCountMix = true;
    e.render(100 * kBlock, [&](unsigned int frame) {
        if (frame == 50 * kBlock)
        {
            // Speed, switch and seek between two blocks: the stretch the
            // voice has is used again.
            e.s.setRelativePlaySpeed(h, 0.4f);
            e.s.setPreservePitch(h, false);
            e.s.setPreservePitch(h, true);
            e.s.seek(h, 1.0);
        }
    });
    e.mCountMix = false;
    EXPECT(gAllocations.load() == 0, "%ld allocations while mixing", gAllocations.load());
    EXPECT(e.s.getPreservePitch(h) && e.s.getPreservePitch(ha), "both stretch");
    EXPECT(std::fabs(e.s.getSamplerate(ha) - 96000) < 1,
           "the source did not reach 96 kHz with 8 channels: %.0f Hz", (double)e.s.getSamplerate(ha));
}

// The frames a rewrite of the ring crossfades (RETRO_REWRITE_CROSSFADE_FRAMES).
constexpr size_t kCrossfade = 32;

// An engine with the render-ahead ring, driven by hand as the device would:
// 4096 frames mixed ahead, in quanta of 1024.
struct Ring
{
    SoLoud::Soloud s;
    Ring()
    {
        s.setRenderAheadConfig(512, 4096);
        s.init(0, SoLoud::Soloud::NULLDRIVER, kRate, 1024, 2);
    }
    ~Ring() { s.deinit(); }
    void topUp() { s.renderRingTopUp_internal(); }
    // What the device reads next, interleaved stereo.
    std::vector<float> read(unsigned int aFrames)
    {
        std::vector<float> out(2 * (size_t)aFrames);
        s.mRenderRing.read(out.data(), aFrames);
        return out;
    }
    unsigned int available() { return s.mRenderRing.availableToRead(); }
};

// With the render-ahead ring, an event placed at the playhead rolls the mix
// back to a checkpoint and mixes the window again. A voice that stretches is
// put back there with its stretch, and the window comes out the same. The
// rig gets, after every read of the device, an inaudible play() that rolls
// back and changes nothing; the reference does not. Both get the same other
// calls: births, speed changes and fades, pauses, a stop, the switch, a voice
// that ends, all of them themselves placed at the playhead.
void testRing()
{
    Ring ref, rig;
    Ring *rings[2] = {&ref, &rig};
    Sound a(NOISE, 44100, 2, 20.0), b(TONE, 22050, 1, 20.0, 300), c(TONE, 48000, 2, 20.0, 200);
    Sound shortSound(NOISE, 48000, 1, 0.4), later(TONE, 32000, 1, 20.0, 250);
    Sound plain(TONE, 44100, 1, 20.0, 330), silent(NOISE, 48000, 1, 2.0);
    for (Sound *x : {&a, &b, &c, &shortSound, &later, &plain, &silent})
        x->mRestorable = true;
    SoLoud::EchoFilter echo;
    echo.setParams(0.03f, 0.5f);
    c.setFilter(0, &echo);

    SoLoud::handle ha[2], hb[2], hc[2], hs[2], hl[2] = {0, 0}, hp[2];
    for (int r = 0; r < 2; r++)
    {
        SoLoud::Soloud &s = rings[r]->s;
        ha[r] = start(s, a, true, 1.5f);
        hb[r] = start(s, b, true, 0.6f);
        hc[r] = start(s, c, true, 2.2f);
        hs[r] = start(s, shortSound, true, 0.8f);
        hp[r] = start(s, plain, false, 1.3f);
    }
    int rounds = 0, rolledBack = 0, differ = 0, heardDiffer = 0, firstDiffer = -1;
    long allocations = -1;
    for (int round = 0; round < 60; round++)
    {
        for (int r = 0; r < 2; r++)
        {
            SoLoud::Soloud &s = rings[r]->s;
            switch (round)
            {
            case 3: s.fadeRelativePlaySpeed(ha[r], 0.7f, 0.15); break;
            case 6: hl[r] = start(s, later, true, 1.7f); break;
            case 9: s.setRelativePlaySpeed(hb[r], 1.9f); break;
            case 12: s.setPause(hc[r], true); break;
            case 14: s.setPause(hc[r], false); break;
            case 17: s.stop(hb[r]); break;
            case 20: s.setPreservePitch(ha[r], false); break;
            case 24: s.setPreservePitch(ha[r], true); break;
            case 27: s.oscillateRelativePlaySpeed(hl[r], 0.5f, 2.5f, 0.3); break;
            case 31: s.setRelativePlaySpeed(hc[r], 0.45f); break;
            default: break;
            }
        }
        // Steady rounds: the checkpoints refill the snapshots they have.
        const bool count = round >= 40;
        if (count)
            gCountAllocations.store(true);
        ref.topUp();
        rig.topUp();
        if (count)
            gCountAllocations.store(false);
        // Mixed from the state the re-mix of the round before left.
        const unsigned int heard = 300 + (unsigned int)(round * 389) % 2600;
        if (ref.read(heard) != rig.read(heard))
        {
            heardDiffer++;
            if (firstDiffer < 0)
                firstDiffer = round;
        }
        // Placed at the playhead, the voice has played what the ring holds
        // after it by the time play() returns, unless the rollback was
        // refused.
        const SoLoud::handle h = rig.s.play(silent, 0.0f);
        if (rig.s.getStreamTime(h) > 0)
            rolledBack++;
        rig.s.stop(h);
        rounds++;
        // A rewrite that starts inside a quantum crossfades the frames the
        // ring held into the new ones: the same samples, weighed by gains
        // that may not add up to one exactly.
        const unsigned int rest = ref.available();
        bool same = rest == rig.available();
        const std::vector<float> want = ref.read(rest), got = rig.read(rest);
        for (size_t i = 0; i < want.size() && same; i++)
            same = i < 2 * kCrossfade ? std::fabs(want[i] - got[i]) <= 1e-6f
                                      : want[i] == got[i];
        if (!same)
        {
            differ++;
            if (firstDiffer < 0)
                firstDiffer = round;
        }
        if (round == 40)
            gAllocations.store(0);
    }
    allocations = gAllocations.load();
    EXPECT(differ == 0, "%d of %d windows mixed again differ from the reference, first in round %d",
           differ, rounds, firstDiffer);
    EXPECT(heardDiffer == 0, "in %d of %d rounds the frames heard before the rollback differ, "
           "first in round %d", heardDiffer, rounds, firstDiffer);
    EXPECT(rolledBack >= rounds * 3 / 4, "only %d of %d inaudible plays rolled back", rolledBack,
           rounds);
    EXPECT(rig.s.getPreservePitch(ha[1]) && rig.s.getPreservePitch(hc[1]) &&
               rig.s.getPreservePitch(hl[1]),
           "the switch is off on a voice that stretches");
    EXPECT(!rig.s.isValidVoiceHandle(hs[1]), "the short sound has not ended");
    EXPECT(allocations == 0, "%ld allocations in the steady rounds", allocations);
    std::printf("  %d of %d rounds rolled back\n", rolledBack, rounds);
}

// A change placed at the playhead while the ring holds frames after it rolls
// the mix back to the checkpoint there and mixes again with the change: the
// same samples as when the change is made with nothing ahead. The stretch is
// put back as it was at the playhead, and the speed reaches it, not the
// resampler. Both rings mix and play the same; before each change, `retro`
// mixes ahead, and `now` does not. A resume is placed at the write head
// (Soloud::setPause()): both make it with nothing ahead.
void testRetro()
{
    Ring now, retro;
    Ring *rings[2] = {&now, &retro};
    Sound a(NOISE, 44100, 2, 20.0), b(TONE, 22050, 1, 20.0, 300), c(TONE, 48000, 1, 20.0, 200);
    for (Sound *x : {&a, &b, &c})
        x->mRestorable = true;
    SoLoud::handle ha[2], hb[2], hc[2];
    for (int r = 0; r < 2; r++)
    {
        SoLoud::Soloud &s = rings[r]->s;
        ha[r] = start(s, a, true, 1.5f);
        hb[r] = start(s, b, true, 0.6f);
        hc[r] = start(s, c, true, 2.2f);
    }
    const char *names[] = {"", "", "a speed change", "", "a speed fade", "", "a pause", "",
                           "", "", "a stop", "", "a speed oscillation", ""};
    int changes = 0, differ = 0;
    for (int round = 0; round < 14; round++)
    {
        now.topUp();
        retro.topUp();
        const unsigned int n = now.available();
        EXPECT(n == retro.available() && now.read(n) == retro.read(n),
               "round %d: the rings play differently before the change", round);
        if (round == 8)
            for (int r = 0; r < 2; r++)
                rings[r]->s.setPause(hc[r], false);
        if (names[round][0] == 0)
            continue;
        // Here the playhead is a checkpoint of both: `retro` mixes ahead.
        retro.topUp();
        for (int r = 0; r < 2; r++)
        {
            SoLoud::Soloud &s = rings[r]->s;
            switch (round)
            {
            case 2: s.setRelativePlaySpeed(hb[r], 1.8f); break;
            case 4: s.fadeRelativePlaySpeed(ha[r], 0.7f, 0.05); break;
            case 6: s.setPause(hc[r], true); break;
            case 10: s.stop(hb[r]); break;
            case 12: s.oscillateRelativePlaySpeed(hc[r], 0.5f, 2.0f, 0.04); break;
            default: break;
            }
        }
        now.topUp();
        const unsigned int m = now.available();
        changes++;
        const bool same = m == retro.available() && now.read(m) == retro.read(m);
        differ += !same;
        EXPECT(same, "%s placed at the playhead differs from the same change made with nothing ahead",
               names[round]);
    }
    EXPECT(changes == 5 && differ == 0, "%d of %d changes differ", differ, changes);
    EXPECT(retro.s.getPreservePitch(ha[1]) && retro.s.getPreservePitch(hc[1]),
           "the switch is off on a voice that stretches");
}

// The checkpoints reuse a snapshot left by a voice that has ended only when
// it has room for all a stretch can hold in its format. One taken at speed 1,
// when the stretch holds nothing, would be too small once the speed changes:
// every checkpoint would then allocate a new one, in the audio thread.
void testSpares()
{
    Ring ring;
    SoLoud::Soloud &s = ring.s;
    Sound small(TONE, 16000, 1, 0.5, 300), big(TONE, 48000, 2, 20.0, 220);
    small.mRestorable = true;
    big.mRestorable = true;
    const SoLoud::handle hs = start(s, small, true, 1.5f);
    // Until the small sound has ended and its snapshots are spares.
    for (int i = 0; i < 40; i++)
    {
        ring.topUp();
        ring.read(1024);
    }
    EXPECT(!s.isValidVoiceHandle(hs), "the small sound has not ended");
    // The big voice takes its snapshots at speed 1, holding nothing.
    const SoLoud::handle h = start(s, big, true, 1.0f);
    for (int i = 0; i < 20; i++)
    {
        ring.topUp();
        ring.read(1024);
    }
    s.setRelativePlaySpeed(h, 1.5f);
    gAllocations.store(0);
    for (int i = 0; i < 20; i++)
    {
        gCountAllocations.store(true);
        ring.topUp();
        gCountAllocations.store(false);
        ring.read(1024);
    }
    const long allocations = gAllocations.load();
    EXPECT(allocations == 0, "%ld allocations after a speed change", allocations);
    EXPECT(s.getPreservePitch(h), "the switch is off");
}

// The voices of a group get the switch one at a time, as each allocates its
// stretch with the audio mutex released, and the group may change meanwhile.
// A voice that ends during its allocation leaves the group: the voices after
// it still get the switch, and the stretch made for it is freed.
struct GroupRace
{
    SoLoud::Soloud *mSoloud;
    SoLoud::handle mVoice;
    SoLoud::handle mGroup;
};

void endVoiceAndTrimGroup(void *aArg)
{
    GroupRace *race = static_cast<GroupRace *>(aArg);
    race->mSoloud->stop(race->mVoice);
    // Trims the group of the voices that have ended.
    (void)race->mSoloud->isVoiceGroupEmpty(race->mGroup);
}

void testGroup()
{
    Engine e;
    Sound sound(TONE, 48000, 2, 5.0);
    SoLoud::handle v[3];
    for (SoLoud::handle &h : v)
        h = e.s.play(sound, 1, 0, true);
    const SoLoud::handle g = e.s.createVoiceGroup();
    for (SoLoud::handle h : v)
        e.s.addVoiceToGroup(g, h);
    GroupRace race = {&e.s, v[0], g};
    gOnLargeAllocationArg = &race;
    gOnLargeAllocation = endVoiceAndTrimGroup;
    const SoLoud::result r = e.s.setPreservePitch(g, true);
    const bool hooked = gOnLargeAllocation == nullptr;
    gOnLargeAllocation = nullptr;
    EXPECT(hooked && !e.s.isValidVoiceHandle(v[0]), "the first voice did not end meanwhile");
    EXPECT(r == SoLoud::SO_NO_ERROR, "the group: result %d", (int)r);
    EXPECT(e.s.getPreservePitch(v[1]) && e.s.getPreservePitch(v[2]),
           "a voice after the one that ended did not get the switch: %d %d",
           (int)e.s.getPreservePitch(v[1]), (int)e.s.getPreservePitch(v[2]));
    EXPECT(e.s.setPreservePitch(0, true) == SoLoud::INVALID_PARAMETER, "handle 0 accepted");
    e.s.destroyVoiceGroup(g);
}

struct Case { const char *mName; void (*mRun)(); };
const Case kCases[] = {
    {"api", testApi}, {"group", testGroup}, {"same", testSame}, {"duration", testDuration},
    {"pitch", testPitch}, {"doppler", testDoppler}, {"position", testPosition},
    {"seek", testSeek}, {"loop", testLoop}, {"end", testEnd},
    {"starved", testStarved}, {"starved-tail", testStarvedTail},
    {"stop", testStop}, {"switch", testSwitch},
    {"format", testFormat}, {"onset", testOnset}, {"alloc", testAlloc},
    {"ring", testRing}, {"retro", testRetro}, {"spares", testSpares},
};

}  // namespace

int main(int argc, char **argv)
{
    const char *only = nullptr;
    for (int i = 1; i < argc; i++)
    {
        if (std::strcmp(argv[i], "--strict") == 0)
            gStrict = true;
        else
            only = argv[i];
    }
    bool ran = false;
    for (const Case &c : kCases)
    {
        if (only != nullptr && std::strcmp(only, c.mName) != 0)
            continue;
        ran = true;
        std::printf("%s\n", c.mName);
        std::fflush(stdout);
        c.mRun();
    }
    if (!ran)
    {
        std::fprintf(stderr, "unknown case %s\n", only);
        return 2;
    }
    std::printf("\n%d assertions, %d failures", gAssertions, gFailures);
    if (gKnownBugs > 0)
        std::printf(" (%d KNOWN BUG)", gKnownBugs);
    std::printf("\n");
    return gFailures == 0 ? 0 : 1;
}
