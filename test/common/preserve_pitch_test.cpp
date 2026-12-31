// Standalone tests for the speed change that keeps the pitch
// (Soloud::setPreservePitch(), flutter_soloud local patch "time stretch"):
// the relative play speed of a voice goes through its time stretch
// (src/soloud/src/core/soloud_timestretch.cpp) instead of the resampler.
// Each case runs with the speech algorithm, then with the music one
// (soloud_musicstretch.cpp), where it checks what that one promises.
//
// Cases:
//   api       what the switch does on every kind of voice, its result, and
//             the change of algorithm while it is on; a source that takes
//             its format from its data counts the one its data has, before
//             its voice reads it
//   group     every voice of a group gets it, also when the group changes
//             during the call
//   same      at speed 1 the voice gives the same samples as without it
//   duration  a sound lasts its length divided by the speed
//   pitch     the pitch stays, at any speed; without the switch it moves
//   doppler   the Doppler effect still changes the pitch
//   position  the position advances as without the switch, and with the
//             music mode by the first output latency at speed 1
//   heard     (music only) the position follows what is heard: at its
//             speed, after a change of speed, switched off and on again
//   steady    the position never goes back, nor before where the sound
//             starts, in passes of the mixer that do not line up with its
//             blocks, also with a source that sets it as it reads, a change
//             of speed made in the mixer, and through a bus
//   dropped   (music only) the rest of a block the mixer throws away takes
//             what the stretch was to move the position by for it along,
//             and a seek what waits to come off the position too
//   carry     (music only) through a bus, the position holds while what
//             the stretch moves it by waits to come off, which comes off
//             what follows first
//   recount   (music only) a change of speed counts again the frames not
//             played yet, in the buses too, also through a bus in a bus,
//             but none of a voice not mixed yet, still waiting out its
//             delay or paused before what the buses have left, nor from
//             before its delay ended; also for a voice or a bus inaudible
//             and ticking, and for a voice moved to another bus, whose
//             output the bus it left still plays
//   drift     the position is on what is heard after many changes of speed,
//             and after the switch has gone off and on again many times
//   seek      no audio from before a seek after it
//   loop      a loop without gaps, whose position does not drift from what
//             is heard with the wraps; a loop fade still takes the click out
//             of the wraps
//   end       the voice gives all the stretch holds, then ends, also while
//             inaudible
//   starved   a source without data plays what the stretch holds, then
//             pauses without a click
//   starved-tail  and it fades after the end of what the stretch gives, also
//             at a low rate and when switched off just before
//   stop      a scheduled stop at the same sample as without the switch
//   switch    turned on and off while it plays, without clicks, and from
//             one algorithm to the other
//   format    a source that takes its format from its data, which changes;
//             the music mode makes its MusicStretch once the format is
//             known, and stretches the other formats with the speech
//             algorithm
//   onset     such a source keeps its pitch from the first frame it gives,
//             in the middle of a block of the mixer; with data decoded
//             before the voice reads it, the music mode has a MusicStretch
//             for its format
//   data-gone such a source whose data under 8 kHz is gone, as after a
//             reset of a stream: the switch is on again, and set again is
//             taken; with new data at 44.1 kHz it is on before the voice
//             reads it, and keeps the pitch
//   alloc     the mixer does not allocate for the stretch
//   ring      with the render-ahead ring, a rollback puts every stretch back
//             as it was: the window mixed again is the same, sample for
//             sample, also across births, speed changes, pauses and a stop
//             placed at the playhead; the checkpoints do not allocate once
//             they have their snapshots
//   retro     speed changes, a speed fade, a pause and a stop placed at
//             the playhead while the ring holds frames after it: the same
//             samples as when made with nothing ahead
//   retrobus  speed changes placed at the playhead of voices played
//             through a bus, delayed: the same positions as when made with
//             nothing ahead (where the output of each is in the stream of
//             the bus, and what waits to come off its position)
//   retromoved  and of a voice moved to another bus: from what the bus it
//             left still plays
//   spares    the checkpoints do not give a stretch a spare snapshot too
//             small for it, which a speed change would make them replace
//   spares-many  (music only) the checkpoints do not allocate snapshots of
//             MusicStretches: voices switched on in the same window, alone
//             or as a group, of two formats, or back to the music algorithm
//   install   (music only) a MusicStretch given to a voice that stretched
//             with the speech algorithm in the music mode: no checkpoint
//             that holds the voice as it was can be restored
//   spares-race  (music only) two voices of a format switched on at the same
//             time, from two threads: the spares get the snapshots of both
//   spares-free  (music only) the spares no voice needs are freed by the next
//             call: of a format no voice has any more, also past 16 formats,
//             and beyond what the voices of a format need, which keep those
//             they have; a voice that starts while voices of its format that
//             have ended still hold their snapshots gets its own; a voice
//             whose snapshots would not fit in the spares, all formats
//             together, gets no MusicStretch
//   birth     a play asked for a voice that keeps its pitch
//             (PreservePitchRequest), each play of the engine, with the
//             render-ahead ring and without: it keeps its pitch from its
//             first frame; with the ring the record of its birth has its
//             stretch, and a play at the playhead after it rolls back; one
//             played paused has its stretch before it is unpaused
//   birth-retro  with the ring, such a voice started at the playhead starts
//             at the same frame as without the request, also in 3D, and the
//             record of its birth has its stretch
//   birth-unlocked  the play makes the stretch, and with the ring the
//             snapshots of its MusicStretch, with the audio mutex released
//   birth-spares  (music only) with the ring, it brings the snapshots its
//             checkpoints need: its birth can be replayed, and the mix
//             allocates nothing
//   birth-spares-race  (music only) and counts them again as it is inserted:
//             a call for another voice of the format made meanwhile changes
//             what the spares lack
//   birth-room  (music only) a voice whose snapshots would not fit in the
//             spares is not made (OUT_OF_MEMORY), and leaves nothing behind;
//             the same request makes one once there is room; one whose
//             snapshots just fit is made
//   birth-room-race  (music only) and the room is counted again as the voice
//             is inserted: a call for a voice of another format made
//             meanwhile takes it
//   birth-free  (music only) the play frees the snapshots no voice needs
//             before it counts the room, as setPreservePitch() does, and
//             keeps those its own voice needs
//   birth-oom  each allocation of the play failing in turn: a voice that
//             keeps its pitch, with the algorithm asked for and with the
//             ring all the snapshots it needs, or none (OUT_OF_MEMORY) and
//             nothing left behind; no exception leaves the play
//   birth-unsupported  a voice that cannot keep its pitch (a source that
//             writes into the mix, 4 kHz, a source whose data has come at
//             4 kHz) is made, without a stretch (NOT_IMPLEMENTED)
//   birth-data-changed  (music only) the data of a source that takes its
//             format from its data comes at 4 kHz while the play makes the
//             stretch: the voice is made without it (NOT_IMPLEMENTED), and
//             the spares get nothing for it
//   birth-changed  (music only) a sound whose format changes while the play
//             makes the stretch: the voice is made without it
//             (NOT_IMPLEMENTED), and nothing is left behind
//   birth-killed  a 3D voice stopped as it is made, inaudible, leaves
//             nothing behind
//   birth-invalid  a mode the stretch has not makes no voice
//             (INVALID_PARAMETER), and stops no other; it is refused before
//             a repetition the sound refuses
//   birth-pending  a source that takes its format from its data, before
//             its data (with no format, or one its data does not have): it
//             keeps its pitch once its data comes
//   birth-repeat  a voice that repeats keeps its pitch from its first pass,
//             and its passes start on time, with the ring and without
//   birth-bus  the plays of a bus pass the request on
//
// The first output frame of a voice is always silent: the resampler starts
// from the block before the first one, which is empty.
//
// Device: none (SoLoud's null driver, mixed by hand). Assets: none.
//
//   ./test/common/preserve_pitch_test.sh [--asan] [--strict] [--speech|--music] [case]
//
// --strict makes the checks marked KNOWN BUG fail the run. --speech or
// --music runs the cases with that algorithm only.

#include "device_lifecycle_test_hooks.h"
#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"
#include "soloud_echofilter.h"
#include "soloud_musicstretch.h"
#include "soloud_repeat.h"
#include "soloud_timestretch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

// ---- Allocation counter ----------------------------------------------------

namespace {
// While set, the allocations of the thread that set it are counted (the
// mix runs on the thread of the test): those of other threads of the
// process are not the mix's (on an iPhone, UIKit's on the main thread of
// the app that runs the test). Set with countAllocations().
std::atomic<bool> gCountAllocations(false);
std::atomic<std::thread::id> gCountThread;
std::atomic<long> gAllocations(0);
// Called once, from the next allocation of kHookSize bytes or more: a time
// stretch allocates its buffers with the audio mutex released.
void (*gOnLargeAllocation)(void *) = nullptr;
void *gOnLargeAllocationArg = nullptr;
constexpr std::size_t kHookSize = 4096;

// While an engine is watched (watchLargeAllocations()), the allocations of
// kHookSize bytes or more of the thread that watches it are counted, and
// those of them made while the engine holds its audio mutex
// (Soloud::mInsideAudioThreadMutex, set in every build): a play makes the
// time stretch of a voice born with its pitch kept, and the snapshots of
// its MusicStretch, with the mutex released. With the null driver no other
// thread takes it.
std::atomic<SoLoud::Soloud *> gWatched(nullptr);
std::atomic<std::thread::id> gWatchThread;
std::atomic<long> gLargeAllocations(0);
std::atomic<long> gLargeUnderMutex(0);

// While armed (failLargeAllocation()), the allocation of kHookSize bytes or
// more number gFailAt of the thread that armed it fails, counted from 0:
// operator new throws std::bad_alloc, its nothrow form returns nullptr.
std::atomic<long> gFailAt(-1);
std::atomic<std::thread::id> gFailThread;
std::atomic<long> gLargeSeen(0);
std::atomic<std::size_t> gFailedSize(0);

// Whether the allocation is to fail.
bool onAllocation(std::size_t aSize)
{
    if (gCountAllocations.load(std::memory_order_relaxed) &&
        gCountThread.load(std::memory_order_relaxed) == std::this_thread::get_id())
        gAllocations.fetch_add(1, std::memory_order_relaxed);
    if (aSize < kHookSize)
        return false;
    if (gOnLargeAllocation != nullptr)
    {
        void (*hook)(void *) = gOnLargeAllocation;
        gOnLargeAllocation = nullptr;
        hook(gOnLargeAllocationArg);
    }
    SoLoud::Soloud *watched = gWatched.load(std::memory_order_relaxed);
    if (watched != nullptr && gWatchThread.load(std::memory_order_relaxed) == std::this_thread::get_id())
    {
        gLargeAllocations.fetch_add(1, std::memory_order_relaxed);
        if (watched->mInsideAudioThreadMutex)
            gLargeUnderMutex.fetch_add(1, std::memory_order_relaxed);
    }
    const long failAt = gFailAt.load(std::memory_order_relaxed);
    if (failAt >= 0 && gFailThread.load(std::memory_order_relaxed) == std::this_thread::get_id() &&
        gLargeSeen.fetch_add(1, std::memory_order_relaxed) == failAt)
    {
        gFailedSize.store(aSize, std::memory_order_relaxed);
        return true;
    }
    return false;
}

// Starts counting the large allocations of the calling thread, and those
// made while aSoloud holds its audio mutex, none so far; nullptr stops.
void watchLargeAllocations(SoLoud::Soloud *aSoloud)
{
    gWatched.store(nullptr, std::memory_order_relaxed);
    gWatchThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    gLargeAllocations.store(0, std::memory_order_relaxed);
    gLargeUnderMutex.store(0, std::memory_order_relaxed);
    gWatched.store(aSoloud, std::memory_order_relaxed);
}

// Makes the large allocation number aAt of the calling thread fail,
// counted from now; -1 makes none fail.
void failLargeAllocation(long aAt)
{
    gFailAt.store(-1, std::memory_order_relaxed);
    gFailThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    gLargeSeen.store(0, std::memory_order_relaxed);
    gFailedSize.store(0, std::memory_order_relaxed);
    gFailAt.store(aAt, std::memory_order_relaxed);
}

void countAllocations(bool aOn)
{
    if (aOn)
        gCountThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    gCountAllocations.store(aOn, std::memory_order_relaxed);
}

// While set, the blocks of kHookSize bytes or more that any thread allocates
// are kept until they are deleted (trackLargeBlocks()): what an operation
// leaves behind, a time stretch or the snapshots of a MusicStretch.
std::atomic<bool> gTrackLarge(false);
std::mutex gLargeMutex;
constexpr std::size_t kMaxLarge = 4096;
void *gLarge[kMaxLarge];
std::size_t gLargeCount = 0;
bool gLargeOverflow = false;

void trackLarge(void *p, std::size_t aSize)
{
    if (p == nullptr || aSize < kHookSize || !gTrackLarge.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(gLargeMutex);
    if (gLargeCount < kMaxLarge)
        gLarge[gLargeCount++] = p;
    else
        gLargeOverflow = true;
}

void untrackLarge(void *p)
{
    if (p == nullptr || !gTrackLarge.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(gLargeMutex);
    for (std::size_t i = 0; i < gLargeCount; i++)
        if (gLarge[i] == p)
        {
            gLarge[i] = gLarge[--gLargeCount];
            return;
        }
}

// Starts keeping them, none so far, or stops.
void trackLargeBlocks(bool aOn)
{
    std::lock_guard<std::mutex> lock(gLargeMutex);
    if (aOn)
    {
        gLargeCount = 0;
        gLargeOverflow = false;
    }
    gTrackLarge.store(aOn, std::memory_order_relaxed);
}

// Those allocated since trackLargeBlocks(true) and not deleted.
std::size_t liveLargeBlocks()
{
    std::lock_guard<std::mutex> lock(gLargeMutex);
    return gLargeOverflow ? ~(std::size_t)0 : gLargeCount;
}
}

void *operator new(std::size_t aSize)
{
    if (onAllocation(aSize))
        throw std::bad_alloc();
    void *p = std::malloc(aSize ? aSize : 1);
    if (p == nullptr)
        throw std::bad_alloc();
    trackLarge(p, aSize);
    return p;
}
void *operator new[](std::size_t aSize) { return operator new(aSize); }
void *operator new(std::size_t aSize, const std::nothrow_t &) noexcept
{
    if (onAllocation(aSize))
        return nullptr;
    void *p = std::malloc(aSize ? aSize : 1);
    trackLarge(p, aSize);
    return p;
}
void *operator new[](std::size_t aSize, const std::nothrow_t &t) noexcept { return operator new(aSize, t); }
void operator delete(void *p) noexcept
{
    untrackLarge(p);
    std::free(p);
}
void operator delete[](void *p) noexcept { operator delete(p); }
void operator delete(void *p, std::size_t) noexcept { operator delete(p); }
void operator delete[](void *p, std::size_t) noexcept { operator delete(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { operator delete(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { operator delete(p); }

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

// The algorithm the cases turn on: main() runs each case with both.
unsigned int gMode = SoLoud::TimeStretch::SPEECH;
bool music() { return gMode == SoLoud::TimeStretch::MUSIC; }

// The output latency of the music algorithm at aRate, in source frames: a
// piece plays that many first frames at speed 1 (see MusicStretch).
double musicLatency(float aRate)
{
    SoLoud::MusicStretch m;
    return m.init(aRate, 1, false) == SoLoud::SO_NO_ERROR ? m.getOutputLatency() : 0;
}

// The most the music algorithm reads of its source ahead of what is heard,
// in seconds of the source at aRate: its input latency, its output latency
// at the speed, the 5 ms it keeps back to fade an end, the rest of a read of
// the source, and at the speed the output it holds and what the mixer holds
// of it.
double musicLead(float aRate, double aSpeed)
{
    SoLoud::MusicStretch m;
    if (m.init(aRate, 1, false) != SoLoud::SO_NO_ERROR)
        return 0;
    const double fade = std::min(std::max(std::lround(aRate * 0.005), 1L), (long)SoLoud::MusicStretch::BLOCK);
    return (m.getInputLatency() + aSpeed * m.getOutputLatency() + fade + SoLoud::MusicStretch::BLOCK - 1 +
            aSpeed * (SoLoud::MusicStretch::CHUNK_FRAMES + SAMPLE_GRANULARITY)) /
        aRate;
}

// The frames a piece of aFrames source frames lasts at aSpeed: its length
// divided by the speed, and with the music algorithm its first output
// latency at speed 1.
double pieceFrames(double aFrames, double aSpeed, float aRate)
{
    if (!music())
        return aFrames / aSpeed;
    const double l = musicLatency(aRate);
    return aFrames <= l ? aFrames : l + (aFrames - l) / aSpeed;
}

// The seconds of a source at aRate heard aSeconds after a piece started at
// aSpeed: the time times the speed, and with the music algorithm its first
// output latency at speed 1.
double heardSeconds(double aSeconds, double aSpeed, float aRate)
{
    if (!music())
        return aSeconds * aSpeed;
    const double l = musicLatency(aRate) / aRate;
    return aSeconds <= l ? aSeconds : l + (aSeconds - l) * aSpeed;
}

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

enum Kind { NOISE, TONE, MARKED, BURSTS, RAMP };

// A sound in memory, like a Wav: its frame i of channel c comes from
// sample(). MARKED is a tone over +0.5 before mMark and over -0.5 after it.
// BURSTS is silence with a burst every mFrequency seconds, half of that
// after the start: 2 ms of a 3 kHz tone under a Hann window. RAMP tells its
// frames apart: the first channel goes from 0 to the constant level of the
// second one over the sound.
struct Sound;

// What a checkpoint saves of a sound in memory: where it reads.
const char kOffsetSnapshotKind = 0;
struct OffsetSnapshot : SoLoud::SourceStateSnapshot
{
    OffsetSnapshot() { mKind = &kOffsetSnapshotKind; }
    unsigned int mOffset = 0;
};

// The instances of every Sound not deleted yet: a play that makes no voice
// deletes the one it made.
std::atomic<int> gSoundInstances(0);

struct SoundInstance : SoLoud::AudioSourceInstance
{
    explicit SoundInstance(const Sound &aSound);
    ~SoundInstance() override;
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride) override;
    bool hasEnded() override;
    // Every aEvery seconds at the speed it has, as a Wav
    // (WavInstance::setRepeat()).
    SoLoud::result setRepeat(SoLoud::time aEvery) override;
    // Restorable when the sound says so, as a Wav: the render-ahead ring can
    // then roll the voice back. Not while it repeats.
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
    // To the frame, as a Wav seeks (the generic seek reads on from where
    // the source is by the difference to mStreamPosition, which a source
    // that sets it does not keep).
    SoLoud::result seek(double aSeconds, float *aScratch, unsigned int aScratchSize) override;
    const Sound &mSound;
    unsigned int mOffset = 0;
    SoLoud::RepeatTimeline mRepeat;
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
    SoLoud::AudioSourceInstance *createInstance() override
    {
        mInstances++;
        return new SoundInstance(*this);
    }
    // A repetition every aEvery seconds at aSpeed, as a Wav
    // (Wav::checkRepeat()).
    SoLoud::result checkRepeat(SoLoud::time aEvery, float aSpeed) override
    {
        return SoLoud::RepeatTimeline::periodFrames(aEvery, mBaseSamplerate, aSpeed, mFrames) > 0
            ? SoLoud::SO_NO_ERROR
            : SoLoud::INVALID_PARAMETER;
    }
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
        case BURSTS:
        {
            const unsigned int every = burstEvery();
            const unsigned int i = (aFrame + every - every / 2) % every;
            const unsigned int n = (unsigned int)mBaseSamplerate / 500;
            if (i >= n)
                return 0;
            const double w = 0.5 - 0.5 * std::cos(2 * kPi * (i + 0.5) / n);
            return (float)(0.8 * w * std::sin(2 * kPi * 3000.0 * i / mBaseSamplerate));
        }
        case RAMP:
            return aChannel == 0 ? (float)(0.5 * aFrame / mFrames) : 0.5f;
        }
        return 0;
    }
    // BURSTS: the frames from one burst to the next.
    unsigned int burstEvery() const { return (unsigned int)std::lround(mFrequency * mBaseSamplerate); }
    Kind mKind;
    unsigned int mFrames;
    double mFrequency;
    unsigned int mMark;
    bool mRestorable = false;
    // Sets the position to 0 at each read, as a buffer stream that does not
    // keep its data (BufferingType.released), and counts those reads.
    bool mSetsPosition = false;
    mutable unsigned int mSets = 0;
    // The instances made.
    int mInstances = 0;
};

SoundInstance::SoundInstance(const Sound &aSound) : mSound(aSound) { gSoundInstances++; }

SoundInstance::~SoundInstance() { gSoundInstances--; }

SoLoud::result SoundInstance::setRepeat(SoLoud::time aEvery)
{
    const double period = SoLoud::RepeatTimeline::periodFrames(
        aEvery, mBaseSamplerate, mSetRelativePlaySpeed > 0 ? mSetRelativePlaySpeed : 1.0f, mSound.mFrames);
    if (!(period > 0))
        return SoLoud::INVALID_PARAMETER;
    mRepeat.mPeriod = period;
    mRepeat.mPos = mOffset;
    return SoLoud::SO_NO_ERROR;
}

SoLoud::SourceStateSnapshot *SoundInstance::captureSourceState()
{
    if (!mSound.mRestorable || mRepeat.isRepeating())
        return nullptr;
    OffsetSnapshot *s = new OffsetSnapshot;
    s->mOffset = mOffset;
    return s;
}

bool SoundInstance::captureSourceStateInto(SoLoud::SourceStateSnapshot *aState)
{
    if (!mSound.mRestorable || mRepeat.isRepeating() || aState == nullptr ||
        aState->mKind != &kOffsetSnapshotKind)
        return false;
    static_cast<OffsetSnapshot *>(aState)->mOffset = mOffset;
    return true;
}

unsigned int SoundInstance::getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride)
{
    if (mRepeat.isRepeating())
    {
        // The passes that sound in these frames, added up.
        for (unsigned int c = 0; c < mChannels; c++)
            std::memset(aBuffer + c * aStride, 0, sizeof(float) * aSamples);
        mRepeat.read(aSamples, mSound.mFrames, [&](unsigned int aTo, unsigned long long aFrom, unsigned int aCount) {
            for (unsigned int c = 0; c < mChannels; c++)
                for (unsigned int i = 0; i < aCount; i++)
                    aBuffer[c * aStride + aTo + i] += mSound.sample((unsigned int)(aFrom + i), c);
        });
        return aSamples;
    }
    const unsigned int n = std::min(aSamples, mSound.mFrames - std::min(mOffset, mSound.mFrames));
    for (unsigned int c = 0; c < mChannels; c++)
        for (unsigned int i = 0; i < n; i++)
            aBuffer[c * aStride + i] = mSound.sample(mOffset + i, c);
    mOffset += n;
    if (mSound.mSetsPosition)
    {
        mStreamPosition = 0;
        mSound.mSets++;
    }
    return n;
}

bool SoundInstance::hasEnded()
{
    return mRepeat.isRepeating() ? mRepeat.hasEnded() : mOffset >= mSound.mFrames;
}

SoLoud::result SoundInstance::seek(double aSeconds, float *, unsigned int)
{
    const double frame = std::floor(std::max(0.0, aSeconds) * mBaseSamplerate + 0.5);
    mOffset = frame < mSound.mFrames ? (unsigned int)frame : mSound.mFrames;
    mStreamPosition = mOffset / mBaseSamplerate;
    return SoLoud::SO_NO_ERROR;
}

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
// The data of a step comes with the read it starts at; with mPublished, the
// data of the first step has come before (the stream has decoded it), and
// the voice has not read it yet: dataFormat() gives its format. A step
// without channels has no data, as a stream after a reset: its reads give
// nothing, and the voice keeps the format it has.
struct Auto;

// What a checkpoint saves of it: where it reads, and its reads, which give
// its format.
const char kAutoSnapshotKind = 0;
struct AutoSnapshot : SoLoud::SourceStateSnapshot
{
    AutoSnapshot() { mKind = &kAutoSnapshotKind; }
    unsigned int mOffset = 0;
    unsigned int mReads = 0;
};

struct AutoInstance : SoLoud::AudioSourceInstance
{
    explicit AutoInstance(Auto &aAuto) : mAuto(aAuto) {}
    unsigned int getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride) override;
    bool hasEnded() override { return false; }
    bool takesFormatFromData() override { return true; }
    bool dataFormat(float &aRate, unsigned int &aChannels) override;
    // Restorable when the source says so (mRestorable).
    SoLoud::SourceStateSnapshot *captureSourceState() override;
    bool captureSourceStateInto(SoLoud::SourceStateSnapshot *aState) override;
    void restoreSourceState(SoLoud::SourceStateSnapshot *aState) override
    {
        mOffset = static_cast<AutoSnapshot *>(aState)->mOffset;
        mReads = static_cast<AutoSnapshot *>(aState)->mReads;
    }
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
    // The step of read aRead, or nullptr before the first.
    const Step *stepFor(unsigned int aRead) const
    {
        const Step *step = nullptr;
        for (const Step &s : mSteps)
            if (aRead >= s.mFromRead)
                step = &s;
        return step;
    }
    std::vector<Step> mSteps;
    bool mPublished = false;
    bool mRestorable = false;
};

bool AutoInstance::dataFormat(float &aRate, unsigned int &aChannels)
{
    const Auto::Step *step = mAuto.stepFor(mReads);
    if (step == nullptr && mAuto.mPublished && !mAuto.mSteps.empty())
        step = &mAuto.mSteps.front();
    if (step == nullptr || step->mChannels == 0)
        return false;
    aRate = step->mRate;
    aChannels = step->mChannels;
    return true;
}

SoLoud::SourceStateSnapshot *AutoInstance::captureSourceState()
{
    if (!mAuto.mRestorable)
        return nullptr;
    AutoSnapshot *s = new AutoSnapshot;
    s->mOffset = mOffset;
    s->mReads = mReads;
    return s;
}

bool AutoInstance::captureSourceStateInto(SoLoud::SourceStateSnapshot *aState)
{
    if (!mAuto.mRestorable || aState == nullptr || aState->mKind != &kAutoSnapshotKind)
        return false;
    static_cast<AutoSnapshot *>(aState)->mOffset = mOffset;
    static_cast<AutoSnapshot *>(aState)->mReads = mReads;
    return true;
}

unsigned int AutoInstance::getAudio(float *aBuffer, unsigned int aSamples, unsigned int aStride)
{
    const unsigned int read = mReads++;
    const Auto::Step *step = mAuto.stepFor(read);
    if (step == nullptr || step->mChannels == 0)
        return 0;  // no data yet, or none since a reset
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
            countAllocations(mCountMix);
            s.mix(block.data(), kBlock);
            countAllocations(false);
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
        s.setPreservePitch(h, true, gMode);
    s.setRelativePlaySpeed(h, aSpeed);
    s.setPause(h, false);
    return h;
}

// Whether the voice has a time stretch.
bool hasStretch(SoLoud::Soloud &s, SoLoud::handle h)
{
    s.lockAudioMutex_internal();
    const int slot = s.getVoiceFromHandle_internal(h);
    const bool has = slot >= 0 && s.mVoice[slot]->mTimeStretch != nullptr;
    s.unlockAudioMutex_internal();
    return has;
}

// Whether the stretch of the voice stretches with its MusicStretch now.
bool usesMusic(SoLoud::Soloud &s, SoLoud::handle h)
{
    s.lockAudioMutex_internal();
    const int slot = s.getVoiceFromHandle_internal(h);
    const bool uses = slot >= 0 && s.mVoice[slot]->mTimeStretch != nullptr &&
        s.mVoice[slot]->mTimeStretch->usesMusic();
    s.unlockAudioMutex_internal();
    return uses;
}

// The reads the voice of an Auto source has made: a step that starts there
// gives the data of its next read.
unsigned int readsOf(SoLoud::Soloud &s, SoLoud::handle h)
{
    s.lockAudioMutex_internal();
    const int slot = s.getVoiceFromHandle_internal(h);
    const unsigned int reads = slot >= 0 ? static_cast<AutoInstance *>(s.mVoice[slot])->mReads : 0;
    s.unlockAudioMutex_internal();
    return reads;
}

// The longest period the stretch looks for, at 65 Hz, in output frames.
const double kLongestPeriod = kRate / 65.0;

// Silent frames in [1, aTo]: frame 0 always is (see the top). The noise of
// the tests lies in 0.2-0.5, so a sample near 0 is a gap. The music
// algorithm does not keep that offset at low speeds and its output crosses
// 0 (at 0.05x, 6 samples in 145000 come within 1e-5 of it): there a gap is
// a frame at exactly 0, what the engine plays when the stretch gives none.
int silentFrames(const std::vector<float> &aOut, int aTo)
{
    int n = 0;
    for (int i = 1; i <= aTo && i < (int)aOut.size(); i++)
        if (music() ? aOut[(size_t)i] == 0.f : std::fabs(aOut[(size_t)i]) < 1e-6f)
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
    EXPECT(s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR, "turned on");
    EXPECT(s.getPreservePitch(h), "on");
    EXPECT(s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR, "turned on twice");
    EXPECT(s.setPreservePitch(h, false) == SoLoud::SO_NO_ERROR, "turned off");
    EXPECT(!s.getPreservePitch(h), "off");
    EXPECT(s.setPreservePitch(h, false) == SoLoud::SO_NO_ERROR, "turned off twice");
    EXPECT(s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR && s.getPreservePitch(h),
           "on again with the stretch it has");
    EXPECT(s.getRelativePlaySpeed(h) == 1.0f, "the speed is left alone");
    // The other algorithm while on, and back; a mode that is neither.
    const unsigned int other = music() ? SoLoud::TimeStretch::SPEECH : SoLoud::TimeStretch::MUSIC;
    EXPECT(s.setPreservePitch(h, true, other) == SoLoud::SO_NO_ERROR && s.getPreservePitch(h),
           "the other mode while on");
    EXPECT(s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR && s.getPreservePitch(h),
           "back to its mode");
    EXPECT(s.setPreservePitch(h, true, 2) == SoLoud::INVALID_PARAMETER && s.getPreservePitch(h),
           "a mode that is neither");

    EXPECT(s.setPreservePitch(0xfffffff, true, gMode) == SoLoud::INVALID_PARAMETER, "invalid handle");
    EXPECT(!s.getPreservePitch(0xfffffff), "invalid handle reads false");

    // Excluded voices: no effect, and the switch reads false.
    SoLoud::Bus bus;
    const SoLoud::handle hb = s.play(bus);
    EXPECT(s.setPreservePitch(hb, true, gMode) == SoLoud::NOT_IMPLEMENTED, "a bus");
    EXPECT(!s.getPreservePitch(hb), "a bus reads false");
    EXPECT(s.setPreservePitch(hb, false) == SoLoud::SO_NO_ERROR, "off on a bus");
    Direct direct;
    const SoLoud::handle hd = s.play(direct, 1, 0, true);
    EXPECT(s.setPreservePitch(hd, true, gMode) == SoLoud::NOT_IMPLEMENTED, "a realtime source");
    EXPECT(!s.getPreservePitch(hd), "a realtime source reads false");
    Sound low(TONE, 7999, 1, 0.5);
    const SoLoud::handle hl = s.play(low, 1, 0, true);
    EXPECT(s.setPreservePitch(hl, true, gMode) == SoLoud::NOT_IMPLEMENTED, "under 8 kHz");
    EXPECT(!s.getPreservePitch(hl), "under 8 kHz reads false");
    Sound high(TONE, 192001, 1, 0.1);
    const SoLoud::handle hh = s.play(high, 1, 0, true);
    EXPECT(s.setPreservePitch(hh, true, gMode) == SoLoud::NOT_IMPLEMENTED, "over 192 kHz");
    Sound edge(TONE, 8000, 8, 0.1);
    const SoLoud::handle he = s.play(edge, 1, 0, true);
    EXPECT(s.setPreservePitch(he, true, gMode) == SoLoud::SO_NO_ERROR && s.getPreservePitch(he),
           "8 kHz with 8 channels");

    // A group: every voice of it.
    const SoLoud::handle g = s.createVoiceGroup();
    const SoLoud::handle h1 = s.play(sound, 1, 0, true);
    const SoLoud::handle h2 = s.play(sound, 1, 0, true);
    s.addVoiceToGroup(g, h1);
    s.addVoiceToGroup(g, h2);
    EXPECT(s.setPreservePitch(g, true, gMode) == SoLoud::SO_NO_ERROR, "a group");
    EXPECT(s.getPreservePitch(h1) && s.getPreservePitch(h2), "each voice of the group");
    s.addVoiceToGroup(g, hb);
    EXPECT(s.setPreservePitch(g, true, gMode) == SoLoud::NOT_IMPLEMENTED, "a group with a bus in it");
    EXPECT(s.setPreservePitch(g, false) == SoLoud::SO_NO_ERROR, "a group off");
    EXPECT(!s.getPreservePitch(h1) && !s.getPreservePitch(h2), "each voice of the group off");
    s.destroyVoiceGroup(g);

    // A source that takes its format from its data and does not know it yet
    // (no channels): the switch waits for it.
    Auto unknown(44100, 0, {{2, 22050, 1}});
    const SoLoud::handle ha = s.play(unknown, 1, 0, true);
    EXPECT(s.setPreservePitch(ha, true, gMode) == SoLoud::SO_NO_ERROR, "format still unknown");
    EXPECT(s.getPreservePitch(ha), "reads true while the format is unknown");
    Auto tooHigh(44100, 0, {{1, 250000, 1}});
    const SoLoud::handle hx = s.play(tooHigh, 1, 0, true);
    EXPECT(s.setPreservePitch(hx, true, gMode) == SoLoud::SO_NO_ERROR, "format not known yet");
    // Such a source whose data has come with a format the stretch does not
    // support, which the voice has not read yet: refused, as a sound of
    // that format, though the voice still has a format the stretch supports.
    Auto lowData(44100, 2, {{2, 4000, 1}});
    lowData.mPublished = true;
    const SoLoud::handle hl4 = s.play(lowData, 1, 0, true);
    EXPECT(s.setPreservePitch(hl4, true, gMode) == SoLoud::NOT_IMPLEMENTED, "its data under 8 kHz");
    EXPECT(!s.getPreservePitch(hl4), "its data under 8 kHz reads false");
    EXPECT(!hasStretch(s, hl4), "its data under 8 kHz: no stretch made for it");
    // Its data comes after the switch, while the voice is paused: the switch
    // reads false from then, before the voice reads the data, and is refused
    // when set again.
    Auto later(44100, 2, {{2, 250000, 1}});
    const SoLoud::handle hlt = s.play(later, 1, 0, true);
    EXPECT(s.setPreservePitch(hlt, true, gMode) == SoLoud::SO_NO_ERROR, "before its data");
    EXPECT(s.getPreservePitch(hlt), "reads true before its data");
    later.mPublished = true;
    EXPECT(!s.getPreservePitch(hlt), "its data has come over 192 kHz: reads false");
    EXPECT(s.setPreservePitch(hlt, true, gMode) == SoLoud::NOT_IMPLEMENTED, "set again, its data over 192 kHz");
    EXPECT(!s.getPreservePitch(hlt), "set again, its data over 192 kHz: reads false");
    s.setPause(ha, false);
    s.setPause(hx, false);
    s.setPause(hl4, false);
    s.setPause(hlt, false);
    s.setRelativePlaySpeed(hx, 1.5f);
    e.render(8 * kBlock);
    EXPECT(s.getPreservePitch(ha), "a supported format came: on");
    EXPECT(!s.getPreservePitch(hx), "an unsupported format came: no effect");
    EXPECT(!s.getPreservePitch(hl4) && !s.getPreservePitch(hlt), "its data read: no effect");
}

void testSame()
{
    for (float rate : {22050.f, 44100.f, 48000.f})
        for (unsigned int channels : {1u, 2u})
            for (Kind kind : {TONE, NOISE})
            {
                // Both channels: a stereo source sends its second one to the
                // right.
                std::vector<float> out[2][2];
                unsigned int frames = 0;
                for (int on = 0; on < 2; on++)
                {
                    Engine e;
                    e.mRight = &out[on][1];
                    Sound sound(kind, rate, channels, 1.5);
                    frames = sound.mFrames;
                    start(e.s, sound, on != 0, 1.0f);
                    out[on][0] = e.render(kRate * 2);
                }
                for (int side = 0; side < 2; side++)
                {
                    const char *where = side ? " on the right" : "";
                    if (!music())
                    {
                        EXPECT(hashOf(out[0][side]) == hashOf(out[1][side]),
                               "speed 1 is the same%s at %.0f Hz, %u channels, kind %d", where, rate,
                               channels, (int)kind);
                        continue;
                    }
                    // The music algorithm: the same but for rounding, and for
                    // its last 5 ms, which fade out.
                    const size_t end = (size_t)(frames * (double)kRate / rate);
                    const size_t faded = end - (size_t)(0.005 * kRate) - 8;
                    double apart = 0, after = 0;
                    for (size_t i = 0; i < out[0][side].size() && i < out[1][side].size(); i++)
                    {
                        if (i < faded)
                            apart = std::max(apart, (double)std::fabs(out[0][side][i] - out[1][side][i]));
                        else if (i > end + 8)
                            after = std::max(after, (double)std::fabs(out[1][side][i]));
                    }
                    EXPECT(apart <= 1e-5 && after == 0,
                           "speed 1%s at %.0f Hz, %u channels, kind %d: %.3g apart, %.3g after the end",
                           where, rate, channels, (int)kind, apart, after);
                }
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
        const double expected = pieceFrames(sound.mFrames, speed, kRate);
        unsigned int endedAt = 0;
        const std::vector<float> out = e.render((unsigned int)(expected + kRate), [&](unsigned int frame) {
            if (endedAt == 0 && !e.s.isValidVoiceHandle(h))
                endedAt = frame;
        });
        // Frame 0 is silent: the sound ends one frame late.
        const int last = lastNonSilent(out);
        const double error = (last - expected) / kRate;
        // The music algorithm cuts its output where it is due, within two
        // source frames, and fades it out to there.
        const bool within = music() ? std::fabs(last - expected) <= 2 + 2 / speed
                                    : error <= 1.0 / kRate && -error <= kLongestPeriod / kRate;
        EXPECT(within, "speed %.2f: the audio ends %.1f ms off", speed, error * 1000);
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
                const double tolerance = on && !music()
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
            e.s.setPreservePitch(h, true, gMode);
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
    // The music algorithm plays the first output latency of the sound at
    // speed 1: the position, which follows what is heard, is that latency
    // times 1 - speed further, within a source frame. Above 64x it plays at
    // 64x, and the position goes on at the speed set: as at 64x, then.
    for (float speed : {0.5f, 1.7f, 128.0f})
    {
        double position[2] = {0, 0};
        for (int on = 0; on < 2; on++)
        {
            Engine e;
            Sound sound(TONE, 44100, 1, 60.0);
            const SoLoud::handle h = start(e.s, sound, on != 0, speed);
            e.render(40 * kBlock);
            position[on] = e.s.getStreamPosition(h);
        }
        const double start =
            music() ? musicLatency(44100) * (1 - SoLoud::MusicStretch::clampSpeed(speed)) / 44100 : 0;
        EXPECT(std::fabs(position[1] - position[0] - start) < (music() ? 1.0 / 44100 : 1e-9),
               "speed %.1f: position %.6f, %.6f without the switch, want %.6f more", speed,
               position[1], position[0], start);
    }
}

// What testHeard measures over its runs.
struct HeardTally
{
    double worst = 0;        // of the bursts held to 1.5 ms
    double worstLate = 0;    // through a bus, within 120 ms of a change
    int soon[3] = {0, 0, 0}; // bursts within 75 ms after each kind of change
    int settled[3] = {0, 0, 0}; // through a bus, held to 1.5 ms after each
};

// One run of testHeard: a sound of bursts at aSpeed, then a change of
// speed (made with a call, or with a fade shorter than a pass, which the
// mixer makes as it starts the next pass), the switch turned off and on.
// aViaBus plays it through a bus at 44.1 kHz.
void heardRun(float aRate, float aSpeed, double aLead, bool aByFader, bool aViaBus, HeardTally &aTally)
{
    const float other = aSpeed == 0.5f ? 0.8f : aSpeed == 0.8f ? 0.5f : aSpeed == 1.5f ? 2.0f : 1.5f;
    Engine e;
    // At most a burst every half second of output.
    Sound sound(BURSTS, aRate, 1, 16.0, 0.5 * std::max(aSpeed, other));
    const unsigned int every = sound.burstEvery();
    const unsigned int n = (unsigned int)aRate / 500;
    // Where in the sound burst k is, in seconds.
    const auto placeOf = [&](unsigned int k) {
        const unsigned int at = every / 2 + k * every;
        double m = 0, power = 0;
        for (unsigned int i = at; i < at + n; i++)
        {
            const double x = sound.sample(i, 0);
            m += i * x * x;
            power += x * x;
        }
        return m / power / aRate;
    };
    SoLoud::Bus bus;
    bus.mBaseSamplerate = 44100;
    SoLoud::handle h;
    if (aViaBus)
    {
        e.s.play(bus);
        h = bus.play(sound, 1, 0, true);
        e.s.setPreservePitch(h, true, gMode);
        e.s.setRelativePlaySpeed(h, aSpeed);
        e.s.setPause(h, false);
    }
    else
        h = start(e.s, sound, true, aSpeed);
    // A change of speed, the switch turned off, and on: each after the
    // given block, about aLead seconds before a burst is heard, at the pace
    // the position goes at then (the speed before the change, as the change
    // is heard later; the new one when the switch turns off; 1 when it turns
    // on).
    const unsigned int earliest[3] = {135 * kBlock, 295 * kBlock, 400 * kBlock};
    const double pace[3] = {aSpeed, other, 1.0};
    unsigned int changes[3] = {0, 0, 0};
    int next = 0;
    unsigned int burst = 0;
    std::vector<double> position;
    const std::vector<float> out = e.render(660 * kBlock, [&](unsigned int frame) {
        const double p = e.s.getStreamPosition(h);
        while (placeOf(burst) <= p)
            burst++;
        if (next < 3 && frame >= earliest[next] && (placeOf(burst) - p) / pace[next] <= aLead)
        {
            changes[next] = frame;
            if (next == 0 && aByFader)
                e.s.fadeRelativePlaySpeed(h, other, 0.0005);
            else if (next == 0)
                e.s.setRelativePlaySpeed(h, other);
            else if (next == 1)
                e.s.setPreservePitch(h, false);
            else
                e.s.setPreservePitch(h, true, gMode);
            next++;
        }
        position.push_back(e.s.getStreamPosition(h));
    });
    position.push_back(e.s.getStreamPosition(h));
    const char *how = aViaBus ? ", through a bus" : aByFader ? ", the speed changed by a fade" : "";
    EXPECT(next == 3, "%.0f Hz, %.1fx%s, a burst %.0f ms after each change: only %d changes made", aRate, aSpeed,
           how, aLead * 1000, next);
    const double half = 0.25 * kRate;
    int bursts = 0;
    for (unsigned int k = 0;; k++)
    {
        const double place = placeOf(k);
        // Where the position reaches it: the output of the resampler is a
        // frame late.
        size_t b = 0;
        while (b + 1 < position.size() && position[b + 1] < place)
            b++;
        if (b + 1 >= position.size())
            break;
        const double want = b * kBlock + 1 + kBlock * (place - position[b]) / (position[b + 1] - position[b]);
        if (want + half >= out.size())
            break;
        const double got = [&] {
            double mo = 0, po = 0;
            for (size_t i = (size_t)std::max(0.0, want - half); i < (size_t)(want + half); i++)
            {
                mo += (double)i * out[i] * out[i];
                po += (double)out[i] * out[i];
            }
            return po > 0 ? mo / po : -1e9;
        }();
        const double ms = (got - want) * 1000 / kRate;
        // Through a bus, what the stretch moves the position by comes with
        // each block of the bus as the bus reads it: up to a block (11.6 ms
        // at 44.1 kHz) times the difference early while the piece starts or
        // a change is heard. Held to 1.5 ms once that is over.
        double since = want / kRate;
        int last = -1;
        for (int c = 0; c < 3; c++)
            if (changes[c] != 0 && want >= changes[c])
            {
                since = (want - changes[c]) / kRate;
                last = c;
            }
        const double limit = aViaBus && since < 0.12 ? 25.0 : 1.5;
        if (!aViaBus)
            for (int c = 0; c < 3; c++)
                if (want >= changes[c] && want < changes[c] + 0.075 * kRate)
                    aTally.soon[c]++;
        if (limit == 1.5)
        {
            aTally.worst = std::max(aTally.worst, std::fabs(ms));
            if (aViaBus && last >= 0)
                aTally.settled[last]++;
        }
        else
            aTally.worstLate = std::max(aTally.worstLate, std::fabs(ms));
        bursts++;
        EXPECT(std::fabs(ms) <= limit,
               "%.0f Hz, %.1fx then %.1fx%s, a burst %.0f ms after each change: the burst at %.3f s of the "
               "sound heard %.2f ms from where the position reaches it (output frame %.0f)",
               aRate, aSpeed, other, how, aLead * 1000, place, ms, want);
    }
    EXPECT(bursts >= 8, "%.0f Hz, %.1fx%s: only %d bursts measured", aRate, aSpeed, how, bursts);
}

// (music only) The position follows what is heard. Bursts in silence, each
// heard where the position reaches its place in the source, within 1.5 ms
// (the stretch spreads the frames of a burst, which it places up to about
// 1 ms off): at speeds below and above 1; after a change of speed, which the
// music algorithm makes heard its output latency later; switched off, as
// the stretch gives what it holds as it is (at the speed, from the
// resampler); switched on again without a seek, which starts a piece again.
// Each piece plays its first output latency at speed 1, and the position
// counts the time at the speed: without the stretch telling the difference
// it is 60 ms * (1 - speed) of the sound off what is heard after the first
// start, twice that after the second. The stretch tells it for each block
// it gives, which the position takes as the block plays. A source at the
// mixing rate, whose blocks the mixer plays in its own, and one at
// 44.1 kHz, whose blocks it plays across its own: the frames of a block not
// played yet when the speed changes, or the switch, were counted at what
// the resampler did before, and are counted again. Each change comes at
// the start of the block of the mixer about 8, 25 or 45 ms before a burst
// is heard, so that bursts are heard within 75 ms after each kind (its
// output latency and a block of the resampler), while the position takes
// up the change, and the change falls at different places in the blocks.
// The change of speed is also made with a fade shorter than a pass, which
// the mixer makes as it starts a pass: the pass is counted at the new
// speed, as the stretch counts what it gives in it. And through a bus at
// 44.1 kHz, whose blocks the mixer plays across its own: the frames the bus
// has mixed but not played when the speed changes are counted again too
// (not when the switch changes: what the bus has mixed plays as it was
// mixed).
void testHeard()
{
    if (!music())
        return;
    HeardTally tally;
    for (int variant = 0; variant < 3; variant++)
        for (float rate : {48000.f, 44100.f})
            for (float speed : {0.5f, 0.8f, 1.5f, 2.0f})
                for (double lead : {0.008, 0.025, 0.045})
                    heardRun(rate, speed, lead, variant == 1, variant == 2, tally);
    EXPECT(tally.soon[0] > 0 && tally.soon[1] > 0 && tally.soon[2] > 0,
           "bursts within 75 ms after a change of speed: %d, after the switch turned off: %d, on: %d",
           tally.soon[0], tally.soon[1], tally.soon[2]);
    EXPECT(tally.settled[0] > 0 && tally.settled[1] > 0 && tally.settled[2] > 0,
           "through a bus, bursts held to 1.5 ms after a change of speed: %d, after the switch turned off: %d, "
           "on: %d", tally.settled[0], tally.settled[1], tally.settled[2]);
    std::printf("  a burst is heard up to %.2f ms from where the position reaches it (through a bus, up to "
                "%.2f ms within 120 ms of a change); %d, %d and %d bursts within 75 ms after a change of speed, "
                "the switch turned off and on\n",
                tally.worst, tally.worstLate, tally.soon[0], tally.soon[1], tally.soon[2]);
}

// How testSteady changes the speed: with a call between two passes; with
// a fade shorter than a pass, which the mixer makes as it starts the next
// one (as the render-ahead ring makes a change of speed); with a long fade;
// with an oscillation.
enum SteadyChange
{
    BY_CALL,
    BY_JUMP,
    BY_FADE,
    BY_OSCILLATION
};
const char *const kSteadyChanges[] = {"a call", "a fade shorter than a pass", "a long fade",
                                      "an oscillation"};

// One run of testSteady: 400 passes of aQuantum frames; a seek, a change
// of speed, the switch turned off and on.
void steadyRun(unsigned int aQuantum, float aRate, float aSpeed, bool aSets, SteadyChange aHow,
               bool aViaBus)
{
    Engine e;
    Sound sound(NOISE, aRate, 1, 40.0);
    sound.mSetsPosition = aSets;
    SoLoud::Bus bus;
    // Mixed at the mixing rate, as the plugin plays its buses.
    bus.mBaseSamplerate = kRate;
    SoLoud::handle h;
    if (aViaBus)
    {
        e.s.play(bus);
        h = bus.play(sound, 1, 0, true);
        e.s.setPreservePitch(h, true, gMode);
        e.s.setRelativePlaySpeed(h, aSpeed);
        e.s.setPause(h, false);
    }
    else
        h = start(e.s, sound, true, aSpeed);
    const float other = aSpeed < 1 ? 1.5f : 0.7f;
    std::vector<float> buf(2 * 1100);
    double last = 0, lowest = 0, back = 0, below = 0, off = 0;
    const char *what = "the start", *backAfter = "", *belowAfter = "", *offAfter = "";
    for (int q = 0; q < 400; q++)
    {
        switch (q)
        {
        case 100:
            e.s.seek(h, 2.0);
            lowest = last = aSets ? 0 : 2.0;
            what = "a seek";
            break;
        case 160:
            if (aHow == BY_CALL)
                e.s.setRelativePlaySpeed(h, other);
            else if (aHow == BY_JUMP)
                e.s.fadeRelativePlaySpeed(h, other, 0.0005);
            else if (aHow == BY_FADE)
                e.s.fadeRelativePlaySpeed(h, other, 0.3);
            else
                e.s.oscillateRelativePlaySpeed(h, std::min(aSpeed, other), std::max(aSpeed, other), 0.2);
            what = "a change of speed";
            break;
        case 220:
            e.s.setPreservePitch(h, false);
            what = "the switch turned off";
            break;
        case 280:
            e.s.setPreservePitch(h, true, gMode);
            what = "the switch turned on";
            break;
        default:
            break;
        }
        const unsigned int sets = sound.mSets;
        e.s.mix(buf.data(), aQuantum);
        const double p = e.s.getStreamPosition(h);
        if (lowest - p > below)
        {
            below = lowest - p;
            belowAfter = what;
        }
        // After a pass in which the source set it, where the source set it:
        // the mixer moves it on before the reads of the pass, and what the
        // stretch moves it by for the blocks read after it goes.
        if (sound.mSets != sets && std::fabs(p) > off)
        {
            off = std::fabs(p);
            offAfter = what;
        }
        if (!aSets && last - p > back)
        {
            back = last - p;
            backAfter = what;
        }
        last = p;
    }
    const char *by = kSteadyChanges[aHow];
    EXPECT(e.s.isValidVoiceHandle(h), "passes of %u frames, %.0f Hz, %.1fx%s%s, speed changed by %s: the voice "
           "has ended", aQuantum, aRate, aSpeed, aSets ? ", the source sets it" : "",
           aViaBus ? ", through a bus" : "", by);
    EXPECT(below <= 1e-12, "passes of %u frames, %.0f Hz, %.1fx%s%s, speed changed by %s: the position %.3f ms "
           "before %s after %s", aQuantum, aRate, aSpeed, aSets ? ", the source sets it" : "",
           aViaBus ? ", through a bus" : "", by, below * 1000, aSets ? "0" : "where it started", belowAfter);
    EXPECT(back <= 1e-12, "passes of %u frames, %.0f Hz, %.1fx%s, speed changed by %s: the position goes back "
           "by %.3f ms after %s", aQuantum, aRate, aSpeed, aViaBus ? ", through a bus" : "", by, back * 1000,
           backAfter);
    EXPECT(off <= 1e-12, "passes of %u frames, %.0f Hz, %.1fx, the source sets it%s, speed changed by %s: the "
           "position %.3f ms from 0 at the end of a pass in which the source set it, after %s", aQuantum, aRate,
           aSpeed, aViaBus ? ", through a bus" : "", by, off * 1000, offAfter);
    EXPECT(!aSets || sound.mSets > 20, "passes of %u frames, %.0f Hz, %.1fx%s, speed changed by %s: the source "
           "set the position in %u reads", aQuantum, aRate, aSpeed, aViaBus ? ", through a bus" : "", by,
           sound.mSets);
}

// The position never goes back, nor before where the sound starts, while
// the stretch moves it by the difference between what it gives and what the
// mixer counts: from the start, after a seek, a change of speed, the switch
// turned off and on, in passes of the mixer of 256, 100 and 1100 frames,
// which do not line up with the blocks of the resampler (the last reads two
// or three of them in a pass), at the mixing rate and at 44.1 kHz, from
// 0.5x to 8x. With a source that sets it to 0 at each read, as a buffer
// stream that does not keep its data, it never goes below 0: also when it
// sets 0 again in the next read of the same pass. The same when the speed
// changes in the mixer (a fade or an oscillation: the pass is counted at the
// speed it is mixed at), and for a voice played through a bus, which spends
// what the stretch moves the position by for a whole block of the bus as
// the bus reads it, in passes of 128 and 256 frames: shorter than a block.
void testSteady()
{
    for (unsigned int quantum : {256u, 100u, 1100u})
        for (float rate : {48000.f, 44100.f})
            for (float speed : {0.5f, 2.0f, 4.0f, 8.0f})
                for (int sets = 0; sets < 2; sets++)
                    steadyRun(quantum, rate, speed, sets != 0, BY_CALL, false);
    for (unsigned int quantum : {256u, 1100u})
        for (float rate : {48000.f, 44100.f})
            for (float speed : {0.5f, 4.0f})
                for (SteadyChange how : {BY_JUMP, BY_FADE, BY_OSCILLATION})
                    steadyRun(quantum, rate, speed, false, how, false);
    for (unsigned int quantum : {128u, 256u})
        for (float rate : {48000.f, 44100.f})
            for (float speed : {2.0f, 4.0f, 8.0f})
                for (SteadyChange how : {BY_CALL, BY_JUMP})
                    for (int sets = 0; sets < 2; sets++)
                        steadyRun(quantum, rate, speed, sets != 0, how, true);
}

// What the voice in aHandle has of the shift the stretch gives, its
// resampler block, and whether it has a channel.
struct VoiceBlock
{
    double heardShift = 0;
    double heardCarry = 0;
    unsigned int leftover = 0;
    unsigned int srcOffset = 0;
    bool channel = false;
    unsigned int blocksRead = 0;
    // Where its output is in the stream of the bus it plays through.
    unsigned long long busRunStart = 0;
    unsigned long long busRunEnd = 0;
    unsigned int busRunOf = 0;
    // The frames left of its block, as the mixer counts them (0 once it
    // has played it all).
    double left() const
    {
        return leftover > 0 && channel ? (512.0 * (1 << 20) - srcOffset) / (1 << 20) : 0;
    }
    // For a bus: where the block it plays starts in its stream.
    unsigned long long blockFrom() const { return blocksRead > 0 ? (blocksRead - 1) * 512ull : 0; }
};
VoiceBlock voiceBlock(SoLoud::Soloud &s, SoLoud::handle aHandle)
{
    VoiceBlock b;
    s.lockAudioMutex_internal();
    const int slot = s.getVoiceFromHandle_internal(aHandle);
    if (slot >= 0 && s.mVoice[slot] != nullptr)
    {
        b.heardShift = s.mVoice[slot]->mHeardShift;
        b.heardCarry = s.mVoice[slot]->mHeardCarry;
        b.leftover = s.mVoice[slot]->mLeftoverSamples;
        b.srcOffset = s.mVoice[slot]->mSrcOffset;
        b.channel = s.mVoice[slot]->mResampleData[0] != nullptr;
        b.blocksRead = s.mVoice[slot]->mBlocksRead;
        b.busRunStart = s.mVoice[slot]->mBusRunStart;
        b.busRunEnd = s.mVoice[slot]->mBusRunEnd;
        b.busRunOf = s.mVoice[slot]->mBusRunOf;
    }
    s.unlockAudioMutex_internal();
    return b;
}

// The rest of a block the mixer throws away is never played: what the
// stretch was to move the position by for it goes too. A voice at 4x,
// 44.1 kHz, in the first output latency of its piece (its frames heard at
// speed 1, counted at 4: a shift for each block), stopped one pass in, in
// the middle of a block: paused, its channel taken by two voices when the
// mixer has two; and quieter than another voice when the count of active
// voices goes down to one. A seek throws the block away too, and what a
// voice played through a bus has left to take off its position
// (AudioSourceInstance::mHeardCarry): the position is where the seek puts
// it.
void testDropped()
{
    if (!music())
        return;
    std::vector<float> buf(2 * kBlock);
    {
        // Declared after the engine, the sounds go first: they stop their
        // voices in it.
        Engine e;
        Sound sound(NOISE, 44100, 1, 5.0), plain(NOISE, 48000, 1, 5.0);
        e.s.setMaxActiveVoiceCount(2);
        const SoLoud::handle h = start(e.s, sound, true, 4.0f);
        e.s.mix(buf.data(), kBlock);
        const VoiceBlock before = voiceBlock(e.s, h);
        EXPECT(before.heardShift != 0 && before.leftover > 0 && before.channel,
               "paused: the voice has no shift left in a block (%.6f, %u frames left)", before.heardShift,
               before.leftover);
        e.s.setPause(h, true);
        e.s.play(plain);
        e.s.play(plain);
        e.s.mix(buf.data(), kBlock);
        const VoiceBlock after = voiceBlock(e.s, h);
        EXPECT(!after.channel, "paused: the voice keeps its channel");
        EXPECT(after.heardShift == 0, "paused, its channel taken: %.3f ms of shift kept for frames never played",
               after.heardShift * 1000);
    }
    {
        Engine e;
        Sound sound(NOISE, 44100, 1, 5.0), plain(NOISE, 48000, 1, 5.0);
        const SoLoud::handle h = start(e.s, sound, true, 4.0f);
        e.s.setVolume(h, 0.2f);
        e.s.play(plain);
        e.s.mix(buf.data(), kBlock);
        const VoiceBlock before = voiceBlock(e.s, h);
        EXPECT(before.heardShift != 0 && before.leftover > 0 && before.channel,
               "fewer voices: the voice has no shift left in a block (%.6f, %u frames left)", before.heardShift,
               before.leftover);
        e.s.setMaxActiveVoiceCount(1);
        const VoiceBlock after = voiceBlock(e.s, h);
        EXPECT(!after.channel, "fewer voices: the quieter voice keeps its channel");
        EXPECT(after.heardShift == 0, "fewer voices: %.3f ms of shift kept for frames never played",
               after.heardShift * 1000);
    }
    {
        Engine e;
        Sound sound(NOISE, 44100, 1, 5.0);
        const SoLoud::handle h = start(e.s, sound, true, 4.0f);
        e.s.mix(buf.data(), kBlock);
        const VoiceBlock before = voiceBlock(e.s, h);
        EXPECT(before.heardShift != 0 && before.leftover > 0,
               "seek: the voice has no shift left in a block (%.6f, %u frames left)", before.heardShift,
               before.leftover);
        e.s.seek(h, 1.0);
        const VoiceBlock after = voiceBlock(e.s, h);
        EXPECT(after.heardShift == 0, "seek: %.3f ms of shift kept for frames of before the seek",
               after.heardShift * 1000);
    }
    {
        // Through a bus that mixes a block of its own (512 frames) every
        // fourth pass of 128 frames: the voice spends what the stretch moves
        // its position by for that block as the bus reads it, more than the
        // pass moves it on.
        Engine e;
        Sound sound(NOISE, 44100, 1, 5.0);
        SoLoud::Bus bus;
        bus.mBaseSamplerate = kRate;
        e.s.play(bus);
        const SoLoud::handle h = bus.play(sound, 1, 0, true);
        e.s.setPreservePitch(h, true, gMode);
        e.s.setRelativePlaySpeed(h, 4.0f);
        e.s.setPause(h, false);
        e.s.mix(buf.data(), 128);
        const VoiceBlock before = voiceBlock(e.s, h);
        EXPECT(before.heardCarry < 0, "seek through a bus: the voice has nothing to take off its position "
               "(%.6f)", before.heardCarry);
        e.s.seek(h, 1.0);
        const VoiceBlock after = voiceBlock(e.s, h);
        EXPECT(after.heardShift == 0 && after.heardCarry == 0,
               "seek through a bus: %.3f ms of shift and %.3f ms to take off kept from before the seek",
               after.heardShift * 1000, after.heardCarry * 1000);
        // The bus does not read in this pass: the position moves on by the
        // step of the pass, and nothing from before the seek takes it off.
        e.s.mix(buf.data(), 128);
        const double p = e.s.getStreamPosition(h), step = 128 * 4.0 / kRate;
        EXPECT(std::fabs(p - (1.0 + step)) <= 1e-9,
               "seek through a bus: the position %.3f ms past where the seek put it, after a pass that moves it "
               "%.3f ms on", (p - 1.0) * 1000, step * 1000);
    }
}

// A voice played through a bus spends what the stretch moves its position
// by for a whole block of the bus as the bus reads it, which can take the
// position back further than the pass moved it on: the rest waits
// (AudioSourceInstance::mHeardCarry) while the position holds, and comes
// off what follows first, so that the position does not move on while some
// waits. A voice at 8x (the first output latency of its piece heard at
// speed 1, counted at 8) through a bus at the mixing rate, which reads a
// block every fourth pass of 128 frames, slowed down to 0.5x after the
// first pass: what its frames still to play were counted at comes back,
// and the next block of the bus brings it while some waits.
void testCarry()
{
    if (!music())
        return;
    for (float rate : {48000.f, 44100.f})
    {
        Engine e;
        Sound sound(NOISE, rate, 1, 5.0);
        SoLoud::Bus bus;
        bus.mBaseSamplerate = kRate;
        e.s.play(bus);
        const SoLoud::handle h = bus.play(sound, 1, 0, true);
        e.s.setPreservePitch(h, true, gMode);
        e.s.setRelativePlaySpeed(h, 8.0f);
        e.s.setPause(h, false);
        std::vector<float> buf(2 * 128);
        int waited = 0, ahead = 0;
        double most = 0;
        for (int q = 0; q < 120; q++)
        {
            if (q == 1)
                e.s.setRelativePlaySpeed(h, 0.5f);
            const double before = e.s.getStreamPosition(h);
            e.s.mix(buf.data(), 128);
            const double p = e.s.getStreamPosition(h);
            if (voiceBlock(e.s, h).heardCarry < 0)
            {
                waited++;
                if (p != before)
                {
                    ahead++;
                    most = std::max(most, p - before);
                }
            }
        }
        EXPECT(waited > 2, "%.0f Hz: nothing waited to come off the position in %d passes", rate, waited);
        EXPECT(ahead == 0, "%.0f Hz: the position moved on, by up to %.3f ms, in %d passes after which some still "
               "waited to come off it", rate, most * 1000, ahead);
    }
}

// A change of speed counts again the frames of a voice not played yet:
// those of the block of its resampler, and those of its output that a bus
// it plays through has not played yet, or has played into a bus that has
// not. Only those: none of a voice not mixed yet, or still waiting out its
// delay, none from before its delay ended, and none of a voice paused
// before the frames the buses have left. The same for a voice, or a bus,
// inaudible and ticking, which the mixer reads without mixing it.
void testRecount()
{
    if (!music())
        return;
    std::vector<float> buf(2 * 128);
    // The bus, and the inner one, read a block (512 frames) at the first
    // pass of 128 and at every fourth after it: on the fifth pass the bus
    // has just read its second block and played 128 frames of it.
    const struct
    {
        const char *name;
        // The rate of the sound: at 44.1 kHz its blocks do not line up
        // with those of the bus, so that some of its own is left.
        float rate;
        // Resumed (or not: never mixed), with this delay, and paused
        // before the pass pauseAt (-1: not paused).
        bool plays;
        unsigned int delay;
        int pauseAt;
        // The passes of 128 frames mixed before the change of speed.
        int passes;
        // Through a bus that plays through the bus, started with this
        // delay in it.
        bool nested;
        unsigned int innerDelay;
        // Inaudible and ticking: a 3D voice too quiet to hear, which the
        // mixer reads but does not mix.
        bool ticking, tickingBus;
        // Then: the frames of its block the bus has left, and those of
        // them, or of those the bus has played into the outer one and the
        // outer one has left, that hold the voice.
        double busLeft, inBus;
    } variants[] = {
        {"not mixed yet", (float)kRate, false, 0, -1, 1, false, 0, false, false, 384, 0},
        // Then it has read three blocks: the bus plays the seventh.
        {"paused", 44100.f, true, 0, 16, 26, false, 0, false, false, 256, 0},
        {"paused, through a ticking bus", 44100.f, true, 0, 16, 26, false, 0, false, true, 256, 0},
        {"delayed", (float)kRate, true, 4096, -1, 1, true, 0, false, false, 384, 0},
        {"delayed, ticking", (float)kRate, true, 4096, -1, 1, true, 0, true, false, 384, 0},
        // The delay takes the first block of the bus and ends 384 frames
        // into the second: 128 of the 384 left hold the voice.
        {"delay ends in the block", (float)kRate, true, 512 + 384, -1, 5, false, 0, false, false, 384, 128},
        {"delay ends in the block, ticking", (float)kRate, true, 512 + 384, -1, 5, false, 0, true, false, 384, 128},
        // A bus that ticks plays its blocks as one that is heard.
        {"delay ends in the block, the bus ticking", (float)kRate, true, 512 + 384, -1, 5, false, 0, false, true, 384,
         128},
        // The same in the inner bus, which plays the whole block into the
        // outer one: there 128 of the 384 left hold the voice.
        {"delay ends in the block, nested", (float)kRate, true, 512 + 384, -1, 5, true, 0, false, false, 384, 128},
        // The inner bus starts 256 frames into the block of the outer one:
        // the second block of the outer one starts with the last 256 frames
        // of the first block of the inner one, and the 384 frames of it
        // not played yet are the last 128 of them and the first 256 of the
        // second, of which the inner one has 256 left. A voice in both
        // blocks of the inner one is in all 640.
        {"nested, the inner bus delayed", 44100.f, true, 0, -1, 5, true, 256, false, false, 384, 640},
        // Mixed into the first block of the inner one only: in 128.
        {"paused, nested, the inner bus delayed", 44100.f, true, 0, 2, 5, true, 256, false, false, 384, 128},
    };
    for (const auto &v : variants)
    {
        Engine e;
        Sound sound(NOISE, v.rate, 1, 5.0);
        SoLoud::Bus bus, inner;
        bus.mBaseSamplerate = kRate;
        inner.mBaseSamplerate = kRate;
        const SoLoud::handle busHandle =
            v.tickingBus ? e.s.play3d(bus, 0, 0, 0, 0, 0, 0, 0.0005f) : e.s.play(bus);
        if (v.tickingBus)
            e.s.setInaudibleBehavior(busHandle, true, false);
        const SoLoud::handle other = bus.play(sound);
        if (v.nested)
        {
            const SoLoud::handle innerHandle = bus.play(inner, 1, 0, true);
            e.s.setDelaySamples(innerHandle, v.innerDelay);
            e.s.setPause(innerHandle, false);
        }
        SoLoud::Bus &into = v.nested ? inner : bus;
        const SoLoud::handle h = v.ticking ? into.play3d(sound, 0, 0, 0, 0, 0, 0, 0.0005f, true)
                                           : into.play(sound, 1, 0, true);
        if (v.ticking)
            e.s.setInaudibleBehavior(h, true, false);
        e.s.setPreservePitch(h, true, gMode);
        if (v.delay)
            e.s.setDelaySamples(h, v.delay);
        if (v.plays)
            e.s.setPause(h, false);
        if (v.ticking || v.tickingBus)
            e.s.update3dAudio();
        for (int q = 0; q < v.passes; q++)
        {
            if (q == v.pauseAt)
                e.s.setPause(h, true);
            e.s.mix(buf.data(), 128);
        }
        // A count that took a voice for one the bus holds would add some
        // of these frames.
        const double busLeft = voiceBlock(e.s, busHandle).left();
        EXPECT(busLeft == v.busLeft, "%s: %.3f frames of the block of the bus left, %.0f expected", v.name,
               busLeft, v.busLeft);
        const VoiceBlock before = voiceBlock(e.s, h);
        e.s.setRelativePlaySpeed(h, 4.0f);
        const VoiceBlock after = voiceBlock(e.s, h);
        // Its frames not played yet were counted at 1 (the music algorithm
        // gives the speed), and are counted at 4 now.
        const double own = before.left();
        const double inBus = v.inBus * v.rate / kRate;
        const double want = -(4.0 - 1.0) * (own + inBus) / v.rate;
        EXPECT(std::fabs(after.heardShift - before.heardShift - want) <= 1e-12,
               "%s: the change of speed moved what is to come off the position by %.9f ms, %.9f ms due (%.6f "
               "frames of its block, %.6f in the buses)", v.name, (after.heardShift - before.heardShift) * 1000,
               want * 1000, own, inBus);
        EXPECT(!(v.pauseAt >= 0 || (v.delay > 0 && v.delay < 4096)) || own > 0, "%s: nothing left of its own block",
               v.name);
        e.s.stop(other);
    }

    // A voice moved to another bus (Bus::annexSound()): what it gave the
    // bus it left, or the main mix, plays there, and the bus it is moved to
    // has none of it until it mixes it.
    auto recountMoved = [](const char *aName, SoLoud::Soloud &s, SoLoud::handle h, double aInBus) {
        const VoiceBlock before = voiceBlock(s, h);
        s.setRelativePlaySpeed(h, 4.0f);
        const VoiceBlock after = voiceBlock(s, h);
        const double own = before.left();
        const double want = -(4.0 - 1.0) * (own + aInBus) / kRate;
        EXPECT(std::fabs(after.heardShift - before.heardShift - want) <= 1e-12,
               "%s: the change of speed moved what is to come off the position by %.9f ms, %.9f ms due (%.6f "
               "frames of its block, %.6f in the buses)", aName, (after.heardShift - before.heardShift) * 1000,
               want * 1000, own, aInBus);
        return own;
    };
    {
        // From the main mix, its delay ended 1000 frames into a pass of
        // 2048, into a bus that has read no block yet (paused): the main
        // mix keeps none of its output.
        Engine e;
        std::vector<float> big(2 * 2048);
        Sound sound(NOISE, (float)kRate, 1, 5.0);
        const SoLoud::handle h = e.s.play(sound, 1, 0, true);
        e.s.setPreservePitch(h, true, gMode);
        e.s.setDelaySamples(h, 1000);
        e.s.setPause(h, false);
        e.s.mix(big.data(), 2048);
        SoLoud::Bus to;
        to.mBaseSamplerate = kRate;
        e.s.play(to, 1, 0, true);
        to.annexSound(h);
        const double own = recountMoved("moved from the main mix", e.s, h, 0);
        EXPECT(own == 488, "moved from the main mix: %.3f frames of its block left, 488 expected", own);
    }
    // From a bus that has played 128 frames of its second block, all of them
    // from the voice, into a bus started a pass later, which has played all
    // of its first block. Moved while it waits out a delay, it is not in the
    // block the bus it is moved to reads at the next pass: the bus it left
    // still has 256 of its frames to play then. Also inaudible and ticking.
    auto movedToBus = [&](const char *aName, bool aDelayed, bool aTicking) {
        Engine e;
        Sound sound(NOISE, (float)kRate, 1, 5.0);
        SoLoud::Bus from, to;
        from.mBaseSamplerate = kRate;
        to.mBaseSamplerate = kRate;
        const SoLoud::handle fromHandle = e.s.play(from);
        const SoLoud::handle h = aTicking ? from.play3d(sound, 0, 0, 0, 0, 0, 0, 0.0005f, true)
                                          : from.play(sound, 1, 0, true);
        if (aTicking)
            e.s.setInaudibleBehavior(h, true, false);
        e.s.setPreservePitch(h, true, gMode);
        e.s.setPause(h, false);
        if (aTicking)
            e.s.update3dAudio();
        e.s.mix(buf.data(), 128);
        const SoLoud::handle toHandle = e.s.play(to);
        for (int q = 1; q < 5; q++)
            e.s.mix(buf.data(), 128);
        if (aDelayed)
            e.s.setDelaySamples(h, 4096);
        to.annexSound(h);
        if (aDelayed)
            e.s.mix(buf.data(), 128);
        const double fromLeft = voiceBlock(e.s, fromHandle).left(), toLeft = voiceBlock(e.s, toHandle).left();
        const double fromWant = aDelayed ? 256 : 384, toWant = aDelayed ? 384 : 0;
        EXPECT(fromLeft == fromWant && toLeft == toWant,
               "%s: %.3f and %.3f frames left in the blocks of the buses, %.0f and %.0f expected", aName, fromLeft,
               toLeft, fromWant, toWant);
        recountMoved(aName, e.s, h, fromWant);
    };
    movedToBus("moved to another bus", false, false);
    movedToBus("moved while it waits out a delay", true, false);
    movedToBus("moved while it waits out a delay, ticking", true, true);
}

// The position is on what is heard after 40 changes of speed, and after the
// switch has gone off and on again 20 times: what each leaves does not add
// up. A RAMP tells the frame heard at the end, at speed 1 with the switch off.
void testDrift()
{
    for (bool switching : {false, true})
    {
        double least = 0, most = 0;
        for (unsigned int seed = 0; seed < 6; seed++)
        {
            // From 0 to 1, a new one at each call.
            unsigned int calls = 0;
            const auto random = [&]() { return (noiseSample(1000 * seed + calls++) - 0.2f) / 0.3f; };
            Engine e;
            Sound sound(RAMP, (float)kRate, 2, 20.0);
            const SoLoud::handle h = start(e.s, sound, true, 1.5f);
            for (int i = 0; i < 40; i++)
            {
                e.render(3000 + (unsigned int)(4000 * random()));
                if (switching)
                    e.s.setPreservePitch(h, i % 2 != 0, gMode);
                else
                    e.s.setRelativePlaySpeed(h, 0.5f + 1.5f * random());
            }
            e.s.setRelativePlaySpeed(h, 1);
            e.s.setPreservePitch(h, false, gMode);
            std::vector<float> right;
            e.mRight = &right;
            const std::vector<float> left = e.render(40 * kBlock);
            // The next frame, whose place the position is.
            const double heard = left.back() / right.back() * sound.mFrames + 1;
            const double off = e.s.getStreamPosition(h) * 1000 - heard * 1000 / kRate;
            least = std::min(least, off);
            most = std::max(most, off);
        }
        EXPECT(least > -0.2 && most < 0.2, "%s: the position is from %.1f to %.1f ms off what is heard",
               switching ? "20 times off and on again" : "40 changes of speed", least, most);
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
        // The loop region is longer than twice the music algorithm's lead
        // (musicLead()), which keeps the wrap of the error apart from it.
        Sound sound(NOISE, 44100, 1, music() ? 0.6 : 0.3);
        const SoLoud::handle h = e.s.play(sound, 1, 0, true);
        const double loopPoint = 0.05;
        e.s.setLooping(h, true);
        e.s.setLoopPoint(h, loopPoint);
        e.s.setPreservePitch(h, true, gMode);
        e.s.setRelativePlaySpeed(h, speed);
        e.s.setPause(h, false);
        // The position against what is heard (heardSeconds()), wrapped into
        // the loop region. The stretch reads the source ahead, and wraps it
        // up to 31 ms of the sound before the wrap is heard, with the music
        // algorithm up to musicLead(): the position wraps when it is heard.
        const double length = sound.mFrames / 44100.0;
        const double region = length - loopPoint;
        double worst = 0;
        const std::vector<float> out = e.render(3 * kRate, [&](unsigned int frame) {
            const double t = heardSeconds(frame / (double)kRate, speed, 44100);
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
        std::printf("  speed %.1f: the position is up to %.1f ms of the sound from what is heard\n",
                    speed, worst * 1000);
        EXPECT(worst <= 0.0015, "speed %.1f: the position is up to %.1f ms from what is heard",
               speed, worst * 1000);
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
            e.s.setPreservePitch(h, true, gMode);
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
        // The music algorithm spreads a jump of its source over its window:
        // there a wrap without the fade need not step.
        if (!music())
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
        e.s.setPreservePitch(h, true, gMode);
        e.s.setRelativePlaySpeed(h, 0.5f);
        e.s.setPause(h, false);
        if (inaudible)
            e.s.update3dAudio();
        unsigned int endedAt = 0;
        const std::vector<float> out = e.render(3 * kRate, [&](unsigned int frame) {
            if (endedAt == 0 && !e.s.isValidVoiceHandle(h))
                endedAt = frame;
        });
        const double expected = pieceFrames(sound.mFrames, 0.5, kRate);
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
        // twice its length (the music algorithm played its first frames at
        // speed 1); but the frames the stretch had already made longer come
        // out first, and the resampler makes them longer again: up to its
        // output buffer (a block and two periods) more.
        const double expected = pieceFrames(sound.mFrames, 0.5, kRate);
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
    // the data has no fade: bug P18, with or without the switch (the music
    // algorithm fades the end of what it gets itself).
    for (int aligned = 0; aligned < 2; aligned++)
        for (int on = 0; on < 2; on++)
            for (float speed : {0.5f, 1.0f, 1.5f})
            {
                Engine e;
                const unsigned int data = 20 * kBlock + (aligned ? 0 : 300);
                Stream stream(e.s, data);
                const SoLoud::handle h = start(e.s, stream, on != 0, speed);
                const unsigned int runsOut =
                    (unsigned int)(on ? pieceFrames(data, speed, kRate) : data / speed);
                // The music algorithm cuts its output where it is due, within
                // two source frames.
                const int late = on && music() ? 2 + (int)(2 / speed) : 1;
                const std::vector<float> out = e.render(runsOut + 20 * kBlock);
                const char *what = on ? "on" : "off";
                EXPECT(stream.mStarvations > 0, "%s, speed %.1f: the stream ran out", what, speed);
                EXPECT(e.s.getPause(h), "%s, speed %.1f: the voice is paused", what, speed);
                // It played what the stretch held: audio up to about where
                // the data ran out, and no gap before.
                const int last = lastNonSilent(out);
                EXPECT(last >= (int)runsOut - (int)kLongestPeriod - (int)kBlock && last <= (int)runsOut + late,
                       "%s, speed %.1f: plays up to %d, the data lasts to %u", what, speed, last, runsOut);
                const int gaps = silentFrames(out, last - (int)(0.02 * kRate));
                EXPECT(gaps == 0, "%s, speed %.1f: %d silent frames before the data ran out", what, speed, gaps);
                // Without a click: the noise moves by at most 0.3 a frame,
                // scaled by the pan; and its last frames fade to silence,
                // where a cut jumps from at least 0.13 (0.2 panned and
                // scaled) to 0. The music algorithm makes new noise, whose
                // steps are larger (0.30 seen): with it only the fade counts.
                const double step = maxStep(out, (size_t)std::max(1, last - (int)kRate / 10), out.size());
                const bool smooth = (on && music()) || step < 0.3 * 0.71;
                double tail = 0;
                for (int i = std::max(0, last - 4); i <= last; i++)
                    tail = std::max(tail, (double)std::fabs(out[(size_t)i]));
                // The music algorithm fades the end of what it gets itself.
                if (aligned && !(on && music()))
                    KNOWN_BUG("P18", smooth && tail < 0.02,
                              "%s, speed %.1f: a step of %.3f, last frames up to %.3f where the data "
                              "ends with a read", what, speed, step, tail);
                else
                    EXPECT(smooth && tail < 0.02,
                           "%s, speed %.1f: a step of %.3f, last frames up to %.3f where it stops%s",
                           what, speed, step, tail, aligned ? " (the data ends with a read)" : "");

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
                e.s.setPreservePitch(h, true, gMode);
            if (b % 37 == 29)
                e.s.setPreservePitch(h, false);
        });
        // The steepest a tone of f Hz gets, at the highest pitch it has,
        // with room for the crossfades of the stretch.
        const double tone = 0.5 * 0.7072 * 2 * kPi * f * std::max(1.0f, speed) / kRate;
        const double step = maxStep(out, kBlock, out.size());
        EXPECT(step <= 1.5 * tone, "speed %.1f: a step of %.4f, the tone's is %.4f", speed, step, tone);
    }
    // The algorithm changed while it plays: from speech to music without a
    // gap, from music to speech faded out and in, without a step either.
    if (music())
        for (float speed : {0.6f, 1.5f})
        {
            Engine e(SoLoud::Soloud::RESAMPLER_CATMULLROM);
            const double f = 150;
            Sound sound(TONE, 44100, 1, 6.0, f);
            const SoLoud::handle h = start(e.s, sound, true, speed);
            const std::vector<float> out = e.render(4 * kRate, [&](unsigned int frame) {
                const unsigned int b = frame / kBlock;
                if (b % 29 == 7)
                    e.s.setPreservePitch(h, true, SoLoud::TimeStretch::SPEECH);
                if (b % 29 == 21)
                    e.s.setPreservePitch(h, true, SoLoud::TimeStretch::MUSIC);
            });
            const double tone = 0.5 * 0.7072 * 2 * kPi * f / kRate;
            const double step = maxStep(out, kBlock, out.size());
            EXPECT(step <= 1.5 * tone, "speed %.1f, changing mode: a step of %.4f, the tone's is %.4f",
                   speed, step, tone);
            EXPECT(e.s.getPreservePitch(h), "speed %.1f, changing mode: off", speed);
        }
}

void testFormat()
{
    // Unknown format (no channels), then 22050 Hz mono, then 96 kHz with 8
    // channels, then 300 kHz (unsupported: the resampler applies the speed
    // again), then 16 kHz stereo. The steps count the reads of the source.
    // The music mode has no MusicStretch while the format is unknown: it is
    // turned on again once the voice has 22050 Hz mono, and the speech
    // algorithm stretches the formats after it, which that MusicStretch does
    // not fit.
    Engine e;
    Auto source(44100, 0, {{2, 22050, 1}, {40, 96000, 8}, {120, 300000, 2}, {300, 16000, 2}});
    const SoLoud::handle h = e.s.play(source, 1, 0, true);
    EXPECT(e.s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR, "turned on");
    EXPECT(e.s.getPreservePitch(h), "on while the format is unknown");
    e.s.setRelativePlaySpeed(h, 1.5f);
    e.s.setPause(h, false);
    // Each format as the voice had it after a block, the one of the data it
    // reads next, the switch, and the algorithm.
    struct Seen { unsigned int mFrame; float mRate; float mNext; bool mOn; bool mMusic; };
    std::vector<Seen> seen;
    bool again = false;
    const std::vector<float> out = e.render(6 * kRate, [&](unsigned int frame) {
        if (frame == 0)
            return;
        const float rate = e.s.getSamplerate(h);
        if (music() && !again && std::fabs(rate - 22050) < 1)
        {
            again = true;
            EXPECT(e.s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR, "turned on again");
        }
        const Auto::Step *next = source.stepFor(readsOf(e.s, h));
        seen.push_back({frame, rate, next != nullptr ? next->mRate : 0.f, e.s.getPreservePitch(h),
                        usesMusic(e.s, h)});
    });
    // A block counts for a format when the voice has it and reads it next:
    // the switch follows the format of the data the voice reads next
    // (Soloud::keepsPitch_internal()), which after the last read of a format
    // is already the one of the next.
    auto saw = [&](float aRate, bool aOn) {
        for (const Seen &x : seen)
            if (std::fabs(x.mRate - aRate) < 1 && std::fabs(x.mNext - aRate) < 1 && x.mOn == aOn)
                return true;
        return false;
    };
    auto sawMusic = [&](float aRate) {
        for (const Seen &x : seen)
            if (std::fabs(x.mRate - aRate) < 1 && x.mMusic)
                return true;
        return false;
    };
    EXPECT(saw(22050, true), "22050 Hz mono: on");
    EXPECT(saw(96000, true), "96 kHz, 8 channels: on");
    EXPECT(saw(300000, false) && !saw(300000, true), "300 kHz: no effect");
    EXPECT(saw(16000, true), "16 kHz stereo: on again");
    EXPECT(sawMusic(22050) == music(), "22050 Hz mono: the music algorithm %s",
           music() ? "never" : "in the speech mode");
    EXPECT(!sawMusic(96000) && !sawMusic(16000), "the music algorithm in a format its MusicStretch "
           "does not fit");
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
    // the rest of the block is resampled at the new rate. The stream has
    // decoded its first data before the voice reads it (mPublished): the
    // music mode makes its MusicStretch for that format, which the voice
    // does not have yet.
    for (float speed : {0.7f, 1.5f, 2.5f})
    {
        Engine e;
        Auto source(44100, 0, {{2, 22050, 1}});
        source.mPublished = true;
        const SoLoud::handle h = start(e.s, source, true, speed);
        const std::vector<float> out = e.render(8 * kBlock);
        EXPECT(usesMusic(e.s, h) == music(), "speed %.1f: the music algorithm %s", speed,
               music() ? "not used" : "in the speech mode");
        size_t first = 0;
        while (first < out.size() && std::fabs(out[first]) < 1e-6f)
            first++;
        const double measured = frequency(out, first, first + 1000);
        EXPECT(std::fabs(measured / 300 - 1) < 0.03, "speed %.1f: %.1f Hz from the first frame, want 300",
               speed, measured);
    }
}

void testDataGone()
{
    // A source that takes its format from its data, whose voice keeps its
    // pitch at speed 1.5: its data comes under 8 kHz, which the switch has
    // no effect on, then is gone, as after a reset of a stream, and comes
    // again at 44.1 kHz. Without data the switch is on, and set again it is
    // taken, as on a voice that has no data yet; with the new data it is on
    // before the voice reads it, and keeps the pitch of the tone.
    Engine e;
    Auto source(44100, 2, {{2, 4000, 1}});
    const SoLoud::handle h = start(e.s, source, true, 1.5f);
    e.render(kRate / 4);
    EXPECT(!e.s.getPreservePitch(h), "data under 8 kHz: no effect");
    EXPECT(e.s.setPreservePitch(h, true, gMode) == SoLoud::NOT_IMPLEMENTED,
           "data under 8 kHz: refused when set again");
    source.mSteps.push_back({readsOf(e.s, h), 0, 0});
    EXPECT(e.s.getPreservePitch(h), "its data gone: on");
    EXPECT(e.s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR, "its data gone: taken when set again");
    e.render(4 * kBlock);
    EXPECT(e.s.getPreservePitch(h), "its data gone, the voice reading: on");
    source.mSteps.push_back({readsOf(e.s, h), 44100, 2});
    EXPECT(e.s.getPreservePitch(h), "data at 44.1 kHz the voice has not read: on");
    EXPECT(e.s.setPreservePitch(h, true, gMode) == SoLoud::SO_NO_ERROR,
           "data at 44.1 kHz the voice has not read: taken when set again");
    const std::vector<float> out = e.render(kRate);
    EXPECT(e.s.getPreservePitch(h), "data at 44.1 kHz read: on");
    EXPECT(usesMusic(e.s, h) == music(), "data at 44.1 kHz read: the music algorithm %s",
           music() ? "not used" : "in the speech mode");
    const double measured = frequency(out, kRate / 4, kRate);
    EXPECT(std::fabs(measured / 300 - 1) < 0.03, "data at 44.1 kHz: %.1f Hz, want 300", measured);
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
            e.s.setPreservePitch(h, true, gMode);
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
    explicit Ring(unsigned int aAheadFrames = 4096)
    {
        s.setRenderAheadConfig(512, aAheadFrames);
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
    // Played through a bus at 44.1 kHz, which reads a block of its own as it
    // needs one: the shift of a whole block of the bus comes at once
    // (testRetroBus places a change where some of it waits to come off the
    // position).
    Sound viaBus(NOISE, 48000, 1, 20.0);
    for (Sound *x : {&a, &b, &c, &shortSound, &later, &plain, &silent, &viaBus})
        x->mRestorable = true;
    SoLoud::EchoFilter echo;
    echo.setParams(0.03f, 0.5f);
    c.setFilter(0, &echo);
    SoLoud::Bus bus[2];

    SoLoud::handle ha[2], hb[2], hc[2], hs[2], hl[2] = {0, 0}, hp[2], hu[2] = {0, 0};
    for (int r = 0; r < 2; r++)
    {
        SoLoud::Soloud &s = rings[r]->s;
        ha[r] = start(s, a, true, 1.5f);
        hb[r] = start(s, b, true, 0.6f);
        hc[r] = start(s, c, true, 2.2f);
        hs[r] = start(s, shortSound, true, 0.8f);
        hp[r] = start(s, plain, false, 1.3f);
        bus[r].mBaseSamplerate = 44100;
        s.play(bus[r]);
    }
    int rounds = 0, rolledBack = 0, differ = 0, heardDiffer = 0, firstDiffer = -1;
    int positionsDiffer = 0, firstPositionDiffer = -1;
    double positionOff = 0;
    long allocations = -1;
    for (int round = 0; round < 60; round++)
    {
        for (int r = 0; r < 2; r++)
        {
            SoLoud::Soloud &s = rings[r]->s;
            switch (round)
            {
            case 3: s.fadeRelativePlaySpeed(ha[r], 0.7f, 0.15); break;
            case 6:
                hl[r] = start(s, later, true, 1.7f);
                hu[r] = bus[r].play(viaBus, 1, 0, true);
                s.setPreservePitch(hu[r], true, gMode);
                s.setRelativePlaySpeed(hu[r], 3.0f);
                s.setPause(hu[r], false);
                break;
            case 9: s.setRelativePlaySpeed(hb[r], 1.9f); break;
            case 12: s.setPause(hc[r], true); break;
            case 14: s.setPause(hc[r], false); break;
            case 17: s.stop(hb[r]); break;
            case 20: s.setPreservePitch(ha[r], false); break;
            case 24: s.setPreservePitch(ha[r], true, gMode); break;
            case 27: s.oscillateRelativePlaySpeed(hl[r], 0.5f, 2.5f, 0.3); break;
            case 31: s.setRelativePlaySpeed(hc[r], 0.45f); break;
            case 33: s.setRelativePlaySpeed(hu[r], 0.6f); break;
            case 36: s.setRelativePlaySpeed(hu[r], 3.0f); break;
            default: break;
            }
        }
        // Steady rounds: the checkpoints refill the snapshots they have.
        const bool count = round >= 40;
        if (count)
            countAllocations(true);
        ref.topUp();
        rig.topUp();
        if (count)
            countAllocations(false);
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
        // And the positions: the checkpoint holds what the stretch moves
        // them by that has not been added yet.
        for (SoLoud::handle *hh : {ha, hc, hl, hp, hu})
        {
            if (hh[0] == 0)
                continue;
            const double off = std::fabs(ref.s.getStreamPosition(hh[0]) - rig.s.getStreamPosition(hh[1]));
            positionOff = std::max(positionOff, off);
            if (off > 1e-9)
            {
                positionsDiffer++;
                if (firstPositionDiffer < 0)
                    firstPositionDiffer = round;
            }
        }
        if (round == 40)
            gAllocations.store(0);
    }
    allocations = gAllocations.load();
    EXPECT(differ == 0, "%d of %d windows mixed again differ from the reference, first in round %d",
           differ, rounds, firstDiffer);
    EXPECT(heardDiffer == 0, "in %d of %d rounds the frames heard before the rollback differ, "
           "first in round %d", heardDiffer, rounds, firstDiffer);
    EXPECT(positionsDiffer == 0, "%d positions differ from the reference after the rollbacks, by up to %.3f ms, "
           "first in round %d", positionsDiffer, positionOff * 1000, firstPositionDiffer);
    EXPECT(rolledBack >= rounds * 3 / 4, "only %d of %d inaudible plays rolled back", rolledBack,
           rounds);
    EXPECT(rig.s.getPreservePitch(ha[1]) && rig.s.getPreservePitch(hc[1]) &&
               rig.s.getPreservePitch(hl[1]) && rig.s.getPreservePitch(hu[1]),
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
// (Soloud::setPause()): both make it with nothing ahead, and so are the
// oscillations, which the engine does not replay. The tone of `c` has no
// whole period in frames (228.6), so a speed change shows in what the speech
// algorithm makes of it too.
void testRetro()
{
    Ring now, retro;
    Ring *rings[2] = {&now, &retro};
    Sound a(NOISE, 44100, 2, 20.0), b(TONE, 22050, 1, 20.0, 300), c(TONE, 48000, 1, 20.0, 210);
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
                           "", "", "a stop", "", "a speed change after a resume", ""};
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
            case 12: s.setRelativePlaySpeed(hc[r], 0.8f); break;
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

// A change placed at the playhead counts again the frames not played yet of
// a voice played through a bus from what the checkpoint there puts back:
// where the output of the voice is in the stream of the bus
// (AudioSourceInstance::mBusRunStart), and how much of its block the bus has
// played. Not from what the mix ahead left: the same positions as when the
// change is made with nothing ahead. `now` and `retro` as in testRetro, with
// three voices through a bus at 44.1 kHz, each started with a delay. At the
// playhead (4096 frames, the bus at its frame 3763.2, in the block from
// 3584) one still waits, and the mix ahead mixes it; the delay of another
// ended in that block, at its frame 3900. Both get a change of speed. The
// checkpoint also puts back what waits to come off a position
// (mHeardCarry): the third voice plays at 32x in the first output latency of
// its piece, heard at speed 1, and with the two blocks the bus reads in the
// quantum, more is to come off its position than the quantum moves it on
// (music only). Its position is checked too.
void testRetroBus()
{
    Ring now, retro;
    Ring *rings[2] = {&now, &retro};
    Sound sound(NOISE, 48000, 1, 20.0);
    sound.mRestorable = true;
    SoLoud::Bus bus[2];
    SoLoud::handle hbus[2], waits[2], starts[2], carries[2];
    for (int r = 0; r < 2; r++)
    {
        SoLoud::Soloud &s = rings[r]->s;
        bus[r].mBaseSamplerate = 44100;
        hbus[r] = s.play(bus[r]);
        auto delayed = [&](unsigned int aDelay, float aSpeed) {
            const SoLoud::handle h = bus[r].play(sound, 1, 0, true);
            s.setPreservePitch(h, true, gMode);
            s.setRelativePlaySpeed(h, aSpeed);
            s.setDelaySamples(h, aDelay);
            s.setPause(h, false);
            return h;
        };
        waits[r] = delayed(5000, 1.0f);
        starts[r] = delayed(3900, 1.0f);
        carries[r] = delayed(1500, 32.0f);
    }
    now.topUp();
    retro.topUp();
    const unsigned int n = now.available();
    EXPECT(n == 4096 && n == retro.available() && now.read(n) == retro.read(n),
           "the rings play differently before the change (%u frames)", n);
    // Here the playhead is a checkpoint of both: `retro` mixes ahead.
    retro.topUp();
    const VoiceBlock busAt = voiceBlock(now.s, hbus[0]), busAhead = voiceBlock(retro.s, hbus[1]);
    const VoiceBlock waitsAt = voiceBlock(now.s, waits[0]), waitsAhead = voiceBlock(retro.s, waits[1]);
    const VoiceBlock startsAt = voiceBlock(now.s, starts[0]), startsAhead = voiceBlock(retro.s, starts[1]);
    const VoiceBlock carriesAt = voiceBlock(now.s, carries[0]), carriesAhead = voiceBlock(retro.s, carries[1]);
    const bool waitsInBusAt = waitsAt.busRunOf == hbus[0] && waitsAt.busRunEnd > busAt.blockFrom();
    const bool waitsInBusAhead = waitsAhead.busRunOf == hbus[1] && waitsAhead.busRunEnd > busAhead.blockFrom();
    EXPECT(!waitsInBusAt && waitsInBusAhead,
           "the voice that waits is in the block the bus plays at the playhead (%d), or not in the one it "
           "plays at the write head (%d): the case shows nothing", waitsInBusAt, waitsInBusAhead);
    const double played = 512 - busAt.left();
    const bool startsInBusAt = startsAt.busRunOf == hbus[0] && startsAt.busRunEnd > busAt.blockFrom() &&
                               startsAt.busRunStart >= busAt.blockFrom();
    const double startsFrom = (double)(startsAt.busRunStart - busAt.blockFrom());
    EXPECT(startsInBusAt && startsFrom > played && startsAhead.busRunStart < busAhead.blockFrom(),
           "the voice whose delay ended: in the block the bus plays %d, from its frame %.0f, the bus at %.1f, "
           "from before the block at the write head %d: the case shows nothing", startsInBusAt, startsFrom,
           played, startsAhead.busRunStart < busAhead.blockFrom());
    EXPECT(!music() || (carriesAt.heardCarry < 0 && carriesAhead.heardCarry != carriesAt.heardCarry),
           "the voice at 32x: %.3f ms to come off its position at the playhead, %.3f ms at the write head: "
           "the case shows nothing", carriesAt.heardCarry * 1000, carriesAhead.heardCarry * 1000);
    for (int r = 0; r < 2; r++)
    {
        rings[r]->s.setRelativePlaySpeed(waits[r], 2.5f);
        rings[r]->s.setRelativePlaySpeed(starts[r], 2.5f);
    }
    now.topUp();
    const unsigned int m = now.available();
    EXPECT(m == retro.available() && now.read(m) == retro.read(m),
           "the changes placed at the playhead differ from the same changes made with nothing ahead");
    const char *const names[] = {"the voice that waits", "the voice whose delay ended", "the voice at 32x"};
    const SoLoud::handle *voices[] = {waits, starts, carries};
    for (int i = 0; i < 3; i++)
    {
        const double at = now.s.getStreamPosition(voices[i][0]), ahead = retro.s.getStreamPosition(voices[i][1]);
        EXPECT(std::fabs(at - ahead) <= 1e-9,
               "%s: the position %.3f ms off the one with the change made with nothing ahead", names[i],
               (ahead - at) * 1000);
    }
}

// A change placed at the playhead counts the frames not played yet of a
// voice moved to another bus (Bus::annexSound()) from what the checkpoint
// there puts back: what it gave the bus it left, which still plays it, and
// not the bus the mix ahead has it in (AudioSourceInstance::mBusRunOf).
// `now` and `retro` as in testRetro. The bus it leaves runs at 2 kHz: its
// first block lasts 12288 frames of the mix, and at the playhead (8192)
// 4096 of them, all of the voice, are left to play. The voice waits out a
// delay in the bus it is moved to until 2048 frames after the playhead.
void testRetroMoved()
{
    Ring now, retro;
    Ring *rings[2] = {&now, &retro};
    Sound sound(NOISE, 48000, 1, 20.0);
    sound.mRestorable = true;
    SoLoud::Bus from[2], to[2];
    SoLoud::handle hfrom[2], hto[2], h[2];
    for (int r = 0; r < 2; r++)
    {
        SoLoud::Soloud &s = rings[r]->s;
        from[r].mBaseSamplerate = 2000;
        to[r].mBaseSamplerate = 48000;
        hfrom[r] = s.play(from[r]);
        hto[r] = s.play(to[r]);
        h[r] = from[r].play(sound, 1, 0, true);
        s.setPreservePitch(h[r], true, gMode);
        s.setPause(h[r], false);
    }
    for (int round = 0; round < 2; round++)
    {
        for (int r = 0; r < 2; r++)
        {
            rings[r]->topUp();
            rings[r]->read(rings[r]->available());
        }
        if (round > 0)
            break;
        for (int r = 0; r < 2; r++)
        {
            rings[r]->s.setDelaySamples(h[r], 4096 + 2048);
            to[r].annexSound(h[r]);
        }
    }
    // Here the playhead is a checkpoint of both: `retro` mixes ahead.
    retro.topUp();
    const VoiceBlock fromAt = voiceBlock(now.s, hfrom[0]);
    const VoiceBlock at = voiceBlock(now.s, h[0]), ahead = voiceBlock(retro.s, h[1]);
    EXPECT(at.busRunOf == hfrom[0] && at.busRunEnd > fromAt.blockFrom() && fromAt.left() > 0,
           "at the playhead the voice is not in the block the bus it left plays (of %u, to %llu, %.1f frames "
           "left): the case shows nothing", at.busRunOf, at.busRunEnd, fromAt.left());
    EXPECT(ahead.busRunOf == hto[1] && ahead.busRunStart >= 8192,
           "at the write head the voice is not in the bus it was moved to (of %u, from %llu): the case shows "
           "nothing", ahead.busRunOf, ahead.busRunStart);
    for (int r = 0; r < 2; r++)
        rings[r]->s.setRelativePlaySpeed(h[r], 2.5f);
    now.topUp();
    const unsigned int m = now.available();
    EXPECT(m == retro.available() && now.read(m) == retro.read(m),
           "the change placed at the playhead differs from the same change made with nothing ahead");
    const double posAt = now.s.getStreamPosition(h[0]), posAhead = retro.s.getStreamPosition(h[1]);
    EXPECT(std::fabs(posAt - posAhead) <= 1e-9,
           "the position %.3f ms off the one with the change made with nothing ahead", (posAhead - posAt) * 1000);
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
        countAllocations(true);
        ring.topUp();
        countAllocations(false);
        ring.read(1024);
    }
    const long allocations = gAllocations.load();
    EXPECT(allocations == 0, "%ld allocations after a speed change", allocations);
    EXPECT(s.getPreservePitch(h), "the switch is off");
}

// With the render-ahead ring each checkpoint keeps a snapshot of the
// MusicStretch of a voice (about 500 KB in stereo at 48 kHz), which the
// audio thread takes from the spares: setPreservePitch() makes them before,
// for all the voices of a format together. The mix allocates nothing when
// voices get the switch in the same window, one by one or as a group, when
// they have two formats (the spares of one lie above those of the other),
// and when a voice goes back to the music algorithm after another voice has
// taken the snapshots it gave back meanwhile, or after they were lost.
// The speech mode has no
// MusicStretch: the case runs with the music mode only.
void testSparesMany()
{
    if (!music())
        return;
    const unsigned int kMusic = SoLoud::TimeStretch::MUSIC, kSpeech = SoLoud::TimeStretch::SPEECH;
    // The sounds of a block come after its ring, which they must not
    // outlive (their destructor stops their voices in it).
    struct Sounds
    {
        Sound a{TONE, 48000, 2, 30.0, 220}, b{TONE, 44100, 2, 30.0, 330};
        Sounds()
        {
            a.mRestorable = true;
            b.mRestorable = true;
        }
    };
    // Mixes and reads aRounds quanta, and gives the allocations of the mix.
    auto mix = [](Ring &aRing, int aRounds) {
        gAllocations.store(0);
        for (int i = 0; i < aRounds; i++)
        {
            countAllocations(true);
            aRing.topUp();
            countAllocations(false);
            aRing.read(1024);
        }
        return gAllocations.load();
    };
    // The voices play for a while first, with the switch off: the
    // checkpoints have the snapshots of their sources.
    auto play = [&](Ring &aRing, Sound &aSound) {
        const SoLoud::handle h = aRing.s.play(aSound);
        aRing.s.setRelativePlaySpeed(h, 1.5f);
        return h;
    };
    {
        Ring ring;
        Sounds sounds;
        Sound &a = sounds.a;
        const SoLoud::handle h1 = play(ring, a), h2 = play(ring, a);
        mix(ring, 20);
        ring.s.setPreservePitch(h1, true, kMusic);
        ring.s.setPreservePitch(h2, true, kMusic);
        const long n = mix(ring, 30);
        EXPECT(n == 0, "two voices of a format, one after the other: %ld allocations", n);
        EXPECT(usesMusic(ring.s, h1) && usesMusic(ring.s, h2), "two voices of a format: not the music algorithm");
    }
    {
        Ring ring;
        Sounds sounds;
        Sound &a = sounds.a;
        const SoLoud::handle g = ring.s.createVoiceGroup();
        SoLoud::handle h[3];
        for (SoLoud::handle &x : h)
        {
            x = play(ring, a);
            ring.s.addVoiceToGroup(g, x);
        }
        mix(ring, 20);
        ring.s.setPreservePitch(g, true, kMusic);
        const long n = mix(ring, 30);
        EXPECT(n == 0, "a group of three voices: %ld allocations", n);
        EXPECT(usesMusic(ring.s, h[0]) && usesMusic(ring.s, h[1]) && usesMusic(ring.s, h[2]),
               "a group of three voices: not the music algorithm");
        ring.s.destroyVoiceGroup(g);
    }
    {
        Ring ring;
        Sounds sounds;
        Sound &a = sounds.a, &b = sounds.b;
        const SoLoud::handle hb = play(ring, b), h1 = play(ring, a), h2 = play(ring, a);
        mix(ring, 20);
        for (SoLoud::handle x : {hb, h1, h2})
            ring.s.setPreservePitch(x, true, kMusic);
        const long n = mix(ring, 30);
        EXPECT(n == 0, "voices of two formats: %ld allocations", n);
        EXPECT(usesMusic(ring.s, hb) && usesMusic(ring.s, h1) && usesMusic(ring.s, h2),
               "voices of two formats: not the music algorithm");
    }
    {
        Ring ring;
        Sounds sounds;
        Sound &a = sounds.a;
        const SoLoud::handle h1 = play(ring, a), h2 = play(ring, a);
        mix(ring, 20);
        ring.s.setPreservePitch(h1, true, kMusic);
        mix(ring, 20);
        // Its snapshots go back to the spares as those of its speech
        // algorithm come (made by the mix, as small as a filter's), and the
        // other voice gets the switch.
        ring.s.setPreservePitch(h1, true, kSpeech);
        mix(ring, 20);
        ring.s.setPreservePitch(h2, true, kMusic);
        mix(ring, 20);
        ring.s.setPreservePitch(h1, true, kMusic);
        const long n = mix(ring, 30);
        EXPECT(n == 0, "back to the music algorithm: %ld allocations", n);
        EXPECT(usesMusic(ring.s, h1) && usesMusic(ring.s, h2), "back to the music algorithm: not used");
    }
    {
        // The spares lost meanwhile (a group of them that is full deletes
        // what it is given): back to the music algorithm, the voice makes
        // them again.
        Ring ring;
        Sounds sounds;
        const SoLoud::handle h1 = play(ring, sounds.a);
        mix(ring, 20);
        ring.s.setPreservePitch(h1, true, kMusic);
        mix(ring, 20);
        ring.s.setPreservePitch(h1, true, kSpeech);
        mix(ring, 20);
        ring.s.lockAudioMutex_internal();
        ring.s.mFilterSnapshotSpares.clear();
        ring.s.unlockAudioMutex_internal();
        ring.s.setPreservePitch(h1, true, kMusic);
        const long n = mix(ring, 30);
        EXPECT(n == 0, "back to the music algorithm, the spares lost: %ld allocations", n);
        EXPECT(usesMusic(ring.s, h1), "back to the music algorithm, the spares lost: not used");
    }
}

// A voice that has the switch in the music mode with no MusicStretch (the
// format of its data was not known then) stretches with the speech
// algorithm. Turned on again once the format is known, it gets its
// MusicStretch: what it plays changes as with a new mode, and no checkpoint
// that holds the voice as it was can be restored (a rollback to one would
// put the speech algorithm back, and change algorithm there, earlier than it
// was heard).
void testInstall()
{
    if (!music())
        return;
    Ring ring;
    SoLoud::Soloud &s = ring.s;
    Auto source(44100, 0, {{2, 48000, 2}});
    source.mRestorable = true;
    const SoLoud::handle h = s.play(source, 1, 0, true);
    s.setRelativePlaySpeed(h, 1.5f);
    EXPECT(s.setPreservePitch(h, true, SoLoud::TimeStretch::MUSIC) == SoLoud::SO_NO_ERROR, "turned on");
    s.setPause(h, false);
    for (int i = 0; i < 20; i++)
    {
        ring.topUp();
        ring.read(1024);
    }
    // The checkpoints that hold the voice and can be restored.
    auto restorable = [&]() {
        s.lockAudioMutex_internal();
        const int slot = s.getVoiceFromHandle_internal(h);
        int n = 0;
        for (const SoLoud::MixCheckpoint &cp : s.mCheckpointPool)
        {
            if (cp.mSerial == 0 || !cp.mRestorable || slot < 0)
                continue;
            for (const SoLoud::CheckpointVoice &v : cp.mVoices)
                if (v.mSlot == (unsigned int)slot && v.mPlayIndex == s.mVoice[slot]->mPlayIndex)
                {
                    n++;
                    break;
                }
        }
        s.unlockAudioMutex_internal();
        return n;
    };
    EXPECT(!usesMusic(s, h), "the music algorithm with no MusicStretch");
    EXPECT(restorable() > 0, "no checkpoint holds the voice before it gets its MusicStretch");
    EXPECT(s.setPreservePitch(h, true, SoLoud::TimeStretch::MUSIC) == SoLoud::SO_NO_ERROR, "turned on again");
    const int left = restorable();
    EXPECT(left == 0, "%d checkpoints that hold the voice as it was can be restored", left);
    for (int i = 0; i < 4; i++)
    {
        ring.topUp();
        ring.read(1024);
    }
    EXPECT(usesMusic(s, h), "the MusicStretch not used");
}

// Mixes and reads aRounds quanta of the ring, and gives the allocations of
// the mix.
long mixCounted(Ring &aRing, int aRounds)
{
    gAllocations.store(0);
    for (int i = 0; i < aRounds; i++)
    {
        countAllocations(true);
        aRing.topUp();
        countAllocations(false);
        aRing.read(1024);
    }
    return gAllocations.load();
}

// A voice of a restorable source makes the snapshots of its source in the
// mix, one for each checkpoint it is written in (captureSourceState()),
// unless the spares have some: the checkpoints give them back once the
// voice has ended, for the next voices. Plays aVoices voices of aSound,
// stops them, and mixes until their snapshots are spares: that many voices
// of aSound playing together next allocate nothing in the mix.
void warmUp(Ring &aRing, SoLoud::AudioSource &aSound, int aVoices = 1)
{
    std::vector<SoLoud::handle> v;
    for (int i = 0; i < aVoices; i++)
        v.push_back(aRing.s.play(aSound));
    mixCounted(aRing, 20);
    for (const SoLoud::handle h : v)
        aRing.s.stop(h);
    mixCounted(aRing, 20);
}

// The snapshots of MusicStretches of a format: in the spares, those the
// checkpoints and the journal hold for voices that play, and for voices that
// have ended.
struct MusicSnapshots
{
    unsigned int mSpares;
    unsigned int mHeld;
    unsigned int mEnded;
};

// Marks the spares that are snapshots of MusicStretches of a format with
// aMark, in a field a new one has as IDLE and a capture overwrites, and
// gives how many have aMark now: those of them still there, however the
// allocator reuses the memory of those deleted. aMark 0 counts without
// marking.
unsigned int markMusicSpares(SoLoud::Soloud &s, float aRate, unsigned int aChannels, int aMark, bool aSet)
{
    unsigned int n = 0;
    s.lockAudioMutex_internal();
    s.mFilterSnapshotSpares.find([&](SoLoud::FilterStateSnapshot *x) {
        if (!SoLoud::MusicStretch::isSnapshot(x))
            return false;
        SoLoud::MusicStretchSnapshot *m = static_cast<SoLoud::MusicStretchSnapshot *>(x);
        if (m->mSamplerate != aRate || m->mChannels != aChannels)
            return false;
        if (aSet)
            m->mState = aMark;
        n += m->mState == aMark ? 1 : 0;
        return false;
    });
    s.unlockAudioMutex_internal();
    return n;
}

// soloud_test::waitBarrierReached() with a bound, which it does not have: a
// helper thread waits for the barrier and reports back. On a timeout the run
// ends here, as the helper stays blocked.
void waitBarrierReachedOrEnd(soloud_test::DeviceBarrier aBarrier, const char *aWhy)
{
    struct State
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool reached = false;
    };
    auto state = std::make_shared<State>();
    std::thread([aBarrier, state] {
        soloud_test::waitBarrierReached(aBarrier);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->reached = true;
        }
        state->cv.notify_all();
    }).detach();
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->cv.wait_for(lock, std::chrono::seconds(30), [&] { return state->reached; }))
    {
        std::fprintf(stderr, "  FAIL: %s\n  Ending the run here.\n", aWhy);
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(1);
    }
}

MusicSnapshots musicSnapshots(SoLoud::Soloud &s, float aRate, unsigned int aChannels)
{
    auto of = [&](const SoLoud::FilterStateSnapshot *x) {
        if (!SoLoud::MusicStretch::isSnapshot(x))
            return false;
        const SoLoud::MusicStretchSnapshot *m = static_cast<const SoLoud::MusicStretchSnapshot *>(x);
        return m->mSamplerate == aRate && m->mChannels == aChannels;
    };
    MusicSnapshots n = {0, 0, 0};
    auto add = [&](unsigned int aSlot, unsigned int aPlayIndex) {
        const bool live = aSlot < s.mHighestVoice && s.mVoice[aSlot] != nullptr &&
                          s.mVoice[aSlot]->mPlayIndex == aPlayIndex;
        (live ? n.mHeld : n.mEnded)++;
    };
    s.lockAudioMutex_internal();
    n.mSpares = s.mFilterSnapshotSpares.count(of);
    for (const SoLoud::MixCheckpoint &cp : s.mCheckpointPool)
        for (const SoLoud::CheckpointVoice &v : cp.mVoices)
            if (of(v.mStretchState))
                add(v.mSlot, v.mPlayIndex);
    for (const SoLoud::RetroJournalEntry &e : s.mRetroJournal)
        if (e.mType == SoLoud::RetroJournalEntry::BIRTH && of(e.mBirth.mStretchState))
            add(e.mSlot, e.mPlayIndex);
    s.unlockAudioMutex_internal();
    return n;
}

// Each call counts the snapshots the spares lack for the voices of the
// format, makes them with the audio mutex released, and counts again as it
// gives the voice its MusicStretch: a call for another voice made meanwhile
// changes what they lack. Here the spares have a few snapshots, fewer than a
// voice needs. The first call makes the rest for its voice, and waits (test
// barrier musicSparesMade) while the second call gives its voice a
// MusicStretch, and the spares the snapshots it lacks; those the first call
// counted for itself among them. The first call must then make more. The mix
// allocates nothing.
void testSparesRace()
{
    if (!music())
        return;
    const unsigned int kMusic = SoLoud::TimeStretch::MUSIC;
    Ring ring;
    Sound a(TONE, 48000, 2, 30.0, 220);
    a.mRestorable = true;
    SoLoud::Soloud &s = ring.s;
    const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
    const SoLoud::handle h1 = s.play(a), h2 = s.play(a);
    s.setRelativePlaySpeed(h1, 1.5f);
    s.setRelativePlaySpeed(h2, 1.5f);
    mixCounted(ring, 20);
    {
        SoLoud::MusicStretch maker;
        maker.init(48000, 2, true);
        s.lockAudioMutex_internal();
        s.mFilterSnapshotSpares.clear();
        for (int i = 0; i < 3; i++)
            s.mFilterSnapshotSpares.give(maker.newSnapshot());
        s.unlockAudioMutex_internal();
    }
    using soloud_test::DeviceBarrier;
    soloud_test::armBarrier(DeviceBarrier::musicSparesMade);
    SoLoud::result r1 = SoLoud::UNKNOWN_ERROR;
    std::thread first([&] { r1 = s.setPreservePitch(h1, true, kMusic); });
    waitBarrierReachedOrEnd(DeviceBarrier::musicSparesMade, "the first call never made snapshots for its voice");
    const SoLoud::result r2 = s.setPreservePitch(h2, true, kMusic);
    soloud_test::releaseBarrier(DeviceBarrier::musicSparesMade);
    first.join();
    EXPECT(r1 == SoLoud::SO_NO_ERROR && r2 == SoLoud::SO_NO_ERROR, "results %d and %d", (int)r1, (int)r2);
    const MusicSnapshots n = musicSnapshots(s, 48000, 2);
    EXPECT(n.mSpares + n.mHeld + n.mEnded == 2 * perVoice, "%u snapshots for two voices, %u wanted",
           n.mSpares + n.mHeld + n.mEnded, 2 * perVoice);
    const long allocations = mixCounted(ring, 30);
    EXPECT(allocations == 0, "%ld allocations", allocations);
    EXPECT(usesMusic(s, h1) && usesMusic(s, h2), "not the music algorithm");
}

// The snapshots of the MusicStretches of the voices that have ended come
// back to the spares, for the next voices of their format. The next call to
// setPreservePitch() frees those no voice needs: all of a format no voice
// has any more, however many formats the spares hold, and of a format, those
// beyond one for each checkpoint and two more for each of its voices, which
// keep the ones they have. Those that voices which have ended still hold come
// back only as the checkpoints are written again, the oldest first: a voice
// that starts meanwhile gets its own. The spares have room for
// MUSIC_SNAPSHOT_ROOM of them, all formats together, those the checkpoints
// hold included: a voice that would need more gets no MusicStretch
// (OUT_OF_MEMORY), rather than have the audio thread allocate them.
void testSparesFree()
{
    if (!music())
        return;
    const unsigned int kMusic = SoLoud::TimeStretch::MUSIC;
    // A voice of aSound with the music algorithm at speed 1.5, from the
    // write head of the ring (turned on while paused: the switch takes
    // effect after the audio already mixed, a resume at the write head).
    auto start = [&](Ring &aRing, Sound &aSound) {
        const SoLoud::handle h = aRing.s.play(aSound, 1, 0, true);
        aRing.s.setRelativePlaySpeed(h, 1.5f);
        EXPECT(aRing.s.setPreservePitch(h, true, kMusic) == SoLoud::SO_NO_ERROR, "turned on");
        aRing.s.setPause(h, false);
        return h;
    };
    // Sounds of 0.05 s, until they have ended and their snapshots are back
    // in the spares.
    auto playShort = [&](Ring &aRing, Sound &aSound, int aCount) {
        const unsigned int before = aRing.s.getActiveVoiceCount();
        for (int i = 0; i < aCount; i++)
            start(aRing, aSound);
        mixCounted(aRing, 60);
        EXPECT(aRing.s.getActiveVoiceCount() == before, "the short sounds have not ended");
    };
    {
        // A format no voice has any more: the voice of another format,
        // turned on again, frees them. The journal keeps the snapshots of
        // the births of the voices that have ended until it drops the
        // entries, at its next change once they are out of the window: a
        // later call frees those too.
        Ring ring;
        Sound shortA(TONE, 48000, 2, 0.05, 220), b(TONE, 44100, 2, 30.0, 330);
        shortA.mRestorable = true;
        b.mRestorable = true;
        SoLoud::Soloud &s = ring.s;
        const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
        mixCounted(ring, 4);
        const SoLoud::handle hb = start(ring, b);
        playShort(ring, shortA, 3);
        const MusicSnapshots before = musicSnapshots(s, 48000, 2);
        EXPECT(before.mSpares + before.mEnded == 3 * perVoice && before.mHeld == 0 && before.mEnded <= 3,
               "the voices that ended left %u spares, and %u held, %u for voices that play, %u wanted",
               before.mSpares, before.mEnded, before.mHeld, 3 * perVoice);
        EXPECT(s.setPreservePitch(hb, true, kMusic) == SoLoud::SO_NO_ERROR, "turned on again");
        const MusicSnapshots after = musicSnapshots(s, 48000, 2);
        EXPECT(after.mSpares + after.mHeld == 0 && after.mEnded == before.mEnded,
               "%u spares and %u held of a format no voice has, %u for the births", after.mSpares, after.mHeld,
               after.mEnded);
        const MusicSnapshots kept = musicSnapshots(s, 44100, 2);
        EXPECT(kept.mSpares + kept.mHeld == perVoice, "the voice of the other format has %u snapshots, %u wanted",
               kept.mSpares + kept.mHeld, perVoice);
        // A change the journal records drops the entries of the births.
        s.setRelativePlaySpeed(hb, 1.4f);
        EXPECT(s.setPreservePitch(hb, true, kMusic) == SoLoud::SO_NO_ERROR, "turned on again");
        const MusicSnapshots dropped = musicSnapshots(s, 48000, 2);
        EXPECT(dropped.mSpares + dropped.mHeld + dropped.mEnded == 0,
               "after the journal dropped the births: %u spares, %u held", dropped.mSpares,
               dropped.mHeld + dropped.mEnded);
        const long allocations = mixCounted(ring, 30);
        EXPECT(allocations == 0, "a format no voice has: %ld allocations", allocations);
        EXPECT(usesMusic(s, hb), "a format no voice has: not the music algorithm");
    }
    {
        // More than the voices of the format need: a new voice of it keeps
        // its share of those there are, and none is made.
        Ring ring;
        Sound shortA(TONE, 48000, 2, 0.05, 220), a(TONE, 48000, 2, 30.0, 330), b(TONE, 44100, 2, 30.0, 250);
        shortA.mRestorable = true;
        a.mRestorable = true;
        b.mRestorable = true;
        SoLoud::Soloud &s = ring.s;
        const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
        const SoLoud::handle h = s.play(a);
        s.setRelativePlaySpeed(h, 1.5f);
        mixCounted(ring, 4);
        const SoLoud::handle hb = start(ring, b);
        playShort(ring, shortA, 3);
        const int kMark = 0x5a17ed;
        const unsigned int spares = markMusicSpares(s, 48000, 2, kMark, true);
        EXPECT(spares > perVoice, "the voices that ended left %u spares", spares);
        EXPECT(s.setPreservePitch(h, true, kMusic) == SoLoud::SO_NO_ERROR, "turned on");
        const unsigned int kept = markMusicSpares(s, 48000, 2, kMark, false);
        const MusicSnapshots after = musicSnapshots(s, 48000, 2);
        EXPECT(after.mSpares + after.mHeld == perVoice && kept == after.mSpares,
               "a voice of the format has %u snapshots, %u wanted, %u of them made again",
               after.mSpares + after.mHeld, perVoice, after.mSpares - kept);
        markMusicSpares(s, 48000, 2, 0, true);
        const MusicSnapshots other = musicSnapshots(s, 44100, 2);
        EXPECT(other.mSpares + other.mHeld == perVoice, "the voice of the other format has %u snapshots, %u wanted",
               other.mSpares + other.mHeld, perVoice);
        const long allocations = mixCounted(ring, 30);
        EXPECT(allocations == 0, "beyond the need: %ld allocations", allocations);
        EXPECT(usesMusic(s, h) && usesMusic(s, hb), "beyond the need: not the music algorithm");
    }
    {
        // Voices that have ended hold snapshots in the newest checkpoints:
        // they come back to the spares as those are written again, after
        // the oldest. Another call frees the spares meanwhile, as no voice
        // of the format has a MusicStretch. A voice of the format that gets
        // one then gets snapshots of its own: the mix allocates none.
        Ring ring;
        Sound shortA(TONE, 48000, 2, 0.05, 220), a(TONE, 48000, 2, 30.0, 330), b(TONE, 44100, 2, 30.0, 250);
        shortA.mRestorable = true;
        a.mRestorable = true;
        b.mRestorable = true;
        SoLoud::Soloud &s = ring.s;
        const unsigned int checkpoints = (unsigned int)s.mCheckpointPool.size();
        const unsigned int perVoice = checkpoints + 2;
        const SoLoud::handle h = s.play(a);
        s.setRelativePlaySpeed(h, 1.5f);
        mixCounted(ring, 4);
        const SoLoud::handle hb = start(ring, b);
        mixCounted(ring, 20);
        SoLoud::handle x[4];
        for (SoLoud::handle &v : x)
            v = start(ring, shortA);
        unsigned int captures = 0;
        auto anyPlays = [&]() {
            for (SoLoud::handle v : x)
                if (s.isValidVoiceHandle(v))
                    return true;
            return false;
        };
        while (anyPlays() && captures < 4 * checkpoints)
        {
            ring.topUp();
            ring.read(1024);
            captures++;
        }
        const MusicSnapshots held = musicSnapshots(s, 48000, 2);
        EXPECT(captures < checkpoints - 1 && held.mEnded >= perVoice,
               "the voices ended after %u captures (%u checkpoints), holding %u snapshots", captures, checkpoints,
               held.mEnded);
        EXPECT(s.setPreservePitch(hb, true, kMusic) == SoLoud::SO_NO_ERROR, "turned on again");
        EXPECT(musicSnapshots(s, 48000, 2).mSpares == 0, "spares of a format no voice has are left");
        EXPECT(s.setPreservePitch(h, true, kMusic) == SoLoud::SO_NO_ERROR, "turned on");
        const long allocations = mixCounted(ring, 30);
        EXPECT(allocations == 0, "a voice turned on while ended voices hold snapshots: %ld allocations",
               allocations);
        EXPECT(usesMusic(s, h), "a voice turned on while ended voices hold snapshots: not the music algorithm");
    }
    {
        // Spares of more formats than a table of 16: those of a format
        // whose voice has ended lie after those of 16 formats that play.
        Ring ring;
        SoLoud::Soloud &s = ring.s;
        s.setMaxActiveVoiceCount(32);
        const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
        std::vector<std::unique_ptr<Sound>> sounds;
        SoLoud::handle playing[16];
        for (int i = 0; i < 16; i++)
        {
            sounds.emplace_back(new Sound(TONE, 8000 + 1000 * i, 1, 30.0, 200));
            sounds.back()->mRestorable = true;
        }
        Sound shortC(TONE, 96000, 2, 0.05, 300);
        shortC.mRestorable = true;
        mixCounted(ring, 4);
        for (int i = 0; i < 16; i++)
            playing[i] = start(ring, *sounds[i]);
        mixCounted(ring, 20);
        playShort(ring, shortC, 1);
        const MusicSnapshots before = musicSnapshots(s, 96000, 2);
        EXPECT(before.mSpares + before.mEnded == perVoice && before.mSpares + 1 >= perVoice,
               "the voice that ended left %u spares and %u held, %u wanted", before.mSpares,
               before.mHeld + before.mEnded, perVoice);
        EXPECT(s.setPreservePitch(playing[0], true, kMusic) == SoLoud::SO_NO_ERROR, "turned on again");
        const MusicSnapshots after = musicSnapshots(s, 96000, 2);
        EXPECT(after.mSpares + after.mHeld == 0, "past 16 formats: %u spares and %u held of a format no voice has",
               after.mSpares, after.mHeld);
        unsigned int short16 = 0;
        for (int i = 0; i < 16; i++)
        {
            const MusicSnapshots n = musicSnapshots(s, (float)(8000 + 1000 * i), 1);
            short16 += n.mSpares + n.mHeld == perVoice ? 0 : 1;
        }
        EXPECT(short16 == 0, "past 16 formats: %u of the formats that play lost snapshots", short16);
        const long allocations = mixCounted(ring, 30);
        EXPECT(allocations == 0, "past 16 formats: %ld allocations", allocations);
        // The sounds go before the ring (their destructor stops their
        // voices in it).
        sounds.clear();
    }
    {
        // No room for the snapshots of a second voice of a format, with the
        // room made smaller here (two voices and a half), a voice of another
        // format taking a share of it, and the snapshots of both voices in
        // the checkpoints.
        Ring ring;
        Sound a(TONE, 48000, 2, 30.0, 220), b(TONE, 44100, 2, 30.0, 250);
        a.mRestorable = true;
        b.mRestorable = true;
        SoLoud::Soloud &s = ring.s;
        const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
        s.lockAudioMutex_internal();
        s.mFilterSnapshotSpares.reserve(2 * perVoice + perVoice / 2);
        s.unlockAudioMutex_internal();
        const SoLoud::handle h2 = s.play(a);
        s.setRelativePlaySpeed(h2, 1.5f);
        mixCounted(ring, 4);
        const SoLoud::handle hb = start(ring, b);
        const SoLoud::handle h1 = start(ring, a);
        mixCounted(ring, 20);
        const MusicSnapshots spread = musicSnapshots(s, 48000, 2);
        EXPECT(spread.mHeld > spread.mSpares, "no room: the checkpoints hold %u snapshots, the spares %u",
               spread.mHeld, spread.mSpares);
        const SoLoud::result r = s.setPreservePitch(h2, true, kMusic);
        EXPECT(r == SoLoud::OUT_OF_MEMORY, "no room: result %d", (int)r);
        EXPECT(!s.getPreservePitch(h2), "no room: the switch is on");
        const MusicSnapshots n = musicSnapshots(s, 48000, 2);
        EXPECT(n.mSpares + n.mHeld == perVoice, "no room: %u snapshots, %u wanted", n.mSpares + n.mHeld, perVoice);
        const long allocations = mixCounted(ring, 30);
        EXPECT(allocations == 0, "no room: %ld allocations", allocations);
        EXPECT(usesMusic(s, h1) && usesMusic(s, hb), "no room: the voices do not use the music algorithm");
    }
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
    const SoLoud::result r = e.s.setPreservePitch(g, true, gMode);
    const bool hooked = gOnLargeAllocation == nullptr;
    gOnLargeAllocation = nullptr;
    EXPECT(hooked && !e.s.isValidVoiceHandle(v[0]), "the first voice did not end meanwhile");
    EXPECT(r == SoLoud::SO_NO_ERROR, "the group: result %d", (int)r);
    EXPECT(e.s.getPreservePitch(v[1]) && e.s.getPreservePitch(v[2]),
           "a voice after the one that ended did not get the switch: %d %d",
           (int)e.s.getPreservePitch(v[1]), (int)e.s.getPreservePitch(v[2]));
    EXPECT(e.s.setPreservePitch(0, true, gMode) == SoLoud::INVALID_PARAMETER, "handle 0 accepted");
    e.s.destroyVoiceGroup(g);
}

// ---- A voice born with its pitch kept -------------------------------------

// The plays of the engine that take a PreservePitchRequest.
enum class Play { PLAY, CLOCKED, SCHEDULED, PLAY3D, CLOCKED3D, SCHEDULED3D };
const Play kPlays[] = {Play::PLAY,   Play::CLOCKED,   Play::SCHEDULED,
                       Play::PLAY3D, Play::CLOCKED3D, Play::SCHEDULED3D};

const char *playName(Play aPlay)
{
    switch (aPlay)
    {
    case Play::PLAY: return "play";
    case Play::CLOCKED: return "playClocked";
    case Play::SCHEDULED: return "playScheduled";
    case Play::PLAY3D: return "play3d";
    case Play::CLOCKED3D: return "play3dClocked";
    case Play::SCHEDULED3D: return "play3dScheduled";
    }
    return "?";
}

// Plays aSound with aPlay, through aBus when there is one, now: the scheduled
// plays at the playhead, the clocked ones at the time of the clocked anchor.
// At aScale: play() has none, and gets it right after, as an app sets the
// speed of a voice it has just played. The 3D voices straight ahead of the
// listener, heard at full volume.
SoLoud::handle playWith(SoLoud::Soloud &s, Play aPlay, SoLoud::AudioSource &aSound, float aScale,
                        SoLoud::PreservePitchRequest *aRequest, SoLoud::Bus *aBus = nullptr,
                        double aRepeatEvery = 0)
{
    const SoLoud::time at = s.getPlayheadTime();
    SoLoud::handle h = 0;
    switch (aPlay)
    {
    case Play::PLAY:
        h = aBus != nullptr ? aBus->play(aSound, 1, 0, false, aRequest) : s.play(aSound, 1, 0, false, 0, aRequest);
        if (h != 0 && aScale != 1)
            s.setRelativePlaySpeed(h, aScale);
        break;
    case Play::CLOCKED:
        h = aBus != nullptr
            ? aBus->playClocked(at, aSound, 1, 0, aScale, false, 0, 0, -1, -1, aRepeatEvery, aRequest)
            : s.playClocked(at, aSound, 1, 0, 0, aScale, false, 0, 0, -1, -1, aRepeatEvery, aRequest);
        break;
    case Play::SCHEDULED:
        h = aBus != nullptr
            ? aBus->playScheduled(at, aSound, 1, 0, aScale, false, 0, 0, -1, -1, aRepeatEvery, 0, aRequest)
            : s.playScheduled(at, aSound, 1, 0, 0, aScale, false, 0, 0, -1, -1, aRepeatEvery, 0, aRequest);
        break;
    case Play::PLAY3D:
        h = aBus != nullptr
            ? aBus->play3d(aSound, 0, 0, -1, 0, 0, 0, 1, false, aScale, false, 0, 0, -1, -1, aRequest)
            : s.play3d(aSound, 0, 0, -1, 0, 0, 0, 1, false, 0, aScale, false, 0, 0, -1, -1, aRequest);
        break;
    case Play::CLOCKED3D:
        h = aBus != nullptr
            ? aBus->play3dClocked(at, aSound, 0, 0, -1, 0, 0, 0, 1, aScale, false, 0, 0, -1, -1, aRepeatEvery,
                                  aRequest)
            : s.play3dClocked(at, aSound, 0, 0, -1, 0, 0, 0, 1, 0, aScale, false, 0, 0, -1, -1, aRepeatEvery,
                              aRequest);
        break;
    case Play::SCHEDULED3D:
        h = aBus != nullptr
            ? aBus->play3dScheduled(at, aSound, 0, 0, -1, 0, 0, 0, 1, aScale, false, 0, 0, -1, -1, aRepeatEvery, 0,
                                    aRequest)
            : s.play3dScheduled(at, aSound, 0, 0, -1, 0, 0, 0, 1, 0, aScale, false, 0, 0, -1, -1, aRepeatEvery, 0,
                                aRequest);
        break;
    }
    return h;
}

// The left channel of what the device reads next from the ring, aFrames
// frames, the ring topped up before each quantum.
std::vector<float> leftOf(Ring &aRing, unsigned int aFrames)
{
    std::vector<float> left;
    while (left.size() < aFrames)
    {
        aRing.topUp();
        const unsigned int n = std::min(aRing.available(), 1024u);
        const std::vector<float> out = aRing.read(n);
        for (unsigned int i = 0; i < n; i++)
            left.push_back(out[2 * i]);
    }
    return left;
}

// The first frame from aFrom on that is heard, or -1.
int firstHeard(const std::vector<float> &aOut, size_t aFrom = 0)
{
    for (size_t i = aFrom; i < aOut.size(); i++)
        if (std::fabs(aOut[i]) > 1e-3f)
            return (int)i;
    return -1;
}

// The frequency of the tone in the 30 ms after the first 5 ms from aOnset.
double firstFrequency(const std::vector<float> &aOut, int aOnset)
{
    return aOnset >= 0 ? frequency(aOut, (size_t)aOnset + 240, (size_t)aOnset + 240 + 1440) : 0;
}

// The record of the birth of a voice in the journal of the render-ahead
// ring, which a rollback replays: whether there is one, whether it can be
// replayed, and whether it has the voice with its pitch kept and its time
// stretch.
struct BirthRecord
{
    bool mFound;
    bool mRestorable;
    bool mPreservePitch;
    bool mStretchLive;
};

BirthRecord birthRecord(SoLoud::Soloud &s, SoLoud::handle h)
{
    BirthRecord r = {false, false, false, false};
    s.lockAudioMutex_internal();
    const int slot = s.getVoiceFromHandle_internal(h);
    if (slot >= 0)
        for (const SoLoud::RetroJournalEntry &e : s.mRetroJournal)
            if (e.mType == SoLoud::RetroJournalEntry::BIRTH && e.mSlot == (unsigned int)slot &&
                e.mPlayIndex == s.mVoice[slot]->mPlayIndex)
                r = {true, e.mRestorable, e.mBirth.mPreservePitch, e.mBirth.mStretchLive};
    s.unlockAudioMutex_internal();
    return r;
}

// Whether a play() placed at the playhead now rolls the mix back to it: an
// inaudible voice of aSilent (restorable) that has played what the ring
// holds after the playhead by the time play() returns, unless the rollback
// was refused, as in testRing(). The voice is stopped.
bool rollsBack(SoLoud::Soloud &s, SoLoud::AudioSource &aSilent)
{
    const SoLoud::handle h = s.play(aSilent, 0.0f);
    const bool rolled = s.getStreamTime(h) > 0;
    s.stop(h);
    return rolled;
}

// A play with a request makes a voice that keeps its pitch from its first
// frame: each play of the engine, without the render-ahead ring and with it,
// a tone of 440 Hz at twice the speed. With the ring, a switch turned on
// after the play (not placed at the playhead) would leave what the ring
// holds an octave up. The record of its birth has the voice with its
// stretch, and can be replayed: a play placed at the playhead after it rolls
// the mix back there. A stretch installed once the play has placed the
// voice at the playhead leaves the record without it, and a rollback cannot
// replay the voice any more: changes placed at the playhead then wait for
// the end of the ring. A voice played paused (play(), play3d()) has its
// stretch before it is unpaused, and once it is keeps its pitch from its
// first frame.
void testBirth()
{
    for (const Play play : kPlays)
        for (int withRing = 0; withRing < 2; withRing++)
        {
            const char *how = withRing ? "with the ring" : "without the ring";
            SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
            std::vector<float> left;
            bool preserves = false;
            if (withRing)
            {
                Ring ring;
                Sound sound(TONE, 44100, 1, 3.0, 440), silent(NOISE, 48000, 1, 2.0);
                sound.mRestorable = true;
                silent.mRestorable = true;
                ring.topUp();
                ring.read(1024);
                const SoLoud::handle h = playWith(ring.s, play, sound, 2.0f, &request);
                preserves = ring.s.getPreservePitch(h);
                const BirthRecord birth = birthRecord(ring.s, h);
                EXPECT(birth.mFound && birth.mRestorable && birth.mPreservePitch && birth.mStretchLive,
                       "%s %s: the record of the birth: found %d, can be replayed %d, pitch kept %d, stretch %d",
                       playName(play), how, birth.mFound, birth.mRestorable, birth.mPreservePitch,
                       birth.mStretchLive);
                EXPECT(rollsBack(ring.s, silent), "%s %s: a play at the playhead after it does not roll back",
                       playName(play), how);
                left = leftOf(ring, 16384);
            }
            else
            {
                Engine e;
                Sound sound(TONE, 44100, 1, 3.0, 440);
                const SoLoud::handle h = playWith(e.s, play, sound, 2.0f, &request);
                preserves = e.s.getPreservePitch(h);
                left = e.render(16384);
            }
            EXPECT(request.mResult == SoLoud::SO_NO_ERROR, "%s %s: result %d", playName(play), how,
                   (int)request.mResult);
            EXPECT(preserves, "%s %s: the switch is off right after the play", playName(play), how);
            const int onset = firstHeard(left);
            const double f = firstFrequency(left, onset);
            EXPECT(std::fabs(f / 440 - 1) <= 0.02, "%s %s: %.1f Hz in the first 30 ms of the voice (from frame %d), "
                   "440 expected", playName(play), how, f, onset);
        }
    // Played paused, the voice has its stretch already: play() and play3d()
    // paused, then the speed set and the voice unpaused.
    for (const Play play : {Play::PLAY, Play::PLAY3D})
        for (int withRing = 0; withRing < 2; withRing++)
        {
            const char *how = withRing ? "with the ring" : "without the ring";
            SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
            bool preserves = false;
            auto playPaused = [&](SoLoud::Soloud &s, SoLoud::AudioSource &aSound) {
                const SoLoud::handle h = play == Play::PLAY
                    ? s.play(aSound, 1, 0, true, 0, &request)
                    : s.play3d(aSound, 0, 0, -1, 0, 0, 0, 1, true, 0, 1, false, 0, 0, -1, -1, &request);
                preserves = s.getPreservePitch(h) && hasStretch(s, h);
                s.setRelativePlaySpeed(h, 2.0f);
                s.setPause(h, false);
            };
            std::vector<float> left;
            if (withRing)
            {
                Ring ring;
                Sound sound(TONE, 44100, 1, 3.0, 440);
                sound.mRestorable = true;
                ring.topUp();
                ring.read(1024);
                playPaused(ring.s, sound);
                left = leftOf(ring, 16384);
            }
            else
            {
                Engine e;
                Sound sound(TONE, 44100, 1, 3.0, 440);
                playPaused(e.s, sound);
                left = e.render(16384);
            }
            EXPECT(request.mResult == SoLoud::SO_NO_ERROR && preserves,
                   "%s paused %s: result %d, the switch and the stretch %d while paused", playName(play), how,
                   (int)request.mResult, preserves);
            const int onset = firstHeard(left);
            const double f = firstFrequency(left, onset);
            EXPECT(std::fabs(f / 440 - 1) <= 0.02, "%s paused %s: %.1f Hz in the first 30 ms of the voice (from "
                   "frame %d), 440 expected", playName(play), how, f, onset);
        }
}

// With the render-ahead ring, play(), playScheduled() and play3dScheduled()
// at the playhead place the voice there, mixing again what the ring holds:
// with a request at the same frame as without, its pitch kept from there.
// The record of its birth, which the placement writes, has the voice with
// its stretch, and can be replayed: a play placed at the playhead after it
// rolls the mix back there, with the request as without it.
void testBirthRetro()
{
    for (const Play play : {Play::PLAY, Play::SCHEDULED, Play::SCHEDULED3D})
    {
        int onsets[2] = {-1, -1};
        bool rolled[2] = {false, false};
        double f = 0;
        BirthRecord birth = {false, false, false, false};
        for (int asked = 0; asked < 2; asked++)
        {
            Ring ring;
            Sound sound(TONE, 44100, 1, 3.0, 440), silent(NOISE, 48000, 1, 2.0);
            sound.mRestorable = true;
            silent.mRestorable = true;
            ring.topUp();
            ring.read(1024);
            SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
            const SoLoud::handle h = playWith(ring.s, play, sound, 2.0f, asked ? &request : nullptr);
            if (asked)
                birth = birthRecord(ring.s, h);
            rolled[asked] = rollsBack(ring.s, silent);
            const std::vector<float> left = leftOf(ring, 8192);
            onsets[asked] = firstHeard(left);
            if (asked)
                f = firstFrequency(left, onsets[1]);
        }
        EXPECT(onsets[0] >= 0 && onsets[0] < 256 && std::abs(onsets[1] - onsets[0]) <= 1,
               "%s: the voice starts %d frames after the playhead with a request, %d without", playName(play),
               onsets[1], onsets[0]);
        EXPECT(std::fabs(f / 440 - 1) <= 0.02, "%s: %.1f Hz in the first 30 ms of the voice, 440 expected",
               playName(play), f);
        EXPECT(birth.mFound && birth.mRestorable && birth.mPreservePitch && birth.mStretchLive,
               "%s: the record of the birth: found %d, can be replayed %d, pitch kept %d, stretch %d",
               playName(play), birth.mFound, birth.mRestorable, birth.mPreservePitch, birth.mStretchLive);
        EXPECT(rolled[0] && rolled[1], "%s: a play at the playhead after it rolls back: with the request %d, "
               "without %d", playName(play), rolled[1], rolled[0]);
    }
}

// The large allocations of a call (kHookSize bytes or more), and those of
// them made while the engine held its audio mutex.
struct Large
{
    long mAll;
    long mUnderMutex;
};

// A play asked for a voice that keeps its pitch makes its time stretch, and
// with the render-ahead ring the snapshots of its MusicStretch, with the
// audio mutex released, as setPreservePitch() does: the audio thread does
// not wait for them. Each play, without the ring and with it, against the
// same play without a request in the same state: it makes more large
// allocations, none more of them under the mutex.
void testBirthUnlocked()
{
    for (const Play play : kPlays)
        for (int withRing = 0; withRing < 2; withRing++)
        {
            const char *how = withRing ? "with the ring" : "without the ring";
            Large seen[2] = {{0, 0}, {0, 0}};
            SoLoud::result result = SoLoud::UNKNOWN_ERROR;
            for (int asked = 0; asked < 2; asked++)
            {
                std::unique_ptr<Ring> ring;
                std::unique_ptr<Engine> plain;
                if (withRing)
                    ring.reset(new Ring);
                else
                    plain.reset(new Engine);
                SoLoud::Soloud &s = withRing ? ring->s : plain->s;
                Sound sound(TONE, 44100, 1, 3.0, 440);
                sound.mRestorable = true;
                if (withRing)
                {
                    // The checkpoints keep a snapshot of the stretch, which
                    // they allocate when the spares have none: for the
                    // speech algorithm as the play records the birth and
                    // mixes the window again, with the mutex held, as the
                    // mix does for a voice switched on. A voice that has
                    // stretched with it before leaves them in the spares.
                    SoLoud::PreservePitchRequest speech = {SoLoud::TimeStretch::SPEECH, SoLoud::SO_NO_ERROR};
                    const SoLoud::handle warm = playWith(s, Play::PLAY, sound, 1.0f, &speech);
                    mixCounted(*ring, 20);
                    s.stop(warm);
                    mixCounted(*ring, 20);
                }
                SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
                watchLargeAllocations(&s);
                playWith(s, play, sound, 1.0f, asked ? &request : nullptr);
                seen[asked] = {gLargeAllocations.load(), gLargeUnderMutex.load()};
                watchLargeAllocations(nullptr);
                if (asked)
                    result = request.mResult;
            }
            EXPECT(result == SoLoud::SO_NO_ERROR, "%s %s: result %d", playName(play), how, (int)result);
            EXPECT(seen[1].mAll > seen[0].mAll, "%s %s: %ld large allocations with a request, %ld without",
                   playName(play), how, seen[1].mAll, seen[0].mAll);
            EXPECT(seen[1].mUnderMutex <= seen[0].mUnderMutex,
                   "%s %s: %ld large allocations under the audio mutex with a request, %ld without",
                   playName(play), how, seen[1].mUnderMutex, seen[0].mUnderMutex);
        }
}

// With the render-ahead ring, a voice born with the music algorithm brings
// the snapshots of its MusicStretch the checkpoints need: the spares lack
// none for its format right after the play, its birth can be replayed, and
// the mix allocates nothing (once a voice of the sound has played before,
// see warmUp()).
void testBirthSpares()
{
    if (!music())
        return;
    Ring ring;
    Sound sound(TONE, 48000, 2, 30.0, 220);
    sound.mRestorable = true;
    SoLoud::Soloud &s = ring.s;
    warmUp(ring, sound);
    SoLoud::PreservePitchRequest request = {SoLoud::TimeStretch::MUSIC, SoLoud::SO_NO_ERROR};
    const SoLoud::handle h = playWith(s, Play::SCHEDULED, sound, 1.5f, &request);
    EXPECT(h != 0 && request.mResult == SoLoud::SO_NO_ERROR, "no voice (%d)", (int)request.mResult);
    unsigned int missing = ~0u;
    bool restorable = false;
    s.lockAudioMutex_internal();
    const int slot = s.getVoiceFromHandle_internal(h);
    if (slot >= 0 && s.mVoice[slot]->mTimeStretch != nullptr && s.mVoice[slot]->mTimeStretch->getMusic() != nullptr)
    {
        missing = s.missingMusicSnapshots_internal(*s.mVoice[slot]->mTimeStretch->getMusic(), 48000, 2, 0);
        for (const SoLoud::RetroJournalEntry &e : s.mRetroJournal)
            if (e.mType == SoLoud::RetroJournalEntry::BIRTH && e.mSlot == (unsigned int)slot &&
                e.mPlayIndex == s.mVoice[slot]->mPlayIndex)
                restorable = e.mRestorable;
    }
    s.unlockAudioMutex_internal();
    EXPECT(missing == 0, "%u snapshots missing for the format right after the play", missing);
    EXPECT(restorable, "the birth of the voice cannot be replayed");
    const long allocations = mixCounted(ring, 40);
    EXPECT(allocations == 0, "%ld allocations", allocations);
    EXPECT(usesMusic(s, h), "not the music algorithm");
}

// A play asked for the music algorithm counts the snapshots the spares lack
// for its voice, makes them with the audio mutex released, and counts again
// as it inserts the voice (test barrier birthMusicSparesMade): a
// setPreservePitch() for another voice of the format made meanwhile changes
// what they lack. The spares then hold what both voices need, and the mix
// allocates nothing (see warmUp()).
void testBirthSparesRace()
{
    if (!music())
        return;
    const unsigned int kMusic = SoLoud::TimeStretch::MUSIC;
    Ring ring;
    Sound a(TONE, 48000, 2, 30.0, 220);
    a.mRestorable = true;
    SoLoud::Soloud &s = ring.s;
    const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
    warmUp(ring, a, 2);
    const SoLoud::handle h2 = s.play(a);
    s.setRelativePlaySpeed(h2, 1.5f);
    mixCounted(ring, 20);
    {
        SoLoud::MusicStretch maker;
        maker.init(48000, 2, true);
        s.lockAudioMutex_internal();
        s.mFilterSnapshotSpares.clear();
        for (int i = 0; i < 3; i++)
            s.mFilterSnapshotSpares.give(maker.newSnapshot());
        s.unlockAudioMutex_internal();
    }
    using soloud_test::DeviceBarrier;
    soloud_test::armBarrier(DeviceBarrier::birthMusicSparesMade);
    SoLoud::PreservePitchRequest request = {kMusic, SoLoud::SO_NO_ERROR};
    SoLoud::handle h1 = 0;
    std::thread first([&] { h1 = playWith(s, Play::SCHEDULED, a, 1.5f, &request); });
    waitBarrierReachedOrEnd(DeviceBarrier::birthMusicSparesMade, "the play never made snapshots for its voice");
    const SoLoud::result r2 = s.setPreservePitch(h2, true, kMusic);
    soloud_test::releaseBarrier(DeviceBarrier::birthMusicSparesMade);
    first.join();
    EXPECT(h1 != 0 && request.mResult == SoLoud::SO_NO_ERROR && r2 == SoLoud::SO_NO_ERROR,
           "play: handle %u, result %d; setPreservePitch: %d", h1, (int)request.mResult, (int)r2);
    const MusicSnapshots n = musicSnapshots(s, 48000, 2);
    EXPECT(n.mSpares + n.mHeld + n.mEnded == 2 * perVoice, "%u snapshots for two voices, %u wanted",
           n.mSpares + n.mHeld + n.mEnded, 2 * perVoice);
    const long allocations = mixCounted(ring, 30);
    EXPECT(allocations == 0, "%ld allocations", allocations);
    EXPECT(usesMusic(s, h1) && usesMusic(s, h2), "not the music algorithm");
}

// With the render-ahead ring, a play asked for the music algorithm makes no
// voice when the spares have no room for the snapshots of its MusicStretch
// (OUT_OF_MEMORY), rather than one whose checkpoints the audio thread would
// allocate for; and leaves nothing behind. The room made smaller here, as in
// testSparesFree: two voices and a half. Once a voice of the format has
// stopped and its snapshots are back in the spares, the same request, which
// still says OUT_OF_MEMORY, makes a voice: each play sets the result anew.
// Room for the snapshots of the voice and no more is room enough: the voice
// is made, and the mix allocates nothing (see warmUp()).
void testBirthRoom()
{
    if (!music())
        return;
    const unsigned int kMusic = SoLoud::TimeStretch::MUSIC;
    Ring ring;
    Sound a(TONE, 48000, 2, 30.0, 220), b(TONE, 44100, 2, 30.0, 250);
    a.mRestorable = true;
    b.mRestorable = true;
    SoLoud::Soloud &s = ring.s;
    const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
    s.lockAudioMutex_internal();
    s.mFilterSnapshotSpares.reserve(2 * perVoice + perVoice / 2);
    s.unlockAudioMutex_internal();
    SoLoud::PreservePitchRequest music = {kMusic, SoLoud::SO_NO_ERROR};
    const SoLoud::handle hb = playWith(s, Play::SCHEDULED, b, 1.5f, &music);
    const SoLoud::handle h1 = playWith(s, Play::SCHEDULED, a, 1.5f, &music);
    EXPECT(hb != 0 && h1 != 0 && music.mResult == SoLoud::SO_NO_ERROR, "the voices that fill the room: %d",
           (int)music.mResult);
    mixCounted(ring, 20);
    const unsigned int voices = s.getVoiceCount();
    trackLargeBlocks(true);
    SoLoud::PreservePitchRequest request = {kMusic, SoLoud::SO_NO_ERROR};
    const SoLoud::handle h = playWith(s, Play::SCHEDULED, a, 1.5f, &request);
    const std::size_t left = liveLargeBlocks();
    trackLargeBlocks(false);
    EXPECT(h == 0 && request.mResult == SoLoud::OUT_OF_MEMORY, "handle %u, result %d", h, (int)request.mResult);
    EXPECT(s.getVoiceCount() == voices, "%u voices, %u before", s.getVoiceCount(), voices);
    EXPECT(left == 0, "%zu blocks of %zu bytes or more left behind", left, kHookSize);
    const long allocations = mixCounted(ring, 30);
    EXPECT(allocations == 0, "%ld allocations", allocations);
    EXPECT(usesMusic(s, h1) && usesMusic(s, hb), "the voices do not use the music algorithm");
    s.stop(h1);
    mixCounted(ring, 20);
    const MusicSnapshots back = musicSnapshots(s, 48000, 2);
    EXPECT(back.mHeld == 0 && back.mSpares + back.mEnded == perVoice,
           "the voice that stopped: %u spares, %u held for voices that have ended, %u for voices that play, "
           "%u wanted", back.mSpares, back.mEnded, back.mHeld, perVoice);
    const SoLoud::handle again = playWith(s, Play::SCHEDULED, a, 1.5f, &request);
    EXPECT(again != 0 && request.mResult == SoLoud::SO_NO_ERROR, "the same request again: handle %u, result %d",
           again, (int)request.mResult);
    EXPECT(usesMusic(s, again), "the same request again: not the music algorithm");
    Ring exact;
    Sound c(TONE, 48000, 2, 30.0, 220);
    c.mRestorable = true;
    warmUp(exact, c);
    exact.s.lockAudioMutex_internal();
    exact.s.mFilterSnapshotSpares.reserve((unsigned int)exact.s.mCheckpointPool.size() + 2);
    exact.s.unlockAudioMutex_internal();
    SoLoud::PreservePitchRequest fits = {kMusic, SoLoud::SO_NO_ERROR};
    const SoLoud::handle hf = playWith(exact.s, Play::SCHEDULED, c, 1.5f, &fits);
    EXPECT(hf != 0 && fits.mResult == SoLoud::SO_NO_ERROR, "room for the voice and no more: handle %u, result %d",
           hf, (int)fits.mResult);
    const long exactAllocations = mixCounted(exact, 30);
    EXPECT(exactAllocations == 0 && usesMusic(exact.s, hf),
           "room for the voice and no more: %ld allocations, the music algorithm %d", exactAllocations,
           usesMusic(exact.s, hf));
}

// The room of the spares is counted again as the play inserts its voice: a
// setPreservePitch() for a voice of a third format, made while the play
// makes the snapshots of its MusicStretch with the audio mutex released
// (test barrier birthMusicSparesMade), takes the room the play counted on.
// The play then makes no voice (OUT_OF_MEMORY), and the snapshots it made
// go. The room made smaller here, as in testBirthRoom: two voices and a
// half, a voice of another format taking one. There is room for the voice
// of the play as it first counts, and none once the voice of the third
// format has its snapshots. The mix allocates nothing (see warmUp()).
void testBirthRoomRace()
{
    if (!music())
        return;
    const unsigned int kMusic = SoLoud::TimeStretch::MUSIC;
    Ring ring;
    Sound a(TONE, 48000, 2, 30.0, 220), b(TONE, 44100, 2, 30.0, 250), c(TONE, 32000, 2, 30.0, 300);
    a.mRestorable = true;
    b.mRestorable = true;
    c.mRestorable = true;
    SoLoud::Soloud &s = ring.s;
    const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
    warmUp(ring, a, 2);
    s.lockAudioMutex_internal();
    s.mFilterSnapshotSpares.reserve(2 * perVoice + perVoice / 2);
    s.unlockAudioMutex_internal();
    SoLoud::PreservePitchRequest other = {kMusic, SoLoud::SO_NO_ERROR};
    const SoLoud::handle hb = playWith(s, Play::SCHEDULED, b, 1.5f, &other);
    EXPECT(hb != 0 && other.mResult == SoLoud::SO_NO_ERROR, "the voice of another format: result %d",
           (int)other.mResult);
    const SoLoud::handle hc = s.play(c);
    s.setRelativePlaySpeed(hc, 1.5f);
    mixCounted(ring, 20);
    const unsigned int voices = s.getVoiceCount();
    using soloud_test::DeviceBarrier;
    soloud_test::armBarrier(DeviceBarrier::birthMusicSparesMade);
    SoLoud::PreservePitchRequest request = {kMusic, SoLoud::SO_NO_ERROR};
    SoLoud::handle h = 0;
    std::thread first([&] { h = playWith(s, Play::SCHEDULED, a, 1.5f, &request); });
    waitBarrierReachedOrEnd(DeviceBarrier::birthMusicSparesMade, "the play never made snapshots for its voice");
    const SoLoud::result rc = s.setPreservePitch(hc, true, kMusic);
    soloud_test::releaseBarrier(DeviceBarrier::birthMusicSparesMade);
    first.join();
    EXPECT(rc == SoLoud::SO_NO_ERROR, "the voice of the third format: result %d", (int)rc);
    EXPECT(h == 0 && request.mResult == SoLoud::OUT_OF_MEMORY, "handle %u, result %d", h, (int)request.mResult);
    EXPECT(s.getVoiceCount() == voices, "%u voices, %u before", s.getVoiceCount(), voices);
    const MusicSnapshots n = musicSnapshots(s, 48000, 2);
    EXPECT(n.mSpares + n.mHeld + n.mEnded == 0, "%u snapshots of the format of the play in the spares, %u held",
           n.mSpares, n.mHeld + n.mEnded);
    const long allocations = mixCounted(ring, 30);
    EXPECT(allocations == 0, "%ld allocations", allocations);
    EXPECT(usesMusic(s, hb) && usesMusic(s, hc), "the voices do not use the music algorithm");
}

// A play asked for the music algorithm frees the snapshots of MusicStretches
// that no voice needs before it counts the room of the spares, as
// setPreservePitch() does: here those of a format whose only voice has
// ended. The room made smaller here: a voice and a half. A short voice of a
// format ends, and its snapshots come back to the spares; a voice of another
// format fits only once they are freed. It counts its own voice, as
// setPreservePitch() does, and keeps those its voice needs: once that voice
// has stopped too and its snapshots are back in the spares, a voice of its
// format takes them, and none is made. A clocked play there, which places
// its voice at the write head: the window is not mixed again, and the
// spares keep their marks.
void testBirthFree()
{
    if (!music())
        return;
    const unsigned int kMusic = SoLoud::TimeStretch::MUSIC;
    Ring ring;
    Sound shortA(TONE, 48000, 2, 0.05, 220), b(TONE, 44100, 2, 30.0, 250), silent(NOISE, 48000, 1, 2.0);
    shortA.mRestorable = true;
    b.mRestorable = true;
    silent.mRestorable = true;
    SoLoud::Soloud &s = ring.s;
    const unsigned int perVoice = (unsigned int)s.mCheckpointPool.size() + 2;
    s.lockAudioMutex_internal();
    s.mFilterSnapshotSpares.reserve(perVoice + perVoice / 2);
    s.unlockAudioMutex_internal();
    mixCounted(ring, 4);
    const SoLoud::handle ha = s.play(shortA, 1, 0, true);
    s.setRelativePlaySpeed(ha, 1.5f);
    EXPECT(s.setPreservePitch(ha, true, kMusic) == SoLoud::SO_NO_ERROR, "the short voice: turned on");
    s.setPause(ha, false);
    mixCounted(ring, 60);
    EXPECT(!s.isValidVoiceHandle(ha), "the short voice has not ended");
    // A change the journal records drops the record of its birth, and the
    // snapshot that holds comes back to the spares too.
    s.stop(s.play(silent, 0.0f));
    const MusicSnapshots before = musicSnapshots(s, 48000, 2);
    EXPECT(before.mSpares == perVoice && before.mHeld + before.mEnded == 0,
           "the voice that ended: %u spares, %u held for voices that have ended, %u for voices that play, "
           "%u spares wanted", before.mSpares, before.mEnded, before.mHeld, perVoice);
    SoLoud::PreservePitchRequest request = {kMusic, SoLoud::SO_NO_ERROR};
    const SoLoud::handle h = playWith(s, Play::SCHEDULED, b, 1.5f, &request);
    EXPECT(h != 0 && request.mResult == SoLoud::SO_NO_ERROR, "handle %u, result %d", h, (int)request.mResult);
    EXPECT(musicSnapshots(s, 48000, 2).mSpares == 0, "%u spares of the format whose voice has ended are left",
           musicSnapshots(s, 48000, 2).mSpares);
    EXPECT(usesMusic(s, h), "not the music algorithm");
    s.stop(h);
    mixCounted(ring, 20);
    s.stop(s.play(silent, 0.0f));
    const int kMark = 0x5a17ed;
    const unsigned int marked = markMusicSpares(s, 44100, 2, kMark, true);
    EXPECT(marked == perVoice, "the voice that stopped left %u spares, %u wanted", marked, perVoice);
    SoLoud::PreservePitchRequest again = {kMusic, SoLoud::SO_NO_ERROR};
    const SoLoud::handle h2 = playWith(s, Play::CLOCKED, b, 1.5f, &again);
    const unsigned int kept = markMusicSpares(s, 44100, 2, kMark, false);
    const MusicSnapshots after = musicSnapshots(s, 44100, 2);
    markMusicSpares(s, 44100, 2, 0, true);
    EXPECT(h2 != 0 && again.mResult == SoLoud::SO_NO_ERROR && usesMusic(s, h2),
           "a voice of the format that stopped: handle %u, result %d, the music algorithm %d", h2,
           (int)again.mResult, usesMusic(s, h2));
    EXPECT(after.mSpares + after.mHeld == perVoice && kept == after.mSpares,
           "a voice of the format that stopped has %u snapshots, %u wanted, %u of them made again",
           after.mSpares + after.mHeld, perVoice, after.mSpares - kept);
}

// A play whose allocations fail, one at a time: the allocation of kHookSize
// bytes or more number N, from the first until the play makes none that
// fails. It makes a voice that keeps its pitch, with the algorithm asked
// for, or none (OUT_OF_MEMORY), leaving nothing behind (not its instance
// either) and the other voices as they were; and no exception leaves it.
// Each play, without the render-ahead ring and with it (where a play asked
// for the music algorithm makes the snapshots of its MusicStretch: a voice
// made lacks none of them, which the mix would allocate).
void testBirthOom()
{
    const long kMost = 400;
    for (const Play play : kPlays)
        for (int withRing = 0; withRing < 2; withRing++)
        {
            const char *how = withRing ? "with the ring" : "without the ring";
            long n = 0;
            bool done = false, threw = false;
            for (; n < kMost && !done && !threw; n++)
            {
                std::unique_ptr<Ring> ring;
                std::unique_ptr<Engine> plain;
                if (withRing)
                    ring.reset(new Ring);
                else
                    plain.reset(new Engine);
                SoLoud::Soloud &s = withRing ? ring->s : plain->s;
                Sound sound(TONE, 44100, 1, 3.0, 440);
                sound.mRestorable = true;
                if (withRing)
                {
                    ring->topUp();
                    ring->read(1024);
                }
                const unsigned int voices = s.getVoiceCount();
                const int instances = gSoundInstances.load();
                SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
                SoLoud::handle h = 0;
                const char *thrown = nullptr;
                trackLargeBlocks(true);
                failLargeAllocation(n);
                try
                {
                    h = playWith(s, play, sound, 2.0f, &request);
                }
                catch (const std::exception &x)
                {
                    thrown = x.what();
                }
                catch (...)
                {
                    thrown = "?";
                }
                const bool failed = gLargeSeen.load() > n;
                const std::size_t size = gFailedSize.load();
                failLargeAllocation(-1);
                const std::size_t left = liveLargeBlocks();
                trackLargeBlocks(false);
                done = !failed;
                EXPECT(thrown == nullptr, "%s %s, allocation %ld (%zu bytes) failing: %s thrown out of the play",
                       playName(play), how, n, size, thrown);
                if (thrown != nullptr)
                {
                    // The engine is left as the exception left it, the audio
                    // mutex maybe held: the next call would wait for it.
                    if (s.mInsideAudioThreadMutex)
                        s.unlockAudioMutex_internal();
                    threw = true;
                    continue;
                }
                if (h != 0)
                {
                    unsigned int missing = 0;
                    if (withRing && music())
                    {
                        s.lockAudioMutex_internal();
                        const int slot = s.getVoiceFromHandle_internal(h);
                        const SoLoud::MusicStretch *m = slot >= 0 && s.mVoice[slot]->mTimeStretch != nullptr
                            ? s.mVoice[slot]->mTimeStretch->getMusic()
                            : nullptr;
                        missing = m != nullptr ? s.missingMusicSnapshots_internal(*m, 44100, 1, 0) : ~0u;
                        s.unlockAudioMutex_internal();
                    }
                    const bool musicUsed = usesMusic(s, h);
                    EXPECT(request.mResult == SoLoud::SO_NO_ERROR && s.getPreservePitch(h) && hasStretch(s, h) &&
                               musicUsed == music() && missing == 0,
                           "%s %s, allocation %ld (%zu bytes) failing: a voice with result %d, switch %d, the %s "
                           "algorithm, %u snapshots of its MusicStretch missing",
                           playName(play), how, n, size, (int)request.mResult, s.getPreservePitch(h),
                           musicUsed ? "music" : "speech", missing);
                }
                else
                {
                    const int kept = gSoundInstances.load() - instances;
                    EXPECT(request.mResult == SoLoud::OUT_OF_MEMORY && s.getVoiceCount() == voices && left == 0 &&
                               kept == 0,
                           "%s %s, allocation %ld (%zu bytes) failing: no voice, result %d, %u voices (%u before), "
                           "%zu blocks of %zu bytes or more and %d instances left behind", playName(play), how, n,
                           size, (int)request.mResult, s.getVoiceCount(), voices, left, kHookSize, kept);
                }
            }
            EXPECT(done || threw, "%s %s: the play still has an allocation to fail after %ld", playName(play), how,
                   n);
        }
}

// A play asked for a voice that keeps its pitch makes the voice anyway when
// it cannot: a source that writes into the mix directly, or a format the
// stretch has not (4 kHz). The request says so (NOT_IMPLEMENTED), the voice
// has no stretch, and its speed changes its pitch.
void testBirthUnsupported()
{
    {
        Engine e;
        Direct direct;
        SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
        const SoLoud::handle h = e.s.play(direct, 1, 0, false, 0, &request);
        EXPECT(h != 0 && e.s.isValidVoiceHandle(h), "direct: no voice");
        EXPECT(request.mResult == SoLoud::NOT_IMPLEMENTED, "direct: result %d", (int)request.mResult);
        EXPECT(!e.s.getPreservePitch(h) && !hasStretch(e.s, h), "direct: the voice has a stretch");
    }
    for (const Play play : kPlays)
    {
        Engine e;
        Sound low(TONE, 4000, 1, 3.0, 440);
        SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
        const SoLoud::handle h = playWith(e.s, play, low, 2.0f, &request);
        EXPECT(h != 0, "%s at 4 kHz: no voice", playName(play));
        EXPECT(request.mResult == SoLoud::NOT_IMPLEMENTED, "%s at 4 kHz: result %d", playName(play),
               (int)request.mResult);
        EXPECT(!e.s.getPreservePitch(h) && !hasStretch(e.s, h), "%s at 4 kHz: the voice has a stretch",
               playName(play));
        const std::vector<float> left = e.render(16384);
        const double f = firstFrequency(left, firstHeard(left));
        EXPECT(std::fabs(f / 880 - 1) <= 0.02, "%s at 4 kHz: %.1f Hz, 880 expected", playName(play), f);
    }
    // A source that takes its format from its data, whose data has come at
    // 4 kHz: as a sound of 4 kHz, though until it reads the data its voice
    // has a format the stretch supports. The play makes nothing for a
    // stretch: as many large allocations as without the request.
    for (const Play play : kPlays)
    {
        long large[2] = {0, 0};
        for (int asked = 0; asked < 2; asked++)
        {
            Engine e;
            Auto low(44100, 2, {{0, 4000, 1}});
            low.mPublished = true;
            SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
            watchLargeAllocations(&e.s);
            const SoLoud::handle h = playWith(e.s, play, low, 2.0f, asked ? &request : nullptr);
            large[asked] = gLargeAllocations.load();
            watchLargeAllocations(nullptr);
            if (!asked)
                continue;
            EXPECT(h != 0, "%s, its data at 4 kHz: no voice", playName(play));
            EXPECT(request.mResult == SoLoud::NOT_IMPLEMENTED, "%s, its data at 4 kHz: result %d", playName(play),
                   (int)request.mResult);
            EXPECT(!e.s.getPreservePitch(h) && !hasStretch(e.s, h), "%s, its data at 4 kHz: the voice has a stretch",
                   playName(play));
            const std::vector<float> left = e.render(16384);
            // After the block of its first read: the resampler plays that
            // one at the rate the voice had before it took the format of
            // the data.
            const int onset = firstHeard(left);
            const double f = firstFrequency(left, onset >= 0 ? onset + (int)kBlock : -1);
            EXPECT(std::fabs(f / 600 - 1) <= 0.02, "%s, its data at 4 kHz: %.1f Hz, 600 expected", playName(play), f);
        }
        EXPECT(large[1] == large[0], "%s, its data at 4 kHz: %ld large allocations with a request, %ld without",
               playName(play), large[1], large[0]);
    }
}

// The data of a source that takes its format from its data comes at 4 kHz
// while a play makes the time stretch of its voice for the format it had
// (test barrier birthMusicSparesMade): the voice is made without a stretch,
// as one that cannot keep its pitch (NOT_IMPLEMENTED), and the spares get
// none of the snapshots made for it. Each play, with the render-ahead ring
// and the music algorithm, which make the snapshots.
void testBirthDataChanged()
{
    if (!music())
        return;
    for (const Play play : kPlays)
    {
        Ring ring;
        SoLoud::Soloud &s = ring.s;
        Auto source(44100, 2, {{0, 48000, 2}});
        source.mPublished = true;
        source.mRestorable = true;
        const unsigned int spares = musicSnapshots(s, 48000, 2).mSpares;
        using soloud_test::DeviceBarrier;
        soloud_test::armBarrier(DeviceBarrier::birthMusicSparesMade);
        SoLoud::PreservePitchRequest request = {SoLoud::TimeStretch::MUSIC, SoLoud::SO_NO_ERROR};
        SoLoud::handle h = 0;
        std::thread first([&] { h = playWith(s, play, source, 1.5f, &request); });
        waitBarrierReachedOrEnd(DeviceBarrier::birthMusicSparesMade, "the play never made snapshots for its voice");
        source.mSteps[0].mRate = 4000;
        soloud_test::releaseBarrier(DeviceBarrier::birthMusicSparesMade);
        first.join();
        EXPECT(h != 0 && request.mResult == SoLoud::NOT_IMPLEMENTED, "%s: handle %u, result %d", playName(play), h,
               (int)request.mResult);
        EXPECT(!s.getPreservePitch(h) && !hasStretch(s, h), "%s: the voice keeps its pitch %d, has a stretch %d",
               playName(play), s.getPreservePitch(h), hasStretch(s, h));
        EXPECT(musicSnapshots(s, 48000, 2).mSpares == spares, "%s: %u spares of 48 kHz stereo, %u before",
               playName(play), musicSnapshots(s, 48000, 2).mSpares, spares);
        mixCounted(ring, 10);
        EXPECT(s.isValidVoiceHandle(h) && !s.getPreservePitch(h), "%s: the voice does not play on as it should",
               playName(play));
    }
}

// The sound changes its format while a play makes the time stretch of its
// voice for the format it had (test barrier birthMusicSparesMade): the voice
// takes the format the sound has as it is inserted, 96 kHz, which the
// stretch made for 48 kHz cannot take. The voice is made, without a stretch,
// as one that cannot keep its pitch (NOT_IMPLEMENTED); what the play made
// for it goes, the stretch, its MusicStretch and the snapshots made for the
// checkpoints, and the spares get none of them. Nothing is left behind that
// the same play without a request would not leave. Each play, with the
// render-ahead ring and the music algorithm, which make the snapshots.
void testBirthChanged()
{
    if (!music())
        return;
    for (const Play play : kPlays)
    {
        Ring ring;
        SoLoud::Soloud &s = ring.s;
        Sound sound(TONE, 48000, 2, 3.0, 440), fast(TONE, 96000, 2, 3.0, 440);
        sound.mRestorable = true;
        fast.mRestorable = true;
        // What a voice of the format leaves for good, and what the same play
        // of it without a request leaves.
        warmUp(ring, fast, 2);
        trackLargeBlocks(true);
        const SoLoud::handle plain = playWith(s, play, fast, 1.5f, nullptr);
        const std::size_t without = liveLargeBlocks();
        trackLargeBlocks(false);
        s.stop(plain);
        mixCounted(ring, 20);
        const unsigned int spares = musicSnapshots(s, 48000, 2).mSpares;
        using soloud_test::DeviceBarrier;
        soloud_test::armBarrier(DeviceBarrier::birthMusicSparesMade);
        SoLoud::PreservePitchRequest request = {SoLoud::TimeStretch::MUSIC, SoLoud::SO_NO_ERROR};
        SoLoud::handle h = 0;
        trackLargeBlocks(true);
        std::thread first([&] { h = playWith(s, play, sound, 1.5f, &request); });
        waitBarrierReachedOrEnd(DeviceBarrier::birthMusicSparesMade, "the play never made snapshots for its voice");
        sound.mBaseSamplerate = 96000;
        soloud_test::releaseBarrier(DeviceBarrier::birthMusicSparesMade);
        first.join();
        const std::size_t with = liveLargeBlocks();
        trackLargeBlocks(false);
        EXPECT(h != 0 && request.mResult == SoLoud::NOT_IMPLEMENTED, "%s: handle %u, result %d", playName(play), h,
               (int)request.mResult);
        EXPECT(!s.getPreservePitch(h) && !hasStretch(s, h), "%s: the voice keeps its pitch %d, has a stretch %d",
               playName(play), s.getPreservePitch(h), hasStretch(s, h));
        EXPECT(musicSnapshots(s, 48000, 2).mSpares == spares, "%s: %u spares of 48 kHz stereo, %u before",
               playName(play), musicSnapshots(s, 48000, 2).mSpares, spares);
        EXPECT(with == without, "%s: %zu blocks of %zu bytes or more left behind, %zu without a request",
               playName(play), with, kHookSize, without);
    }
}

// A 3D voice too far to be heard is stopped as it is made, when its sound
// says so (setInaudibleBehavior(false, true)): the stretch made for it goes,
// and with the render-ahead ring the snapshots made for it too. Nothing is
// left behind that the same play without a request would not leave.
void testBirthKilled()
{
    for (const Play play : {Play::PLAY3D, Play::CLOCKED3D, Play::SCHEDULED3D})
        for (int withRing = 0; withRing < 2; withRing++)
        {
            const char *how = withRing ? "with the ring" : "without the ring";
            Ring ring;
            Engine plain;
            SoLoud::Soloud &s = withRing ? ring.s : plain.s;
            Sound distant(TONE, 48000, 2, 3.0, 440);
            distant.mRestorable = true;
            distant.setInaudibleBehavior(false, true);
            distant.set3dAttenuation(SoLoud::AudioSource::LINEAR_DISTANCE, 1);
            distant.set3dMinMaxDistance(1, 10);
            auto playFar = [&](SoLoud::PreservePitchRequest *aRequest) {
                const SoLoud::time at = s.getPlayheadTime();
                switch (play)
                {
                case Play::PLAY3D:
                    return s.play3d(distant, 1000, 0, 0, 0, 0, 0, 1, false, 0, 1.5f, false, 0, 0, -1, -1, aRequest);
                case Play::CLOCKED3D:
                    return s.play3dClocked(at, distant, 1000, 0, 0, 0, 0, 0, 1, 0, 1.5f, false, 0, 0, -1, -1, 0,
                                           aRequest);
                default:
                    return s.play3dScheduled(at, distant, 1000, 0, 0, 0, 0, 0, 1, 0, 1.5f, false, 0, 0, -1, -1, 0, 0,
                                             aRequest);
                }
            };
            // Once first: what the first voice of a sound leaves for good.
            playFar(nullptr);
            trackLargeBlocks(true);
            playFar(nullptr);
            const std::size_t without = liveLargeBlocks();
            trackLargeBlocks(false);
            const unsigned int spares = musicSnapshots(s, 48000, 2).mSpares;
            trackLargeBlocks(true);
            SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
            const SoLoud::handle h = playFar(&request);
            const std::size_t with = liveLargeBlocks();
            trackLargeBlocks(false);
            EXPECT(!s.isValidVoiceHandle(h), "%s %s: the voice was not stopped", playName(play), how);
            EXPECT(request.mResult == SoLoud::SO_NO_ERROR, "%s %s: result %d", playName(play), how,
                   (int)request.mResult);
            EXPECT(with == without, "%s %s: %zu blocks of %zu bytes or more left behind, %zu without a request",
                   playName(play), how, with, kHookSize, without);
            EXPECT(musicSnapshots(s, 48000, 2).mSpares == spares, "%s %s: the spares got snapshots",
                   playName(play), how);
        }
}

// A request with a mode the stretch has not makes no voice
// (INVALID_PARAMETER), and does nothing else: no instance of the sound, and
// a sound that plays once at a time (SINGLE_INSTANCE) keeps its voice. The
// mode is refused first: a timed play that also asks for a repetition the
// sound refuses (a period under one frame of the source) says so of the
// mode.
void testBirthInvalid()
{
    for (const Play play : kPlays)
    {
        Engine e;
        Sound sound(TONE, 44100, 1, 3.0, 440);
        sound.mFlags |= SoLoud::AudioSource::SINGLE_INSTANCE;
        const SoLoud::handle playing = e.s.play(sound);
        const int instances = sound.mInstances;
        SoLoud::PreservePitchRequest request = {2, SoLoud::SO_NO_ERROR};
        const SoLoud::handle h = playWith(e.s, play, sound, 2.0f, &request);
        EXPECT(h == 0 && request.mResult == SoLoud::INVALID_PARAMETER, "%s: handle %u, result %d", playName(play),
               h, (int)request.mResult);
        EXPECT(sound.mInstances == instances, "%s: %d instances made", playName(play), sound.mInstances - instances);
        EXPECT(e.s.isValidVoiceHandle(playing), "%s: the voice that plays was stopped", playName(play));
        if (play == Play::PLAY || play == Play::PLAY3D)
            continue;
        SoLoud::PreservePitchRequest repeating = {2, SoLoud::SO_NO_ERROR};
        const SoLoud::handle hr = playWith(e.s, play, sound, 2.0f, &repeating, nullptr, 1e-6);
        EXPECT(hr == 0 && repeating.mResult == SoLoud::INVALID_PARAMETER,
               "%s with a repetition the sound refuses: handle %u, result %d", playName(play), hr,
               (int)repeating.mResult);
        EXPECT(sound.mInstances == instances, "%s with a repetition the sound refuses: %d instances made",
               playName(play), sound.mInstances - instances);
    }
}

// A source that takes its format from its data, and has none yet, keeps its
// pitch once its data comes (SO_NO_ERROR): with the speech algorithm, also
// when the music one is asked for, as a MusicStretch needs the format (as
// with setPreservePitch()). With its data there before the play, the music
// algorithm from its first frame. Before its data, what the source declares
// is not its format: no format at all (no channels), and the stretch waits
// for one, or a format its data does not have (22050 Hz mono, the data
// 44.1 kHz stereo). The tone of 300 Hz keeps its pitch at 1.5x from the
// first frame the source gives.
void testBirthPending()
{
    struct Source
    {
        const char *mHow;
        float mRate;
        unsigned int mChannels;
        bool mPublished;
    };
    const Source sources[] = {{"with its data", 48000, 2, true},
                              {"before its data, with no format", 44100, 0, false},
                              {"before its data, with a format it does not have", 22050, 1, false}};
    for (const Source &x : sources)
    {
        Engine e;
        Auto source(x.mRate, x.mChannels, {{x.mPublished ? 0u : 4u, 44100, 2}});
        source.mPublished = x.mPublished;
        SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
        const SoLoud::handle h = playWith(e.s, Play::SCHEDULED, source, 1.5f, &request);
        EXPECT(h != 0 && request.mResult == SoLoud::SO_NO_ERROR, "%s: handle %u, result %d", x.mHow, h,
               (int)request.mResult);
        EXPECT(e.s.getPreservePitch(h), "%s: the switch is off right after the play", x.mHow);
        if (!x.mPublished)
            EXPECT(!usesMusic(e.s, h), "%s: the music algorithm before the data", x.mHow);
        const std::vector<float> out = e.render(8192);
        EXPECT(e.s.getPreservePitch(h), "%s: the switch is off once the data has come", x.mHow);
        EXPECT(usesMusic(e.s, h) == (music() && x.mPublished), "%s: %s algorithm", x.mHow,
               usesMusic(e.s, h) ? "the music" : "the speech");
        size_t first = 0;
        while (first < out.size() && std::fabs(out[first]) < 1e-6f)
            first++;
        const double measured = frequency(out, first, first + 1000);
        EXPECT(std::fabs(measured / 300 - 1) < 0.03, "%s: %.1f Hz from the first frame, want 300", x.mHow,
               measured);
    }
}

// A voice that repeats (repeatEvery) keeps its pitch from its first pass,
// and its passes start every 0.25 s: 22050 frames of the source at twice the
// speed, which with the music algorithm play its first output latency at
// speed 1 (pieceFrames()). With the speech algorithm a pass starts up to
// 15 ms off, without adding up (the precision the docs give). Each timed
// play, without the render-ahead ring and with it, where the play gives the
// voice its stretch itself, once it repeats.
void testBirthRepeat()
{
    for (const Play play : {Play::CLOCKED, Play::SCHEDULED, Play::CLOCKED3D, Play::SCHEDULED3D})
        for (int withRing = 0; withRing < 2; withRing++)
        {
            const char *how = withRing ? "with the ring" : "without the ring";
            SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
            SoLoud::handle h = 0;
            // The fourth pass, not the fifth.
            std::vector<float> left;
            if (withRing)
            {
                Ring ring;
                Sound sound(TONE, 44100, 1, 0.1, 440);
                sound.mRestorable = true;
                ring.topUp();
                ring.read(1024);
                h = playWith(ring.s, play, sound, 2.0f, &request, nullptr, 0.25);
                left = leftOf(ring, 46000);
            }
            else
            {
                Engine e;
                Sound sound(TONE, 44100, 1, 0.1, 440);
                h = playWith(e.s, play, sound, 2.0f, &request, nullptr, 0.25);
                left = e.render(46000);
            }
            EXPECT(h != 0 && request.mResult == SoLoud::SO_NO_ERROR, "%s %s: handle %u, result %d", playName(play), how,
                   h, (int)request.mResult);
            // A pass starts where the output first reaches half its peak:
            // the music algorithm spreads it, faintly, over some 30 ms before
            // (and more after). The next one after 2000 frames of silence.
            float peak = 0;
            for (const float x : left)
                peak = std::max(peak, std::fabs(x));
            std::vector<int> onsets;
            for (size_t from = 0; from < left.size();)
            {
                while (from < left.size() && std::fabs(left[from]) < peak / 2)
                    from++;
                if (from == left.size())
                    break;
                onsets.push_back((int)from);
                int quiet = 0;
                while (from < left.size() && quiet < 2000)
                    quiet = std::fabs(left[from++]) > 1e-3f ? 0 : quiet + 1;
            }
            EXPECT(onsets.size() == 4, "%s %s: %zu passes, 4 expected", playName(play), how, onsets.size());
            // The music algorithm within 2.5 ms: where a pass falls on the
            // hops of its window moves where it reaches half its peak.
            const double tolerance = (music() ? 0.0025 : 0.015) * kRate;
            for (size_t k = 0; k < onsets.size(); k++)
            {
                const double f = firstFrequency(left, onsets[k]);
                EXPECT(std::fabs(f / 440 - 1) <= 0.02, "%s %s: pass %zu at %.1f Hz, 440 expected", playName(play),
                       how, k, f);
                const double want = pieceFrames(22050.0 * k, 2.0, 44100) * kRate / 44100;
                EXPECT(std::fabs(onsets[k] - onsets[0] - want) <= tolerance,
                       "%s %s: pass %zu starts %d frames after the first, %.0f expected", playName(play), how, k,
                       onsets[k] - onsets[0], want);
            }
        }
}

// The plays of a bus pass the request on, and a bus that is not playing
// makes no voice and leaves it as it is.
void testBirthBus()
{
    for (const Play play : kPlays)
    {
        Engine e;
        Sound sound(TONE, 44100, 1, 3.0, 440);
        SoLoud::Bus bus, idle;
        e.s.play(bus);
        SoLoud::PreservePitchRequest request = {gMode, SoLoud::SO_NO_ERROR};
        const SoLoud::handle h = playWith(e.s, play, sound, 2.0f, &request, &bus);
        EXPECT(h != 0 && request.mResult == SoLoud::SO_NO_ERROR && e.s.getPreservePitch(h),
               "%s of a bus: handle %u, result %d, switch %d", playName(play), h, (int)request.mResult,
               e.s.getPreservePitch(h));
        SoLoud::PreservePitchRequest untouched = {gMode, SoLoud::UNKNOWN_ERROR};
        const SoLoud::handle none = playWith(e.s, play, sound, 2.0f, &untouched, &idle);
        EXPECT(none == 0 && untouched.mResult == SoLoud::UNKNOWN_ERROR,
               "%s of a bus that is not playing: handle %u, result %d", playName(play), none,
               (int)untouched.mResult);
    }
}

struct Case { const char *mName; void (*mRun)(); };
const Case kCases[] = {
    {"api", testApi}, {"group", testGroup}, {"same", testSame}, {"duration", testDuration},
    {"pitch", testPitch}, {"doppler", testDoppler}, {"position", testPosition},
    {"heard", testHeard}, {"steady", testSteady}, {"dropped", testDropped}, {"carry", testCarry}, {"recount", testRecount}, {"drift", testDrift}, {"seek", testSeek}, {"loop", testLoop}, {"end", testEnd},
    {"starved", testStarved}, {"starved-tail", testStarvedTail},
    {"stop", testStop}, {"switch", testSwitch},
    {"format", testFormat}, {"onset", testOnset}, {"data-gone", testDataGone}, {"alloc", testAlloc},
    {"ring", testRing}, {"retro", testRetro}, {"retrobus", testRetroBus}, {"retromoved", testRetroMoved},
    {"spares", testSpares},
    {"spares-many", testSparesMany}, {"install", testInstall},
    {"spares-race", testSparesRace}, {"spares-free", testSparesFree},
    {"birth", testBirth}, {"birth-retro", testBirthRetro}, {"birth-unlocked", testBirthUnlocked},
    {"birth-spares", testBirthSpares}, {"birth-spares-race", testBirthSparesRace}, {"birth-room", testBirthRoom},
    {"birth-room-race", testBirthRoomRace}, {"birth-free", testBirthFree}, {"birth-oom", testBirthOom},
    {"birth-unsupported", testBirthUnsupported}, {"birth-data-changed", testBirthDataChanged},
    {"birth-changed", testBirthChanged},
    {"birth-killed", testBirthKilled},
    {"birth-invalid", testBirthInvalid}, {"birth-pending", testBirthPending},
    {"birth-repeat", testBirthRepeat}, {"birth-bus", testBirthBus},
};

}  // namespace

int main(int argc, char **argv)
{
    const char *only = nullptr;
    bool speech = true, musicToo = true;
    for (int i = 1; i < argc; i++)
    {
        if (std::strcmp(argv[i], "--strict") == 0)
            gStrict = true;
        else if (std::strcmp(argv[i], "--speech") == 0)
            musicToo = false;
        else if (std::strcmp(argv[i], "--music") == 0)
            speech = false;
        else
            only = argv[i];
    }
    if (!speech && !musicToo)
    {
        std::fprintf(stderr, "--speech and --music: give one of them, or neither for both\n");
        return 2;
    }
    bool ran = false;
    for (unsigned int mode : {(unsigned int)SoLoud::TimeStretch::SPEECH, (unsigned int)SoLoud::TimeStretch::MUSIC})
    {
        if (mode == SoLoud::TimeStretch::SPEECH ? !speech : !musicToo)
            continue;
        gMode = mode;
        for (const Case &c : kCases)
        {
            if (only != nullptr && std::strcmp(only, c.mName) != 0)
                continue;
            ran = true;
            std::printf("%s%s\n", c.mName, music() ? " (music)" : "");
            std::fflush(stdout);
            c.mRun();
        }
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
