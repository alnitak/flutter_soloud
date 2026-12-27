// Standalone native tests for retroactive re-mixing (Phase 3a of
// OPTION_B_RETROACTIVE_REMIX_PLAN.md): a play()/playScheduled() whose
// effective time falls inside the rendered-but-unplayed ring window rolls the
// engine back to the checkpoint at or before the event, replays the in-window
// journal, and re-mixes forward, so the new voice becomes audible at the
// playhead instead of at the next mix quantum.
//
// Null backend, no audio hardware: the test drives the device callback's
// duties (renderRingTopUp_internal + RenderRing::read) by hand. Ring frame
// positions are absolute (monotonic frame counters); "readPos" is the
// playhead frame.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/retroactive_remix_test.sh

#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"
#include "soloud_timestretch.h"
#include "soloud_wav.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr unsigned int kSampleRate = 44100;
constexpr unsigned int kQuantum = 1024;      // engine mix quantum (bufferSize)
constexpr unsigned int kRenderAhead = 4096;  // render-ahead depth in frames
constexpr unsigned int kDevicePeriod = 512;  // small device period in frames

int gFailures = 0;
int gAssertions = 0;

#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::fprintf(stderr, "  FAIL [%s:%d] " format "\n", \
                     __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

// ---- Test audio sources ---------------------------------------------------

// Whether the engine may keep the instance of a pulse source after its voice
// ended (AudioSourceInstance::canBeRetired()), unless a test says otherwise.
// The whole suite runs once with each value.
bool gRetirablePulses = false;

// Pulse instances alive: every one the engine created must be deleted again.
int gPulseInstances = 0;

// Pulse sources are restorable: their whole consumption state is the frame
// offset. Emits `level` for the first `pulseFrames` source frames, silence
// after. When `finite`, the voice ends once the pulse is exhausted.
class PulseSnapshot final : public SoLoud::SourceStateSnapshot {
public:
    unsigned int offset = 0;
};

class PulseInstance final : public SoLoud::AudioSourceInstance {
public:
    PulseInstance(unsigned int pulseFrames, float level, bool finite,
                  bool retirable)
        : pulseFrames_(pulseFrames), level_(level), finite_(finite),
          retirable_(retirable) { ++gPulseInstances; }

    ~PulseInstance() override { --gPulseInstances; }

    bool canBeRetired() override { return retirable_; }

    unsigned int getAudio(float* buffer, unsigned int samplesToRead,
                          unsigned int bufferSize) override {
        for (unsigned int ch = 0; ch < mChannels; ++ch) {
            for (unsigned int i = 0; i < samplesToRead; ++i) {
                const unsigned int srcFrame = offset_ + i;
                buffer[ch * bufferSize + i] =
                    srcFrame < pulseFrames_ ? level_ : 0.0f;
            }
        }
        offset_ += samplesToRead;
        return samplesToRead;
    }

    bool hasEnded() override { return finite_ && offset_ >= pulseFrames_; }

    SoLoud::result rewind() override {
        offset_ = 0;
        mStreamPosition = 0;
        return SoLoud::SO_NO_ERROR;
    }

    SoLoud::SourceStateSnapshot* captureSourceState() override {
        auto* s = new PulseSnapshot();
        s->offset = offset_;
        return s;
    }

    void restoreSourceState(SoLoud::SourceStateSnapshot* state) override {
        offset_ = static_cast<PulseSnapshot*>(state)->offset;
    }

private:
    unsigned int pulseFrames_;
    float level_;
    bool finite_;
    bool retirable_;
    unsigned int offset_ = 0;
};

class PulseSource final : public SoLoud::AudioSource {
public:
    PulseSource(unsigned int pulseFrames, float level, bool finite = false)
        : PulseSource(pulseFrames, level, finite, gRetirablePulses) {}

    PulseSource(unsigned int pulseFrames, float level, bool finite,
                bool retirable)
        : pulseFrames_(pulseFrames), level_(level), finite_(finite),
          retirable_(retirable) {
        mBaseSamplerate = static_cast<float>(kSampleRate);
        mChannels = 1;
    }

    SoLoud::AudioSourceInstance* createInstance() override {
        return new PulseInstance(pulseFrames_, level_, finite_, retirable_);
    }

private:
    unsigned int pulseFrames_;
    float level_;
    bool finite_;
    bool retirable_;
};

// Constant-level source that never ends and is deliberately NOT restorable
// (default captureSourceState() == nullptr): makes every checkpoint
// unrestorable, so retroactive events must degrade to going-forward.
class NonRestorableDcInstance final : public SoLoud::AudioSourceInstance {
public:
    unsigned int getAudio(float* buffer, unsigned int samplesToRead,
                          unsigned int bufferSize) override {
        for (unsigned int ch = 0; ch < mChannels; ++ch)
            std::fill(buffer + ch * bufferSize,
                      buffer + ch * bufferSize + samplesToRead, 0.25f);
        return samplesToRead;
    }
    bool hasEnded() override { return false; }
    SoLoud::result rewind() override { return SoLoud::SO_NO_ERROR; }
};

class NonRestorableDcSource final : public SoLoud::AudioSource {
public:
    NonRestorableDcSource() {
        mBaseSamplerate = static_cast<float>(kSampleRate);
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance* createInstance() override {
        return new NonRestorableDcInstance();
    }
};

// ---- Rig ------------------------------------------------------------------

struct Rig {
    explicit Rig(unsigned int quantum = kQuantum,
                 unsigned int renderAhead = kRenderAhead,
                 unsigned int devicePeriod = kDevicePeriod) {
        engine.setRenderAheadConfig(devicePeriod, renderAhead);
        const SoLoud::result result =
            engine.init(SoLoud::Soloud::CLIP_ROUNDOFF,
                        SoLoud::Soloud::NULLDRIVER, kSampleRate, quantum, 2);
        EXPECT(result == SoLoud::SO_NO_ERROR, "init failed: %d", result);
        EXPECT(engine.isRenderAheadEnabled(), "ring must be enabled");
    }

    ~Rig() { engine.deinit(); }

    void topUp() { engine.renderRingTopUp_internal(); }

    unsigned int available() { return engine.mRenderRing.availableToRead(); }

    unsigned long long readPos() {
        return engine.mRenderRing.getReadPosition();
    }

    void discard(unsigned int frames) {
        std::vector<float> tmp(frames * 2);
        engine.mRenderRing.read(tmp.data(), frames);
    }

    // Silence, and an empty ring: as after init(), at a later engine time.
    void startOver() {
        engine.stopAll();
        discard(available());
    }

    // Consume the whole unread window into a fresh buffer.
    std::vector<float> readAll() {
        const unsigned int n = available();
        std::vector<float> buf(n * 2, 0.0f);
        engine.mRenderRing.read(buf.data(), n);
        return buf;
    }

    SoLoud::Soloud engine;
};

// First frame whose left channel exceeds the threshold, or -1.
long long firstAudibleFrame(const std::vector<float>& buf, float threshold) {
    const unsigned int frames = (unsigned int)(buf.size() / 2);
    for (unsigned int i = 0; i < frames; ++i) {
        if (std::fabs(buf[i * 2]) > threshold)
            return i;
    }
    return -1;
}

bool allSilent(const std::vector<float>& buf, unsigned int fromFrame,
               float threshold) {
    const unsigned int frames = (unsigned int)(buf.size() / 2);
    for (unsigned int i = fromFrame; i < frames; ++i) {
        if (std::fabs(buf[i * 2]) > threshold ||
            std::fabs(buf[i * 2 + 1]) > threshold)
            return false;
    }
    return true;
}

// ---- Tests ----------------------------------------------------------------

// A retroactive play() becomes audible at the playhead (the very next unread
// ring frame), not at the next quantum boundary.
void testRetroactivePlayInsertion()
{
    Rig rig;
    PulseSource a(64, 1.0f);

    rig.topUp();
    EXPECT(rig.available() == kRenderAhead, "ring prefilled: %u",
           rig.available());
    rig.discard(2048);
    const unsigned long long eventReadPos = rig.readPos();

    const SoLoud::handle h = rig.engine.play(a);
    EXPECT(h != 0, "play failed");
    // The re-mix must not move the ring heads.
    EXPECT(rig.available() == kRenderAhead - 2048,
           "ring heads moved by re-mix: %u", rig.available());
    EXPECT(rig.readPos() == eventReadPos, "read head moved by re-mix");

    std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= 0, "voice never became audible");
    // Onset at the playhead frame (slack for resampler/rounding transients).
    EXPECT(onset <= 4, "onset at frame %lld, expected ~0", onset);
    // The pulse lasts 64 frames; after it (plus slack) the window is silent.
    if (onset >= 0)
        EXPECT(allSilent(buf, (unsigned int)onset + 64 + 8, 0.02f),
               "pulse longer than expected");
}

// The voice limit is usually set right after init(), with a full ring of
// silence already mixed. Changing it reallocates the resampler blocks that a
// checkpoint refers to by index, but those checkpoints hold no voice: a start
// can still go back to them, and is heard at the playhead like any other.
void testAStartRightAfterTheVoiceLimitIsSet()
{
    for (const unsigned int limit : {64u, 4u}) {
        for (const bool pausedVoice : {false, true}) {
            Rig rig;
            PulseSource a(64, 1.0f);
            PulseSource waiting(64, 1.0f);

            if (pausedVoice)
                EXPECT(rig.engine.play(waiting, 1.0f, 0.0f, true) != 0,
                       "play of the paused voice failed");
            rig.topUp();
            EXPECT(rig.engine.setMaxActiveVoiceCount(limit) ==
                       SoLoud::SO_NO_ERROR,
                   "the voice limit was not set");
            rig.discard(2048);

            EXPECT(rig.engine.play(a) != 0, "play failed");
            const long long onset = firstAudibleFrame(rig.readAll(), 0.02f);
            EXPECT(onset >= 0 && onset <= 4,
                   "limit %u, paused voice %d: onset at frame %lld, expected ~0",
                   limit, pausedVoice, onset);
        }
    }
}

// A constant sound of level 0.25 plays, the global volume is changed inside
// the window by `changes`, a quantum after the other, and a pulse of 64 frames
// may start right after the last one. Returns what is heard from there on.
std::vector<float> mixAcrossVolumeChanges(
    const std::function<void(SoLoud::Soloud&)>& before,
    const std::vector<std::function<void(SoLoud::Soloud&)>>& changes,
    bool withPulse)
{
    Rig rig;
    PulseSource constant(1u << 30, 0.25f);
    PulseSource pulse(64, 0.5f);
    if (before)
        before(rig.engine);
    EXPECT(rig.engine.play(constant) != 0, "play of the constant failed");
    rig.topUp();
    for (size_t i = 0; i < changes.size(); ++i) {
        if (i > 0)
            rig.topUp();
        rig.discard(i + 1 < changes.size() ? kQuantum : 2048);
        changes[i](rig.engine);
    }
    if (withPulse)
        EXPECT(rig.engine.play(pulse) != 0, "play of the pulse failed");
    std::vector<float> out;
    for (int i = 0; i < 4; ++i) {
        const std::vector<float> part = rig.readAll();
        out.insert(out.end(), part.begin(), part.end());
        rig.topUp();
    }
    return out;
}

// First and last frame where two mixes differ, or -1 and -1.
std::pair<long long, long long> differentFrames(const std::vector<float>& a,
                                                const std::vector<float>& b)
{
    std::pair<long long, long long> frames(-1, -1);
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
        if (std::fabs(a[i] - b[i]) <= 1e-6f)
            continue;
        if (frames.first < 0)
            frames.first = (long long)(i / 2);
        frames.second = (long long)(i / 2);
    }
    return frames;
}

// The global volume is mixed into the ring, and a checkpoint restores it. A
// change of it must be neither undone by a start that goes back to one, nor
// send that start to the write head.
void testAStartRightAfterTheGlobalVolumeChanges()
{
    constexpr unsigned int kWindow = kRenderAhead - 2048;
    const auto half = [](SoLoud::Soloud& e) { e.setGlobalVolume(0.5f); };

    // Set: the volume is the new one from the start on, for good.
    {
        const std::vector<float> plain =
            mixAcrossVolumeChanges(nullptr, {half}, false);
        const std::vector<float> out =
            mixAcrossVolumeChanges(nullptr, {half}, true);
        // Level of the constant sound past the write head, at half volume.
        const float level = plain[2 * (kWindow + 100)];
        EXPECT(std::fabs(plain[0] - 2 * level) < 1e-6f,
               "the volume was not halved: %f, then %f", plain[0], level);
        // The pulse and the constant together are three times that.
        const long long onset = firstAudibleFrame(out, 2.5f * level);
        EXPECT(onset >= 0 && onset <= 4,
               "after setGlobalVolume: onset at frame %lld, expected ~0", onset);
        bool kept = true;
        for (size_t i = 64 + 8; i < out.size() / 2; ++i)
            kept = kept && std::fabs(out[2 * i] - level) < 1e-6f;
        EXPECT(kept, "a start after setGlobalVolume brought the old volume back");
    }

    // Fade: it starts at the write head, with or without the pulse.
    const auto fadeOut = [](SoLoud::Soloud& e) { e.fadeGlobalVolume(0.0f, 0.1); };
    {
        const std::vector<float> plain =
            mixAcrossVolumeChanges(nullptr, {fadeOut}, false);
        const std::vector<float> out =
            mixAcrossVolumeChanges(nullptr, {fadeOut}, true);
        EXPECT(std::fabs(plain[2 * (kWindow - 1)] - plain[0]) < 1e-6f &&
                   std::fabs(plain[plain.size() - 2]) < 1e-6f,
               "no fade out from the write head: %f, %f, %f", plain[0],
               plain[2 * (kWindow - 1)], plain[plain.size() - 2]);
        const std::pair<long long, long long> changed =
            differentFrames(plain, out);
        EXPECT(changed.first >= 0 && changed.first <= 4,
               "after fadeGlobalVolume: onset at frame %lld, expected ~0",
               changed.first);
        EXPECT(changed.second <= 64 + 8,
               "a start after fadeGlobalVolume changed the fade up to frame %lld",
               changed.second);
    }

    // Other changes in the window, one after the other: the start changes
    // nothing of them, and is heard at once.
    const auto fade = [](float to, double seconds) {
        return [=](SoLoud::Soloud& e) { e.fadeGlobalVolume(to, seconds); };
    };
    const auto oscillate = [](SoLoud::Soloud& e) {
        e.oscillateGlobalVolume(0.2f, 1.0f, 0.05);
    };
    const auto nothing = [](SoLoud::Soloud&) {};
    const struct {
        const char* name;
        std::function<void(SoLoud::Soloud&)> before;
        std::vector<std::function<void(SoLoud::Soloud&)>> changes;
    } cases[] = {
        {"a fade in place of one that runs", fade(0.5f, 1.0), {fadeOut}},
        {"an oscillation", nullptr, {oscillate}},
        {"an oscillation in place of a fade", fade(0.5f, 1.0), {oscillate}},
        {"a fade in place of an oscillation", oscillate, {fadeOut}},
        {"a fade every quantum", nullptr,
         {fade(0.2f, 0.05), fade(1.0f, 0.03), fade(0.5f, 0.001)}},
        {"two fades at once", nullptr, {[=](SoLoud::Soloud& e) {
             fade(0.0f, 0.02)(e);
             fade(0.7f, 0.02)(e);
         }}},
        {"a fade, then a while", nullptr, {fade(0.2f, 0.04), nothing, nothing}},
        {"an oscillation, a fade, then a while", nullptr,
         {oscillate, fade(0.2f, 0.04), nothing}},
    };
    // Where the rewrite does not start on a quantum boundary, the start waits
    // for the crossfade from what was there.
    constexpr long long kLatest = RETRO_REWRITE_CROSSFADE_FRAMES + 4;
    for (const auto& c : cases) {
        const std::vector<float> plain =
            mixAcrossVolumeChanges(c.before, c.changes, false);
        const std::pair<long long, long long> changed = differentFrames(
            plain, mixAcrossVolumeChanges(c.before, c.changes, true));
        EXPECT(changed.first >= 0 && changed.first <= kLatest,
               "%s: onset at frame %lld, expected ~0", c.name, changed.first);
        EXPECT(changed.second <= kLatest + 64 + 4,
               "%s: a start changed the volume up to frame %lld", c.name,
               changed.second);
    }

    // A volume that is set ends what came before it, also for the start.
    {
        const std::vector<float> out = mixAcrossVolumeChanges(
            nullptr, {fade(0.0f, 0.05), oscillate, half}, true);
        const float level = out[out.size() - 2];
        bool kept = true;
        for (size_t i = kLatest + 64 + 4; i < out.size() / 2; ++i)
            kept = kept && std::fabs(out[2 * i] - level) < 1e-6f;
        EXPECT(level > 0.01f && kept,
               "a start after setGlobalVolume brought an earlier fade back");
    }
}

// A sine at half the engine's rate: its voices are resampled, so what is left
// of their blocks is heard, and a frame lost or played twice shows.
class SineInstance final : public SoLoud::AudioSourceInstance {
public:
    explicit SineInstance(double step) : step_(step) {}

    unsigned int getAudio(float* buffer, unsigned int samplesToRead,
                          unsigned int bufferSize) override {
        for (unsigned int ch = 0; ch < mChannels; ++ch)
            for (unsigned int i = 0; i < samplesToRead; ++i)
                buffer[ch * bufferSize + i] =
                    0.1f * (float)std::sin((offset_ + i) * step_);
        offset_ += samplesToRead;
        return samplesToRead;
    }

    bool hasEnded() override { return false; }

    SoLoud::SourceStateSnapshot* captureSourceState() override {
        auto* s = new PulseSnapshot();
        s->offset = offset_;
        return s;
    }

    void restoreSourceState(SoLoud::SourceStateSnapshot* state) override {
        offset_ = static_cast<PulseSnapshot*>(state)->offset;
    }

private:
    double step_;
    unsigned int offset_ = 0;
};

class SineSource final : public SoLoud::AudioSource {
public:
    explicit SineSource(double step) : step_(step) {
        mBaseSamplerate = kSampleRate / 2.0f;
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance* createInstance() override {
        return new SineInstance(step_);
    }

private:
    double step_;
};

// The voice limit can also be set while sounds play. A checkpoint finds the
// blocks of its voices in the new pool, larger or smaller, whichever places
// they had in the old one, as long as there is room for them.
void testAStartRightAfterTheVoiceLimitIsSetWhilePlaying()
{
    constexpr unsigned int kStarted = 5;
    constexpr unsigned int kPlaying = 3;
    for (const unsigned int limit : {64u, 8u, kPlaying}) {
        std::vector<float> heard[2];
        for (const bool withPulse : {false, true}) {
            Rig rig;
            std::vector<std::unique_ptr<SineSource>> sines;
            SoLoud::handle handles[kStarted];
            for (unsigned int i = 0; i < kStarted; ++i) {
                sines.emplace_back(new SineSource(0.05 + 0.02 * i));
                handles[i] = rig.engine.play(*sines.back());
                EXPECT(handles[i] != 0, "play failed");
            }
            rig.topUp();
            rig.discard(kQuantum);
            // The first and the third place of the pool are free again, and no
            // checkpoint knows of those voices any more.
            rig.engine.stop(handles[0]);
            rig.engine.stop(handles[2]);
            for (int i = 0; i < 6; ++i) {
                rig.topUp();
                rig.discard(kQuantum);
            }
            rig.topUp();
            rig.discard(2048);

            EXPECT(rig.engine.setMaxActiveVoiceCount(limit) ==
                       SoLoud::SO_NO_ERROR,
                   "the voice limit was not set");
            PulseSource pulse(64, 0.5f);
            if (withPulse)
                EXPECT(rig.engine.play(pulse) != 0, "play failed");
            std::vector<float>& out = heard[withPulse ? 1 : 0];
            for (int i = 0; i < 4; ++i) {
                const std::vector<float> part = rig.readAll();
                out.insert(out.end(), part.begin(), part.end());
                rig.topUp();
            }
            rig.engine.stopAll();
        }
        const std::pair<long long, long long> changed =
            differentFrames(heard[0], heard[1]);
        if (limit > kPlaying) {
            constexpr long long kLatest = RETRO_REWRITE_CROSSFADE_FRAMES + 4;
            EXPECT(changed.first >= 0 && changed.first <= kLatest,
                   "limit %u: onset at frame %lld, expected ~0", limit,
                   changed.first);
            EXPECT(changed.second <= kLatest + 64 + 4,
                   "limit %u: a start changed the sounds up to frame %lld",
                   limit, changed.second);
        } else {
            // The pulse takes the place of a sound, or is not heard.
            EXPECT(!heard[1].empty(), "nothing was mixed");
        }
    }
}

// A second retroactive play must not erase the first one's audio from the
// window: the journal replay re-applies the earlier birth on the rolled-back
// state.
void testChordJournalReplay()
{
    Rig rig;
    // A: long pulse (still sounding when B lands). B: short pulse.
    PulseSource a(4096, 0.5f);
    PulseSource b(64, 0.5f);

    rig.topUp();
    rig.discard(2048);
    rig.engine.play(a);          // onset at ring frame 2048
    rig.discard(1024);           // playhead advances to 3072
    rig.engine.play(b);          // onset at ring frame 3072

    std::vector<float> buf = rig.readAll();  // starts at ring frame 3072
    // A alone before... A's onset is behind the read head now; the read
    // window starts exactly at B's onset.
    const unsigned int frames = (unsigned int)(buf.size() / 2);
    EXPECT(frames >= 1024, "window too small: %u", frames);

    // First 64 frames: A + B mixed -> double level.
    double sumEarly = 0;
    for (unsigned int i = 0; i < 64; ++i)
        sumEarly += std::fabs(buf[i * 2]);
    // Frames 128..1024: A alone (B's pulse exhausted). If the journal replay
    // lost A this region is silent.
    double sumA = 0;
    for (unsigned int i = 128; i < 1024 && i < frames; ++i)
        sumA += std::fabs(buf[i * 2]);
    EXPECT(sumEarly > sumA / 10, "B missing at its onset (early %f, A %f)",
           sumEarly, sumA);
    EXPECT(sumA > 1.0, "A lost after B's rollback (sumA %f)", sumA);
}

// playScheduled inside the window lands at the exact frame; a time behind the
// playhead clamps to the playhead (so playScheduled(0) plays immediately at
// the playhead); a time at/beyond the write head lands in the next quantum.
void testScheduledInWindow()
{
    Rig rig;
    PulseSource a(64, 1.0f);
    PulseSource b(64, 1.0f);

    rig.topUp();
    rig.discard(2048);

    // In-window: 1000 frames ahead of the playhead.
    const SoLoud::time playhead = rig.engine.getPlayheadTime();
    rig.engine.playScheduled(playhead + 1000.0 / kSampleRate, a);

    // At the write head: ordinary future scheduling in the next quantum.
    rig.engine.playScheduled(rig.engine.getEngineTime(), b);

    std::vector<float> buf = rig.readAll();
    const long long onsetA = firstAudibleFrame(buf, 0.02f);
    EXPECT(onsetA >= 996 && onsetA <= 1004,
           "scheduled onset at %lld, expected ~1000", onsetA);

    // After A's pulse ends (~1072) the window is silent: B was scheduled
    // at the write head, so it is not in the already-mixed window at all.
    bool midSilent = true;
    for (unsigned int i = 1072; i * 2 < buf.size(); ++i)
        midSilent = midSilent && std::fabs(buf[i * 2]) <= 0.02f;
    EXPECT(midSilent, "write-head-scheduled voice leaked into the window");

    // B starts with the next mixed quantum (the old write head).
    rig.topUp();
    std::vector<float> buf2 = rig.readAll();
    const long long onsetB = firstAudibleFrame(buf2, 0.02f);
    EXPECT(onsetB >= 0 && onsetB <= 4,
           "write-head-scheduled onset at %lld, expected ~0 of the next quantum",
           onsetB);
}

// With a non-restorable voice sounding in the window, every checkpoint is
// unrestorable and the retroactive play degrades to legacy placement without
// corrupting the window's existing content.
void testFallbackNonRestorable()
{
    Rig rig;
    NonRestorableDcSource dc;
    PulseSource b(64, 1.0f);

    rig.engine.play(dc);
    rig.topUp();
    rig.discard(2048);

    const unsigned int before = rig.available();
    rig.engine.play(b);
    // Heads unmoved (no re-mix happened: there was nothing restorable).
    EXPECT(rig.available() == before, "fallback moved ring heads");

    std::vector<float> buf = rig.readAll();
    // The DC voice is intact from the first unread frame, and B -- placed
    // with legacy going-forward semantics -- is not in the window at all.
    EXPECT(std::fabs(buf[0]) > 0.05f, "DC voice corrupted at window start");
    EXPECT(firstAudibleFrame(buf, 0.5f) < 0,
           "non-restorable fallback leaked into the window");

    // B starts with the next mixed quantum, on top of the still-sounding DC.
    rig.topUp();
    std::vector<float> buf2 = rig.readAll();
    const long long onsetB = firstAudibleFrame(buf2, 0.5f);
    EXPECT(onsetB >= 0 && onsetB <= 4,
           "fallback onset at %lld, expected ~0 of the next quantum", onsetB);
}

// A voice that ends inside the window must report its end exactly once.
// Because the deleted instance cannot be resurrected, a rollback crossing its
// death degrades to legacy placement (the new voice starts at the next
// quantum); the window's existing audio is then untouched by construction.
void testEndedReconciliation()
{
    Rig rig;
    static std::atomic<int> endedCount{0};
    endedCount = 0;
    rig.engine.setVoiceEndedCallback([](unsigned int*, double) { endedCount++; });

    PulseSource a(1500, 0.5f, /*finite=*/true);  // ends mid-quantum 2
    PulseSource b(64, 1.0f);

    rig.engine.play(a);
    rig.topUp();  // A ends during this fill; its ended event dispatches here.
    EXPECT(endedCount == 1, "A's end dispatched %d times before rollback",
           endedCount.load());

    rig.discard(1024);  // playhead at 1024: A's death (frame ~1500) is in-window
    rig.engine.play(b); // rollback crosses A's death -> degrades to legacy

    rig.topUp();
    rig.discard(rig.available());
    EXPECT(endedCount == 1,
           "A's end dispatched %d times (re-mix double-fired it)",
           endedCount.load());

    rig.engine.setVoiceEndedCallback(nullptr);
}

// Empty retroactive event: a rollback that inserts a silent (zero-volume,
// inaudible) voice must reproduce the window bit-identically.
void testEmptyRemixBitExact()
{
    Rig ref;   // reference engine: no retroactive event
    Rig rig;   // gets the empty retroactive play
    PulseSource dcA(8192, 0.5f);
    PulseSource dcB(8192, 0.5f);
    PulseSource silent(64, 0.0f);

    ref.engine.play(dcA);
    rig.engine.play(dcB);
    ref.topUp();
    rig.topUp();
    ref.discard(2048);
    rig.discard(2048);

    // Zero-volume voice: inaudible, contributes nothing, but still triggers
    // the full rollback + re-mix.
    rig.engine.play(silent, 0.0f);

    std::vector<float> refBuf = ref.readAll();
    std::vector<float> buf = rig.readAll();
    EXPECT(refBuf.size() == buf.size(), "window size differs");
    EXPECT(refBuf == buf, "empty re-mix diverged from reference mix");
}

// Feature off: play() behaves exactly as before (voice starts at the next
// mix quantum; no ring, no journal, no checkpoints).
void testFeatureOffUnchanged()
{
    SoLoud::Soloud engine;
    const SoLoud::result result =
        engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER,
                    kSampleRate, kQuantum, 2);
    EXPECT(result == SoLoud::SO_NO_ERROR, "init failed: %d", result);
    EXPECT(!engine.isRenderAheadEnabled(), "ring must stay disabled");
    EXPECT(!engine.mRenderRing.isInited(), "ring must not be allocated");

    PulseSource a(64, 1.0f);
    engine.play(a);
    std::vector<float> out(kQuantum * 2, 0.0f);
    engine.mix(out.data(), kQuantum);
    // Legacy: the very first mixed quantum already contains the voice.
    const long long onset = firstAudibleFrame(out, 0.02f);
    EXPECT(onset >= 0 && onset <= 4, "legacy onset at %lld", onset);
    engine.deinit();
}

// A real in-memory Wav (the restorable built-in source): retroactive play
// must be accepted and land at the playhead.
void testWavRetroactive()
{
    Rig rig;
    // 8192 mono frames: 64-frame full-scale pulse at the start, then silence.
    std::vector<short> pcm(8192, 0);
    for (int i = 0; i < 64; ++i)
        pcm[i] = 32767;
    SoLoud::Wav wav;
    const SoLoud::result load = wav.loadRawWave16(
        pcm.data(), (unsigned int)pcm.size(), (float)kSampleRate, 1);
    EXPECT(load == SoLoud::SO_NO_ERROR, "loadRawWave16 failed: %d", load);

    rig.topUp();
    rig.discard(2048);
    const SoLoud::handle h = rig.engine.play(wav);
    EXPECT(h != 0, "play failed");

    std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= 0 && onset <= 4,
           "wav retroactive onset at %lld, expected ~0", onset);
}

// ---- 3D voices ------------------------------------------------------------

// play3dScheduled() at time 0 (behind the playhead, so clamped to it) is
// placed at the playhead, as playScheduled() is, instead of at the next
// mix quantum.
void testRetroactivePlay3dScheduledNow()
{
    Rig rig;
    PulseSource a(64, 1.0f);

    rig.topUp();
    rig.discard(2048);
    const unsigned long long eventReadPos = rig.readPos();

    const SoLoud::handle h = rig.engine.play3dScheduled(0, a, 0, 0, -1);
    EXPECT(h != 0, "play3dScheduled failed");
    EXPECT(rig.readPos() == eventReadPos, "read head moved by re-mix");

    std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= 0 && onset <= 4,
           "3d onset at frame %lld, expected ~0", onset);
}

// A play3dScheduled() time inside the window lands on its frame.
void testRetroactivePlay3dScheduledInWindow()
{
    Rig rig;
    PulseSource a(64, 1.0f);

    rig.topUp();
    rig.discard(2048);
    const SoLoud::time playhead = rig.engine.getPlayheadTime();
    rig.engine.play3dScheduled(playhead + 1000.0 / kSampleRate, a, 0, 0, -1);

    std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= 996 && onset <= 1004,
           "scheduled 3d onset at %lld, expected ~1000", onset);
}

// The re-mix keeps the voice's 3D gains: a voice placed at the playhead is
// as loud as the same voice placed at the next quantum.
void testRetroactivePlay3dKeepsItsGains()
{
    Rig rig;
    PulseSource a(256, 1.0f);
    // Linear falloff to silence at 10, so at 5.5 the gain is 0.5.
    a.set3dMinMaxDistance(1, 10);
    a.set3dAttenuation(SoLoud::AudioSource::LINEAR_DISTANCE, 1);

    rig.topUp();
    rig.discard(2048);
    rig.engine.play3dScheduled(0, a, 0, 0, -5.5f);
    std::vector<float> retro = rig.readAll();
    const long long retroOnset = firstAudibleFrame(retro, 0.02f);

    // The same voice at the write head: the legacy placement.
    rig.engine.play3dScheduled(rig.engine.getEngineTime(), a, 0, 0, -5.5f);
    rig.topUp();
    std::vector<float> legacy = rig.readAll();
    const long long legacyOnset = firstAudibleFrame(legacy, 0.02f);

    EXPECT(retroOnset >= 0 && legacyOnset >= 0, "a voice was not heard");
    if (retroOnset >= 0 && legacyOnset >= 0)
    {
        const float retroLevel = std::fabs(retro[(retroOnset + 128) * 2]);
        const float legacyLevel = std::fabs(legacy[(legacyOnset + 128) * 2]);
        EXPECT(retroLevel > 0.2f && retroLevel < 0.5f,
               "3d gain lost in the re-mix: %f", retroLevel);
        EXPECT(std::fabs(retroLevel - legacyLevel) < 0.01f,
               "re-mixed level %f, legacy level %f", retroLevel, legacyLevel);
    }
}

// With distance delay, the voice starts after the travel time from the
// playhead, still inside the window.
void testRetroactivePlay3dDistanceDelay()
{
    Rig rig;
    PulseSource a(64, 1.0f);
    a.set3dDistanceDelay(true);

    rig.topUp();
    rig.discard(2048);
    // 441 frames (10 ms) at the default speed of sound of 343.
    const float distance = 343.0f * 441.0f / (float)kSampleRate;
    rig.engine.play3dScheduled(0, a, 0, 0, -distance);

    std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= 437 && onset <= 445,
           "distance-delayed onset at %lld, expected ~441", onset);
}

// A retroactive stop() silences the voice from the playhead on, with the
// ended callback firing exactly once.
void testRetroactiveStop()
{
    Rig rig;
    static std::atomic<int> endedCount{0};
    endedCount = 0;
    rig.engine.setVoiceEndedCallback([](unsigned int*, double) { endedCount++; });

    PulseSource a(8192, 0.5f);  // long pulse covering the whole window
    const SoLoud::handle h = rig.engine.play(a);
    rig.topUp();
    rig.discard(2048);

    rig.engine.stop(h);

    std::vector<float> buf = rig.readAll();
    // The stop lands at the playhead = frame 0 of the unread window.
    EXPECT(allSilent(buf, 4, 0.02f), "retroactive stop left audio in window");
    rig.topUp();
    rig.discard(rig.available());
    EXPECT(endedCount == 1, "ended fired %d times for retroactive stop",
           endedCount.load());
    rig.engine.setVoiceEndedCallback(nullptr);
}

// A retroactive setVolume() takes effect at (quantum-accurately around) the
// playhead instead of at the next mix quantum.
void testRetroactiveVolume()
{
    Rig rig;
    PulseSource a(8192, 1.0f);
    const SoLoud::handle h = rig.engine.play(a);
    rig.topUp();
    rig.discard(2500);  // playhead mid-quantum (boundaries at 2048/3072)

    rig.engine.setVolume(h, 0.25f);

    std::vector<float> buf = rig.readAll();
    const unsigned int frames = (unsigned int)(buf.size() / 2);
    EXPECT(frames > 1200, "window too small: %u", frames);
    // Before the fader tick: original level. After the quantum containing the
    // playhead (frame 3072-2500=572 in window coords): reduced level.
    double early = 0, late = 0;
    for (unsigned int i = 0; i < 100; ++i)
        early += std::fabs(buf[i * 2]);
    for (unsigned int i = 700; i < 800 && i < frames; ++i)
        late += std::fabs(buf[i * 2]);
    EXPECT(late < early * 0.5,
           "volume change not audible in window (early %f, late %f)", early,
           late);
    // Roughly the requested ratio (the exact level passes through panning and
    // the post-clip scaler, so compare ratios, not absolutes).
    EXPECT(late > early * 0.1, "late level implausibly low (%f vs %f)", late,
           early);
}

// A retroactive setVolume() must survive a later rollback: the parameter
// journal re-applies it when a subsequent retroactive play crosses its time.
// A reference engine without the volume change provides the full-level
// baseline.
void testParamJournalReplay()
{
    Rig ref;
    PulseSource dcRef(8192, 1.0f);
    ref.engine.play(dcRef);
    ref.topUp();
    ref.discard(2560);
    std::vector<float> refBuf = ref.readAll();

    Rig rig;
    PulseSource a(8192, 1.0f);
    PulseSource b(64, 0.5f);

    const SoLoud::handle h = rig.engine.play(a);
    rig.topUp();
    rig.discard(2048);
    rig.engine.setVolume(h, 0.25f);  // retroactive, at playhead (frame 2048)
    rig.discard(512);                // playhead at 2560
    rig.engine.play(b);              // rollback crosses the volume change

    std::vector<float> buf = rig.readAll();
    const unsigned int frames = (unsigned int)(buf.size() / 2);
    EXPECT(frames >= 1100 && refBuf.size() == buf.size(),
           "window size mismatch (%u vs %llu)", frames,
           (unsigned long long)refBuf.size());

    // A alone, well past the quantum containing the event (the change ramps
    // across one quantum): frames [700,800) in both windows.
    double rigA = 0, refA = 0;
    for (unsigned int i = 700; i < 800; ++i) {
        rigA += std::fabs(buf[i * 2]);
        refA += std::fabs(refBuf[i * 2]);
    }
    // The reduced level must be ~1/4 of the reference; if the param journal
    // were lost, it would equal the reference instead.
    EXPECT(rigA > refA * 0.1 && rigA < refA * 0.5,
           "A level after rollback: %f (reference %f, want ~0.25x)", rigA,
           refA);
    // B (0.5 pulse at the window start) adds on top of the reduced A.
    double duringB = 0;
    for (unsigned int i = 4; i < 60; ++i)
        duringB += std::fabs(buf[i * 2]);
    EXPECT(duringB / 56 > (rigA / 100) * 1.3,
           "B not audible on top of A (during %f, A %f)", duringB / 56,
           rigA / 100);
}

// A retroactive setPause() silences the voice around the playhead: the pause
// scheduler ticks at quantum boundaries, so it can take effect up to one
// quantum early (still far ahead of the legacy next-write-head behavior).
void testRetroactivePause()
{
    Rig rig;
    PulseSource a(8192, 1.0f);
    const SoLoud::handle h = rig.engine.play(a);
    rig.topUp();
    rig.discard(2500);  // playhead mid-quantum

    rig.engine.setPause(h, true);

    std::vector<float> buf = rig.readAll();
    // Silent from at most one quantum (1024 frames) after the playhead.
    EXPECT(allSilent(buf, 1032, 0.02f),
           "retroactive pause left audio after one quantum");
    // Legacy control: with the ring disabled the pause lands at the next mix
    // quantum (the write head), leaving the whole window sounding.
}

// An in-window scheduleStopAt stops the voice at exactly the scheduled time,
// not at the write head.
void testScheduledStopInWindow()
{
    Rig rig;
    static std::atomic<int> endedCount{0};
    endedCount = 0;
    rig.engine.setVoiceEndedCallback([](unsigned int*, double) { endedCount++; });

    PulseSource a(8192, 0.5f);
    const SoLoud::handle h = rig.engine.play(a);
    rig.topUp();
    rig.discard(2048);  // playhead at 2048

    const SoLoud::time t = rig.engine.getPlayheadTime() + 1000.0 / kSampleRate;
    rig.engine.scheduleStopAt(h, t);

    std::vector<float> buf = rig.readAll();
    // Audible until ~1000 frames into the window, silent after.
    EXPECT(!allSilent(buf, 0, 0.02f), "voice silent before the stop time");
    EXPECT(allSilent(buf, 1000 + 8, 0.02f),
           "voice audible past the scheduled stop");
    rig.topUp();
    rig.discard(rig.available());
    EXPECT(endedCount == 1, "ended fired %d times for scheduled stop",
           endedCount.load());
    rig.engine.setVoiceEndedCallback(nullptr);
}

// An in-window scheduleFadeAt starts the fade at the scheduled time instead
// of at the write head. Fader ticks are per-quantum, so the fade smears by up
// to one quantum; assert on coarse level regions.
void testScheduledFadeInWindow()
{
    Rig rig;
    PulseSource a(8192, 1.0f);
    const SoLoud::handle h = rig.engine.play(a);
    rig.topUp();
    rig.discard(1024);  // playhead at 1024; window is 3072 frames

    // Fade to 0 over 500 frames, starting 500 frames ahead of the playhead.
    const SoLoud::time t = rig.engine.getPlayheadTime() + 500.0 / kSampleRate;
    rig.engine.scheduleFadeAt(h, t, 0.0f, 500.0 / kSampleRate, false);

    std::vector<float> buf = rig.readAll();
    const unsigned int frames = (unsigned int)(buf.size() / 2);
    EXPECT(frames > 2100, "window too small: %u", frames);
    double start = 0, mid = 0;
    for (unsigned int i = 0; i < 50; ++i)
        start += std::fabs(buf[i * 2]);
    for (unsigned int i = 1500; i < 1600 && i < frames; ++i)
        mid += std::fabs(buf[i * 2]);
    // Legacy behavior (fade from the write head) would leave the whole window
    // at full level; the retroactive fade must be well into its ramp by
    // frame 1500 and done before frame 2100.
    EXPECT(mid < start * 0.7, "fade not started in window (%f vs %f)", mid,
           start);
    EXPECT(allSilent(buf, 2100, 0.02f), "fade not finished in window");
}

// A fade shorter than 8 ms followed by a stop (scheduleFadeAt with
// aThenStop), asked for a time at or behind the playhead, is placed
// retroactively. When the re-mix is refused, here by a voice that cannot be
// restored, the fade goes forward from the write head, and its stop must come
// at its end. It was left at the playhead plus the fade time, already behind
// the write head: the voice was cut at once, at full level.
void testShortFadeThenStopWhenTheRemixIsRefused()
{
    Rig rig;
    NonRestorableDcSource dc;
    const SoLoud::handle h = rig.engine.play(dc);
    rig.topUp();
    rig.discard(2048);

    const unsigned int fadeFrames = 200;  // 4.5 ms
    rig.engine.scheduleFadeAt(h, 0, 0.0f,
                              static_cast<double>(fadeFrames) / kSampleRate,
                              true);

    // What the device plays from here on: the rest of the window, already
    // mixed at full level, then the fade, then nothing.
    std::vector<float> out = rig.readAll();
    for (int i = 0; i < 3; ++i) {
        rig.topUp();
        const std::vector<float> more = rig.readAll();
        out.insert(out.end(), more.begin(), more.end());
    }
    const unsigned int frames = (unsigned int)(out.size() / 2);
    const float level = std::fabs(out[0]);
    EXPECT(level > 0.05f, "the voice is not heard before its fade (%f)",
           level);

    float maxStep = 0.0f;
    unsigned int fading = 0;
    for (unsigned int i = 1; i < frames; ++i) {
        maxStep = std::max(maxStep,
                           std::fabs(out[i * 2] - out[(i - 1) * 2]));
        const float a = std::fabs(out[i * 2]);
        if (a > level * 0.01f && a < level * 0.99f)
            ++fading;
    }
    EXPECT(maxStep < level * 0.05f,
           "the voice was cut instead of faded: largest step %f at level %f",
           maxStep, level);
    EXPECT(fading > fadeFrames / 2 && fading <= fadeFrames,
           "%u frames of fade, expected about %u", fading, fadeFrames);
    EXPECT(allSilent(out, frames - 64, 1e-6f), "the voice still sounds");
    EXPECT(!rig.engine.isValidVoiceHandle(h),
           "the voice did not stop after its fade");
}

// What a fade out looks like in one channel of the output, from a frame on.
struct FadeShape {
    float level = 0.0f;         // of that frame
    float maxStep = 0.0f;       // largest change between two frames
    unsigned int fading = 0;    // frames between 1% and 99% of the level
    long long firstFading = -1; // the first of them
};

FadeShape fadeShape(const std::vector<float>& out, unsigned int channel,
                    unsigned int from = 0) {
    FadeShape shape;
    const unsigned int frames = (unsigned int)(out.size() / 2);
    if (frames <= from)
        return shape;
    shape.level = std::fabs(out[from * 2 + channel]);
    for (unsigned int i = from + 1; i < frames; ++i) {
        shape.maxStep = std::max(
            shape.maxStep,
            std::fabs(out[i * 2 + channel] - out[(i - 1) * 2 + channel]));
        const float a = std::fabs(out[i * 2 + channel]);
        if (a > shape.level * 0.01f && a < shape.level * 0.99f) {
            ++shape.fading;
            if (shape.firstFading < 0)
                shape.firstFading = i;
        }
    }
    return shape;
}

// Whether [shape] is a linear fade to silence of `fadeFrames` frames that
// starts at frame `start`: 98% of it is between 1% and 99% of the level,
// from 1% of its length on.
bool isLinearFade(const FadeShape& shape, unsigned int start,
                  unsigned int fadeFrames) {
    const long long fading = (long long)(fadeFrames * 0.98);
    const long long first = (long long)start + (long long)(fadeFrames * 0.01);
    return shape.maxStep < shape.level * 2.0f / fadeFrames &&
           (long long)shape.fading >= fading - 3 &&
           (long long)shape.fading <= fading + 3 &&
           shape.firstFading >= first - 3 && shape.firstFading <= first + 3;
}

// stopWithFade with the ring. The fade is a ramp of the voice's declick gain
// that goes forward from the write head, whatever its length: the window
// already mixed plays at full level, then the fade, exactly as long as
// asked, and the voice ends. Nothing is re-mixed and nothing steps.
void testStopWithFade()
{
    for (const unsigned int fadeFrames : {882u, 176u}) {  // 20 ms, 4 ms
        Rig rig;
        PulseSource dc(1u << 24, 0.5f);
        const SoLoud::handle h = rig.engine.play(dc);
        rig.topUp();
        rig.discard(2048);
        const unsigned int window = rig.available();

        rig.engine.stopWithFade(
            h, static_cast<double>(fadeFrames) / kSampleRate);
        EXPECT(rig.engine.isValidVoiceHandle(h),
               "fade of %u: the voice ended before its fade", fadeFrames);
        EXPECT(rig.engine.getVolume(h) == 1.0f,
               "fade of %u: the fade moved the volume of the voice to %f",
               fadeFrames, rig.engine.getVolume(h));

        std::vector<float> out = rig.readAll();
        for (int i = 0; i < 3; ++i) {
            rig.topUp();
            const std::vector<float> more = rig.readAll();
            out.insert(out.end(), more.begin(), more.end());
        }
        const unsigned int frames = (unsigned int)(out.size() / 2);
        const FadeShape shape = fadeShape(out, 0);
        EXPECT(shape.level > 0.05f, "fade of %u: the voice is not heard (%f)",
               fadeFrames, shape.level);
        EXPECT(isLinearFade(shape, window, fadeFrames),
               "fade of %u from the write head (%u): %u frames of fade from "
               "frame %lld, largest step %f at level %f", fadeFrames, window,
               shape.fading, shape.firstFading, shape.maxStep, shape.level);
        EXPECT(allSilent(out, frames - 64, 1e-6f),
               "fade of %u: the voice still sounds", fadeFrames);
        EXPECT(!rig.engine.isValidVoiceHandle(h),
               "fade of %u: the voice did not stop after its fade",
               fadeFrames);
    }
}

// A fade out and a rollback of the window. The ramp is not in the voice's
// volume, which the journal and the checkpoints already carry: a sound
// played at the playhead while a voice fades out (or right after it ended)
// restores a checkpoint and mixes the window again, and the fade must come
// out the same, once, at the same place.
//
// `what` is what the fade is for, and so what follows it: "stop" (the voice
// ends), "pause" (it is paused) or "hold" (the first half of a seek with a
// fade: it plays on in silence). "scheduled stop" is the fade before a stop
// of scheduleStopAt(), asked for the same place: its gain is not a ramp the
// voice holds but comes from the samples left before the stop, which a
// rollback counts again.
//
// The voice that fades is on the left channel, the sound that rolls the
// window back on the right one.
//
//   before   nothing of the fade is mixed yet: the checkpoint predates the
//            command, and the journal puts the ramp back at its time;
//   during   the playhead is inside the fade: the checkpoint holds the ramp;
//   after    the voice has ended inside the window. An instance the engine
//            kept plays its fade and its end again; for one it did not
//            keep, the new sound waits for the write head instead.
void fadeOutAndARollback(const std::string& what)
{
    struct Case {
        const char* name;
        unsigned int fadeFrames;
        bool mixOn;             // mix on after the command
        unsigned int readOn;    // then let the device read this much
    };
    const Case cases[] = {
        {"before", 882, false, 0},
        {"during", 6000, true, 3072},
        {"after", 500, true, 0},
    };
    for (const Case& c : cases) {
        Rig rig;
        PulseSource dc(1u << 24, 0.5f);
        PulseSource click(64, 0.5f);
        const SoLoud::handle h = rig.engine.play(dc, 1.0f, -1.0f);
        rig.topUp();

        // Everything the device reads, from the start of the voice.
        std::vector<float> out(2048 * 2);
        rig.engine.mRenderRing.read(out.data(), 2048);
        const unsigned int fadeStart = 2048 + rig.available();

        const double fade = static_cast<double>(c.fadeFrames) / kSampleRate;
        const std::string name = what + ", " + c.name;
        if (what == "stop")
            rig.engine.stopWithFade(h, fade);
        else if (what == "scheduled stop")
            rig.engine.scheduleStopAt(
                h,
                rig.engine.getPlayheadTime() +
                    static_cast<double>(rig.available() + c.fadeFrames) /
                        kSampleRate,
                fade);
        else if (what == "pause")
            rig.engine.setPauseWithFade(h, true, fade);
        else
            rig.engine.fadeOutAndHold(h, fade);
        if (c.mixOn) {
            rig.topUp();
            if (c.readOn > 0) {
                std::vector<float> more(c.readOn * 2);
                rig.engine.mRenderRing.read(more.data(), c.readOn);
                out.insert(out.end(), more.begin(), more.end());
                rig.topUp();
            }
        }
        const bool stops = what == "stop" || what == "scheduled stop";
        const bool endedInTheWindow = !rig.engine.isValidVoiceHandle(h);
        const bool fadedInTheWindow = stops
            ? endedInTheWindow
            : rig.engine.getFadeOutTimeLeft(h) == 0;
        EXPECT(fadedInTheWindow == (std::string(c.name) == "after"),
               "%s: the fade %s over before the rollback", name.c_str(),
               fadedInTheWindow ? "was" : "was not");

        const unsigned int playhead = (unsigned int)(out.size() / 2);
        rig.engine.play(click, 1.0f, 1.0f);

        for (int i = 0; i < 5; ++i) {
            const std::vector<float> more = rig.readAll();
            out.insert(out.end(), more.begin(), more.end());
            rig.topUp();
        }
        const unsigned int frames = (unsigned int)(out.size() / 2);

        // The click is heard at the playhead: the window was mixed again.
        // A rewrite that starts inside a quantum crossfades first, and the
        // new voice starts after that.
        long long clickAt = -1;
        for (unsigned int i = 0; i < frames && clickAt < 0; ++i) {
            if (std::fabs(out[i * 2 + 1]) > 0.02f)
                clickAt = i;
        }
        if (!endedInTheWindow || gRetirablePulses) {
            EXPECT(clickAt >= (long long)playhead &&
                       clickAt <= (long long)playhead +
                                      RETRO_REWRITE_CROSSFADE_FRAMES + 4,
                   "%s: the click is at frame %lld, the playhead at %u: the "
                   "window was not mixed again", name.c_str(), clickAt, playhead);
        } else {
            EXPECT(clickAt >= 0, "%s: the click is not heard", name.c_str());
        }

        // The first frames of a voice are its start, not its level.
        const FadeShape shape = fadeShape(out, 0, 1024);
        EXPECT(shape.level > 0.05f, "%s: the voice is not heard (%f)", name.c_str(),
               shape.level);
        EXPECT(isLinearFade(shape, fadeStart, c.fadeFrames),
               "%s: a fade of %u from frame %u came out as %u frames of fade "
               "from frame %lld, largest step %f at level %f", name.c_str(),
               c.fadeFrames, fadeStart, shape.fading, shape.firstFading,
               shape.maxStep, shape.level);
        // A voice held in silence comes back by itself later on.
        const unsigned int silentUntil = std::min(
            frames, fadeStart + c.fadeFrames + kSampleRate / 2);
        bool silentAfter = true;
        for (unsigned int i = fadeStart + c.fadeFrames + 1; i < silentUntil;
             ++i) {
            if (std::fabs(out[i * 2]) > 1e-6f)
                silentAfter = false;
        }
        EXPECT(silentAfter, "%s: the voice sounds after its fade",
               name.c_str());
        if (stops) {
            EXPECT(!rig.engine.isValidVoiceHandle(h),
                   "%s: the voice did not stop after its fade", name.c_str());
        } else {
            EXPECT(rig.engine.isValidVoiceHandle(h), "%s: the voice ended",
                   name.c_str());
            EXPECT(rig.engine.getFadeOutTimeLeft(h) == 0,
                   "%s: the fade is still running", name.c_str());
            EXPECT(rig.engine.getPause(h) == (what == "pause"),
                   "%s: the voice is %s", name.c_str(),
                   rig.engine.getPause(h) ? "paused" : "not paused");
        }
    }
}

void testStopWithFadeAndARollback() { fadeOutAndARollback("stop"); }
void testPauseWithFadeAndARollback() { fadeOutAndARollback("pause"); }
void testHoldAndARollback() { fadeOutAndARollback("hold"); }
void testScheduledStopWithFadeAndARollback()
{
    fadeOutAndARollback("scheduled stop");
}

// The largest distance of one channel of [out] from a voice of level
// `level` that a scheduled stop ends `stopFrames` frames after the first of
// [out], with its fade over the last `fadeFrames` of them: linear, silent
// on the last frame before the stop. The first `skip` frames are only
// checked to lie between that and the level (the crossfade of a rewrite
// that starts inside a quantum).
double stopFadeError(const std::vector<float>& out, unsigned int channel,
                     float level, long long stopFrames, long long fadeFrames,
                     unsigned int skip = 0) {
    const unsigned int frames = (unsigned int)(out.size() / 2);
    double err = 0;
    for (unsigned int i = 0; i < frames; ++i) {
        const long long r = stopFrames - 1 - (long long)i;
        double want = level;
        if (r < 0)
            want = 0;
        else if (r < fadeFrames)
            want = level * (double)r / (double)fadeFrames;
        const double got = out[i * 2 + channel];
        if (i < skip) {
            if (got < want)
                err = std::max(err, want - got);
            if (got > level)
                err = std::max(err, got - (double)level);
        } else {
            err = std::max(err, std::fabs(got - want));
        }
    }
    return err;
}

// Reads `frames` frames from the ring and returns the left level of the
// last one.
float readLevel(Rig& rig, unsigned int frames) {
    std::vector<float> buf(frames * 2);
    rig.engine.mRenderRing.read(buf.data(), frames);
    return buf[(frames - 1) * 2];
}

// Everything the device reads from here on: at least `frames` frames.
std::vector<float> readOn(Rig& rig, unsigned int frames) {
    std::vector<float> out = rig.readAll();
    while (out.size() / 2 < frames) {
        rig.topUp();
        const std::vector<float> more = rig.readAll();
        out.insert(out.end(), more.begin(), more.end());
    }
    return out;
}

// scheduleStopAt with a fade, and the ring. The fade ends on the stop and
// the stop is on its sample, wherever they are: inside the window already
// mixed (which is mixed again from where the fade starts), across the write
// head, or past it. A fade that should have started before the playhead
// starts there, at full level, and takes the time there is.
void testScheduledStopWithFade()
{
    struct Case {
        const char* name;
        unsigned int playhead;  // frames the device has read
        unsigned int stop;      // frames from the playhead to the stop
        unsigned int fade;      // asked
        unsigned int wantFade;  // heard
    };
    const Case cases[] = {
        {"inside the window", 2048, 1500, 500, 500},
        {"inside a quantum of the window", 2348, 1100, 300, 300},
        {"from the playhead", 2048, 400, 2000, 400},
        {"from a playhead inside a quantum", 2348, 400, 2000, 400},
        {"a stop past the write head, the fade from the window", 2048, 3000,
         2000, 2000},
        {"a stop past the write head, the fade from the playhead", 2048, 3000,
         5000, 3000},
        {"the fade from the write head", 2048, 3048, 1000, 1000},
        {"past the write head", 2048, 6000, 1000, 1000},
    };
    static std::atomic<int> endedCount{0};
    // scheduleStop() with a fade is the same stop, its time counted from
    // what is heard: from the playhead.
    for (const bool fromNow : {false, true})
    for (const Case& c : cases) {
        Rig rig;
        endedCount = 0;
        rig.engine.setVoiceEndedCallback([](unsigned int*, double) { endedCount++; });
        PulseSource dc(1u << 24, 0.5f);
        const SoLoud::handle h = rig.engine.play(dc, 1.0f, -1.0f);
        rig.topUp();
        const float level = readLevel(rig, c.playhead);
        EXPECT(level > 0.05f, "%s: the voice is not heard (%f)", c.name,
               level);

        if (fromNow) {
            rig.engine.scheduleStop(
                h, static_cast<double>(c.stop) / kSampleRate,
                static_cast<double>(c.fade) / kSampleRate);
        } else {
            rig.engine.scheduleStopAt(
                h,
                rig.engine.getPlayheadTime() +
                    static_cast<double>(c.stop) / kSampleRate,
                static_cast<double>(c.fade) / kSampleRate);
        }
        EXPECT(rig.engine.getVolume(h) == 1.0f ||
                   !rig.engine.isValidVoiceHandle(h),
               "%s: the fade moved the volume of the voice", c.name);

        const std::vector<float> out = readOn(rig, c.stop + 2 * kQuantum);
        // A rewrite that starts inside a quantum crossfades from what the
        // window held.
        const unsigned int skip = c.playhead % kQuantum != 0
            ? RETRO_REWRITE_CROSSFADE_FRAMES : 0;
        const double err =
            stopFadeError(out, 0, level, c.stop, c.wantFade, skip);
        EXPECT(err <= 1e-5,
               "%s, %s: a stop %u frames from the playhead with a fade of %u "
               "is off a fade of %u by %g", c.name,
               fromNow ? "scheduleStop" : "scheduleStopAt", c.stop, c.fade,
               c.wantFade, err);
        EXPECT(!rig.engine.isValidVoiceHandle(h), "%s: the voice did not end",
               c.name);
        EXPECT(endedCount == 1, "%s: the voice ended %d times", c.name,
               endedCount.load());
        rig.engine.setVoiceEndedCallback(nullptr);
    }
}

// The same when the window cannot be mixed again, here for a voice that
// cannot be restored. Nothing changes before the write head: a stop past it
// keeps its sample, and its fade starts at the write head at the earliest.
// A stop inside the window comes late, at the write head, as it does
// without a fade, and the fade comes with it, as long as it would have been
// heard, instead of a cut at full level.
void testScheduledStopWithFadeWhenTheRemixIsRefused()
{
    struct Case {
        const char* name;
        unsigned int stop;      // frames from the playhead, asked
        unsigned int fade;
        unsigned int wantStop;  // heard
        unsigned int wantFade;
    };
    // The playhead is at 2048 and the write head 2048 frames further on.
    const Case cases[] = {
        {"past the write head", 4000, 500, 4000, 500},
        {"a fade across the write head", 2500, 1000, 2500, 452},
        {"inside the window", 1000, 500, 2548, 500},
        {"inside the window, a fade from the playhead", 300, 1000, 2348, 300},
    };
    for (const Case& c : cases) {
        Rig rig;
        NonRestorableDcSource dc;
        const SoLoud::handle h = rig.engine.play(dc);
        rig.topUp();
        const float level = readLevel(rig, 2048);
        EXPECT(level > 0.05f, "%s: the voice is not heard (%f)", c.name,
               level);
        EXPECT(rig.available() == 2048, "%s: a window of %u frames", c.name,
               rig.available());

        rig.engine.scheduleStopAt(
            h,
            rig.engine.getPlayheadTime() +
                static_cast<double>(c.stop) / kSampleRate,
            static_cast<double>(c.fade) / kSampleRate);

        const std::vector<float> out = readOn(rig, c.wantStop + 2 * kQuantum);
        const double err =
            stopFadeError(out, 0, level, c.wantStop, c.wantFade);
        EXPECT(err <= 1e-5,
               "%s: a stop %u frames from the playhead with a fade of %u is "
               "off a stop at %u with a fade of %u by %g", c.name, c.stop,
               c.fade, c.wantStop, c.wantFade, err);
        EXPECT(!rig.engine.isValidVoiceHandle(h), "%s: the voice did not end",
               c.name);
    }
    // Without a fade the stop is the one it was: at once, at the write head.
    {
        Rig rig;
        NonRestorableDcSource dc;
        const SoLoud::handle h = rig.engine.play(dc);
        rig.topUp();
        const float level = readLevel(rig, 2048);
        rig.engine.scheduleStopAt(
            h, rig.engine.getPlayheadTime() + 1000.0 / kSampleRate);
        EXPECT(!rig.engine.isValidVoiceHandle(h),
               "a stop without a fade waited");
        const std::vector<float> out = readOn(rig, 2048 + 2 * kQuantum);
        EXPECT(stopFadeError(out, 0, level, 2048, 0) <= 1e-6,
               "a stop without a fade is off by %g",
               stopFadeError(out, 0, level, 2048, 0));
    }
}

// A stop scheduled again while the fade of the one before is in the window
// and at the write head. Mixing the window again for the new stop would
// start it at full level, a step under the playhead: the new stop goes
// forward from the write head instead, where the sound comes back to full
// level by itself, and the new fade starts from there.
void testAStopScheduledAgainDuringItsFade()
{
    Rig rig;
    PulseSource dc(1u << 24, 0.5f);
    const SoLoud::handle h = rig.engine.play(dc, 1.0f, -1.0f);
    rig.topUp();
    const float level = readLevel(rig, 2048);

    // A fade of 8000 frames that starts 1000 frames from the playhead.
    const SoLoud::time first = rig.engine.getPlayheadTime();
    rig.engine.scheduleStopAt(h, first + 9000.0 / kSampleRate,
                              8000.0 / kSampleRate);
    // The device reads into the fade, and the mixer goes on.
    std::vector<float> out(1600 * 2);
    rig.engine.mRenderRing.read(out.data(), 1600);
    rig.topUp();
    const unsigned int writeHead = 1600 + rig.available();
    // The first fade is still running there, and the new one would start
    // between the playhead and the write head.
    EXPECT(writeHead > 1600 + 2000 && writeHead + 1000 < 9000,
           "the write head is %u frames on", writeHead);
    EXPECT(rig.engine.isValidVoiceHandle(h), "the voice ended in its fade");

    // The new stop is 1000 frames past the write head, and its fade would
    // start inside the window.
    rig.engine.scheduleStopAt(
        h, first + static_cast<double>(writeHead + 1000) / kSampleRate,
        3000.0 / kSampleRate);
    const std::vector<float> more = readOn(rig, writeHead + 2 * kQuantum);
    out.insert(out.end(), more.begin(), more.end());

    float maxStep = 0.0f;
    for (unsigned int i = 1; i < out.size() / 2; ++i)
        maxStep = std::max(maxStep,
                           std::fabs(out[i * 2] - out[(i - 1) * 2]));
    // The way back to full level takes DECLICK_RELEASE_TIME for a whole
    // gain, under a fade of the 1000 frames there are.
    const double back =
        SoLoud::AudioSourceInstance::DECLICK_RELEASE_TIME * kSampleRate;
    EXPECT(maxStep <= level * (1.0 / back + 1.0 / 1000.0) * 1.05,
           "a stop scheduled again during its fade: a step of %f at level "
           "%f", maxStep, level);
    // The first fade is heard up to the write head.
    const double atWriteHead = level * (9000.0 - writeHead) / 8000.0;
    EXPECT(std::fabs(out[(writeHead - 1) * 2] - atWriteHead) <= level * 0.001,
           "the first fade is at %f before the write head, expected %f",
           out[(writeHead - 1) * 2], atWriteHead);
    // The new stop is on its sample.
    const unsigned int stop = writeHead + 1000;
    EXPECT(out[(stop - 100) * 2] > level * 0.05f,
           "the voice is silent before its new stop (%f)",
           out[(stop - 100) * 2]);
    EXPECT(allSilent(out, stop - 1, 1e-6f),
           "the voice sounds after its new stop");
    EXPECT(!rig.engine.isValidVoiceHandle(h),
           "the voice did not end at its new stop");
}

// The way back: the fade in after a pause, after the hold and the seek of a
// seek with a fade, or of a fade to a pause that is turned back half way. It
// replaces a ramp the journal holds, and the journal keeps one for each
// voice, so the voice is pinned instead: no rollback goes back past it.
//
// Each case is mixed twice, the second time with a sound played at the
// playhead after the way back has begun. That sound is on the right channel;
// the left one, where the voice fades, must come out the same.
std::vector<float> fadeBackIn(const std::string& what, bool withClick,
                              unsigned int* fadeFramesOut)
{
    Rig rig;
    PulseSource dc(1u << 24, 0.5f);
    PulseSource click(64, 0.5f);
    const SoLoud::handle h = rig.engine.play(dc, 1.0f, -1.0f);
    rig.topUp();
    std::vector<float> out = rig.readAll();
    rig.topUp();
    const auto readOn = [&](int times) {
        for (int i = 0; i < times; ++i) {
            const std::vector<float> more = rig.readAll();
            out.insert(out.end(), more.begin(), more.end());
            rig.topUp();
        }
    };
    const auto readPart = [&](unsigned int frames) {
        std::vector<float> part(frames * 2);
        rig.engine.mRenderRing.read(part.data(), frames);
        out.insert(out.end(), part.begin(), part.end());
    };

    // A fade turned back must be longer than the window, or it would be
    // over, and the voice paused, at the write head.
    const unsigned int fadeFrames =
        what == "turned back" ? rig.available() * 4 : 882;
    *fadeFramesOut = fadeFrames;
    const double fade = static_cast<double>(fadeFrames) / kSampleRate;

    if (what == "pause") {
        rig.engine.setPauseWithFade(h, true, fade);
        readOn(6);
        EXPECT(rig.engine.getFadeOutTimeLeft(h) == 0 && rig.engine.getPause(h),
               "%s: the voice is not paused", what.c_str());
        rig.engine.setPauseWithFade(h, false, fade);
    } else if (what == "seek") {
        rig.engine.fadeOutAndHold(h, fade);
        readOn(6);
        EXPECT(rig.engine.getFadeOutTimeLeft(h) == 0,
               "%s: the fade out is not over", what.c_str());
        const SoLoud::result result =
            rig.engine.seek(h, rig.engine.getStreamPosition(h) + 1.0);
        EXPECT(result == SoLoud::SO_NO_ERROR, "%s: seek failed (%d)",
               what.c_str(), (int)result);
        rig.engine.fadeIn(h, fade);
    } else {
        rig.engine.setPauseWithFade(h, true, fade);
        readOn(1);
        EXPECT(rig.engine.getFadeOutTimeLeft(h) > 0,
               "%s: the fade to the pause is over already", what.c_str());
        rig.engine.setPauseWithFade(h, false, fade);
        EXPECT(!rig.engine.getPause(h), "%s: still paused", what.c_str());
    }
    rig.topUp();
    // The device is inside the window when the other sound is played.
    readPart(512);
    if (withClick)
        rig.engine.play(click, 1.0f, 1.0f);
    readOn(8);
    return out;
}

// The largest distance of the left channel of `buf` from a voice of level
// `level` that fades in over `fadeSamples` samples, and the frame of its
// first sample in `first`. That one is the frame before the first sound:
// the resampler gives a voice that enters the mix an empty history, so its
// first sample is a zero whatever the gain, and it is not compared.
double fadeInError(const std::vector<float>& buf, float level,
                   unsigned int fadeSamples, long long* first)
{
    const size_t frames = buf.size() / 2;
    size_t sound = frames;
    for (size_t i = 0; i < frames; ++i) {
        if (buf[i * 2] != 0.0f) {
            sound = i;
            break;
        }
    }
    *first = sound == frames ? -1 : (long long)sound - 1;
    if (sound == frames || sound == 0)
        return 1e9;
    const size_t start = sound - 1;
    double err = 0;
    for (size_t i = sound; i < frames; ++i) {
        const double k = (double)(i - start) + 1.0;
        const double want = k >= fadeSamples ? level : level * k / fadeSamples;
        err = std::max(err, std::fabs((double)buf[i * 2] - want));
    }
    return err;
}

// A voice that starts with a fade in (playScheduled with aFadeIn), and the
// ring. The fade in starts with the first sample of the voice and lasts its
// time, wherever the start is: at the playhead ("now": the window is mixed
// again, and the voice starts after the crossfade of the rewrite), further
// inside the window, or past the write head. The voice waits for its start
// in silence, for less than a mix quantum when the window is mixed again:
// the fade in must not be spent there.
void testFadeInOfAStart()
{
    constexpr unsigned int kFadeSamples = 882;
    for (const long ahead : {0L, 700L, 1000L, 5000L}) {
        Rig rig;
        PulseSource a(10000000, 1.0f);
        rig.topUp();
        rig.discard(2304);
        const SoLoud::time playhead = rig.engine.getPlayheadTime();
        const SoLoud::handle h = rig.engine.playScheduled(
            ahead == 0 ? 0.0 : playhead + (double)ahead / kSampleRate, a,
            -1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1, 0.0,
            (double)kFadeSamples / kSampleRate);
        EXPECT(h != 0, "%ld ahead: play failed", ahead);
        EXPECT(rig.engine.getVolume(h) == 1.0f, "%ld ahead: the volume is %f",
               ahead, rig.engine.getVolume(h));
        const std::vector<float> buf =
            readOn(rig, (unsigned int)ahead + kFadeSamples + 2048);
        const float level = buf[buf.size() - 2];
        EXPECT(level > 0.5f, "%ld ahead: the voice is not heard (%f)", ahead,
               level);
        long long first = -1;
        const double err = fadeInError(buf, level, kFadeSamples, &first);
        const long want = ahead < RETRO_REWRITE_CROSSFADE_FRAMES
                              ? RETRO_REWRITE_CROSSFADE_FRAMES
                              : ahead;
        EXPECT(first >= want && first <= want + 4,
               "%ld ahead: the voice starts at %lld, expected ~%ld", ahead,
               first, want);
        EXPECT(err < 1e-4, "%ld ahead: the fade in is off by %g", ahead, err);
    }

    // A rollback during the fade in (another voice starts) mixes it again
    // as it was: the birth of the voice is replayed with its fade in.
    {
        constexpr unsigned int kLong = 6000;
        Rig rig;
        PulseSource a(10000000, 1.0f);
        PulseSource silent(64, 0.0f);
        rig.topUp();
        rig.discard(2304);
        const SoLoud::time playhead = rig.engine.getPlayheadTime();
        rig.engine.playScheduled(playhead + 500.0 / kSampleRate, a, -1.0f, 0.0f,
                                 0, 1.0f, false, 0.0, 0.0, -1, -1, 0.0,
                                 (double)kLong / kSampleRate);
        std::vector<float> buf(1000 * 2);
        rig.engine.mRenderRing.read(buf.data(), 1000);
        rig.engine.play(silent);
        const std::vector<float> rest = readOn(rig, kLong + 2048);
        buf.insert(buf.end(), rest.begin(), rest.end());
        const float level = buf[buf.size() - 2];
        long long first = -1;
        const double err = fadeInError(buf, level, kLong, &first);
        EXPECT(first >= 500 && first <= 504,
               "the voice starts at %lld, expected ~500", first);
        EXPECT(err < 1e-4,
               "the fade in after a rollback during it is off by %g", err);
    }
}

void testFadeBackInAndARollback()
{
    for (const std::string what : {"pause", "seek", "turned back"}) {
        unsigned int fadeFrames = 0;
        const std::vector<float> alone = fadeBackIn(what, false, &fadeFrames);
        const std::vector<float> out = fadeBackIn(what, true, &fadeFrames);
        const unsigned int frames = (unsigned int)(out.size() / 2);
        EXPECT(out.size() == alone.size(), "%s: %zu frames and %zu",
               what.c_str(), out.size() / 2, alone.size() / 2);

        bool clickHeard = false;
        float difference = 0.0f;
        long long differsAt = -1;
        for (unsigned int i = 0; i < frames && i * 2 < alone.size(); ++i) {
            if (std::fabs(out[i * 2 + 1]) > 0.02f)
                clickHeard = true;
            const float d = std::fabs(out[i * 2] - alone[i * 2]);
            if (d > difference) {
                difference = d;
                differsAt = i;
            }
        }
        EXPECT(clickHeard, "%s: the other sound is not heard", what.c_str());
        EXPECT(difference < 1e-5f,
               "%s: the sound played at the playhead changed the fades of "
               "the voice by %f, at frame %lld", what.c_str(), difference,
               differsAt);

        const FadeShape shape = fadeShape(out, 0, 1024);
        EXPECT(shape.level > 0.05f, "%s: the voice is not heard (%f)",
               what.c_str(), shape.level);
        EXPECT(shape.maxStep < shape.level * 2.0f / fadeFrames,
               "%s: the largest step is %f at level %f: more than a ramp of "
               "%u frames makes", what.c_str(), shape.maxStep, shape.level,
               fadeFrames);
        EXPECT(std::fabs(std::fabs(out[(frames - 1) * 2]) - shape.level) <
                   shape.level * 0.01f,
               "%s: the voice did not come back to its level: %f of %f",
               what.c_str(), std::fabs(out[(frames - 1) * 2]), shape.level);
        if (what != "turned back") {
            // 98% of each of the two ramps is between 1% and 99% of the
            // level.
            const long long fading = (long long)(2 * fadeFrames * 0.98);
            EXPECT((long long)shape.fading >= fading - 6 &&
                       (long long)shape.fading <= fading + 6,
                   "%s: %u frames of fade, expected %lld (out and back in)",
                   what.c_str(), shape.fading, fading);
        } else {
            // Down for one window, to three quarters, and back up.
            float lowest = shape.level;
            for (unsigned int i = 1024; i < frames; ++i)
                lowest = std::min(lowest, std::fabs(out[i * 2]));
            EXPECT(std::fabs(lowest - shape.level * 0.75f) <
                       shape.level * 0.01f,
                   "%s: the fade turned back at %f of the level",
                   what.c_str(), lowest / shape.level);
        }
    }
}

// Regression test for Bug 1 (Moonlight.mid Channel 2 release fade erasure):
// scheduleFadeAt(..., thenStop: true) at mStreamTime (rel >= 0) followed by
// a retroactive play/playScheduled must NOT lose the volume fade while keeping
// mStopSamplesLeft.
void testWriteHeadScheduledFadeSurvivesRetroactivePlay()
{
    Rig rig;
    PulseSource bassOld(32768, 0.8f);
    PulseSource bassNew(32768, 0.1f);

    const SoLoud::handle hOld = rig.engine.play(bassOld);
    rig.topUp();
    rig.discard(2048);

    // Schedule NoteOff release fade at engineTime (rel == 0, non-retroactive
    // branch of scheduleFadeAt) over 4 quanta, with thenStop = true.
    const SoLoud::time now = rig.engine.getEngineTime();
    const SoLoud::time fadeDur = (4.0 * kQuantum) / kSampleRate;
    rig.engine.scheduleFadeAt(hOld, now, 0.0f, fadeDur, true);

    // Immediately trigger a retroactive play inside the render-ahead window
    // (simulating the next NoteOn or chord voice).
    rig.engine.play(bassNew, 0.0f);

    // Mix forward through the 4-quantum fade.
    std::vector<float> allSamples;
    for (int i = 0; i < 6; ++i) {
        rig.topUp();
        std::vector<float> chunk = rig.readAll();
        allSamples.insert(allSamples.end(), chunk.begin(), chunk.end());
    }

    // Verify that the volume faded down smoothly before stopping (no hard step
    // from full volume ~0.8 to 0.0).
    float maxStep = 0.0f;
    const size_t totalFrames = allSamples.size() / 2;
    for (size_t f = 1; f < totalFrames; ++f) {
        const float step = std::fabs(allSamples[f * 2] - allSamples[(f - 1) * 2]);
        if (step > maxStep)
            maxStep = step;
    }
    EXPECT(maxStep < 0.05f,
           "hard cutoff click after retroactive rollback: maxStep = %f", maxStep);
}

// Regression test for Bug 2 (resampler 512-sample block boundary phase-jump
// on pitch-shifted notes like Celesta_minimal.sf3 Channel 2 bass keys 37..30):
void testPitchShiftedResamplerBlockBoundaryContinuity()
{
    SoLoud::Soloud engine;
    const SoLoud::result initRes =
        engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER,
                    48000, kQuantum, 2);
    EXPECT(initRes == SoLoud::SO_NO_ERROR, "init failed: %d", initRes);

    // Pure 220 Hz sine wave at 48 kHz
    const unsigned int N = 16384;
    std::vector<float> sine(N);
    for (unsigned int i = 0; i < N; ++i) {
        sine[i] = 0.5f * std::sin(2.0 * M_PI * 220.0 * i / 48000.0);
    }
    SoLoud::Wav wav;
    wav.loadRawWave(sine.data(), N, 48000.0f, 1, true, false);

    // Pitch-down ratios matching Moonlight.mid Channel 2 bass notes on
    // Celesta_minimal.sf3 (rootKey 43 -> keys 37, 35, 33, 32, 30).
    const float scales[] = {0.70710678f, 0.62996052f, 0.56123102f, 0.52973155f, 0.47193716f};
    for (float scale : scales) {
        const SoLoud::handle h = engine.play(wav, 1.0f, 0.0f, false, 0);
        engine.setRelativePlaySpeed(h, scale);

        std::vector<float> out(kQuantum * 8 * 2, 0.0f);
        for (int q = 0; q < 8; ++q) {
            engine.mix(out.data() + q * kQuantum * 2, kQuantum);
        }
        engine.stop(h);

        float maxD2 = 0.0f;
        const unsigned int totalFrames = kQuantum * 8;
        for (unsigned int f = 10; f + 10 < totalFrames; ++f) {
            const float y0 = out[(f - 1) * 2];
            const float y1 = out[f * 2];
            const float y2 = out[(f + 1) * 2];
            const float d2 = std::fabs(y2 - 2.0f * y1 + y0);
            if (d2 > maxD2)
                maxD2 = d2;
        }
        // Ideal second derivative of 0.5*sin(2*pi*220*scale*t) is < 0.0005.
        // Before the fix, every 512 source samples had a phase jump of ~0.009.
        EXPECT(maxD2 < 0.0015f,
               "resampler 512-sample boundary phase-jump at scale=%f: maxD2=%f",
               scale, maxD2);
    }

    engine.deinit();
}

// Regression test for Bug 4 (sub-sample microsecond rounding of getEngineTime()
// at 48 kHz must not trigger a spurious rollback).
void testSubSampleMicrosecondRoundingNoSpuriousRollback()
{
    SoLoud::Soloud engine;
    engine.setRenderAheadConfig(kDevicePeriod, kRenderAhead);
    const SoLoud::result initRes =
        engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER,
                    48000, kQuantum, 2);
    EXPECT(initRes == SoLoud::SO_NO_ERROR, "init failed: %d", initRes);

    PulseSource a(16384, 0.5f);
    const SoLoud::handle h = engine.play(a);
    engine.renderRingTopUp_internal();

    // At 48 kHz, 4 * 1024 / 48000 = 0.085333333333... s.
    // Rounding down to integer microseconds gives 0.085333 s (0.333 us behind
    // mStreamTime, which is 0.016 samples).
    const SoLoud::time engineTime = engine.getEngineTime();
    const long long truncatedUs = (long long)std::floor(engineTime * 1e6);
    const SoLoud::time roundedTime = (SoLoud::time)truncatedUs / 1e6;

    // Must be treated as at the write head (no spurious rollback).
    engine.lockAudioMutex_internal();
    const int ci = engine.retroactiveBegin_internal(roundedTime);
    engine.unlockAudioMutex_internal();
    EXPECT(ci == -1,
           "sub-sample microsecond rounding triggered rollback to checkpoint %d",
           ci);

    engine.stop(h);
    engine.deinit();
}

// Regression test: when a voice born via playScheduled inside the render-ahead
// window is also captured into an intermediate checkpoint during a rollback,
// and subsequently has scheduleFadeAt(..., thenStop: true) scheduled while
// further retroactive plays occur, rollbackSamples must be added at most once
// per rollback so mStopSamplesLeft does not drift past the fade end.
void testRepeatedRollbacksDoNotDoubleExtendStopSamplesLeft()
{
    Rig rig;
    PulseSource a(32768, 0.6f);
    PulseSource b(32768, 0.1f);
    PulseSource c(32768, 0.1f);

    rig.topUp();
    rig.discard(1024); // playhead at 1024

    // Schedule voice A slightly ahead of the next quantum boundary (2048),
    // and trigger a rollback from playhead 1024 so checkpoint at 2048 is
    // re-captured with voice A present in cp.mVoices while A's BIRTH is at 2200.
    const SoLoud::time birthA = 2200.0 / kSampleRate;
    const SoLoud::handle hA = rig.engine.playScheduled(birthA, a);
    rig.engine.play(b, 0.0f); // rolls back to 1024 and re-captures 2048 with A in cp.mVoices

    // Advance playhead to 2048 (so next rollback restores checkpoint at 2048,
    // where A is in cp.mVoices AND A's BIRTH at 2200 is >= 2048).
    rig.discard(1024);
    const SoLoud::time fadeStart = rig.engine.getEngineTime();
    const SoLoud::time fadeDur = (2.0 * kQuantum) / kSampleRate; // 2048 samples
    rig.engine.scheduleFadeAt(hA, fadeStart, 0.0f, fadeDur, true);

    // Trigger another rollback to checkpoint 2048.
    rig.engine.play(c, 0.0f);

    // At this point, A's remaining stop countdown from writeHead (4096) should
    // be 2048 samples (2 quanta), NOT 4096 samples (4 quanta).
    for (int i = 0; i < 3; ++i) {
        rig.topUp();
        rig.discard(rig.available());
    }
    EXPECT(!rig.engine.isValidVoiceHandle(hA),
           "voice A should have stopped after its 2-quantum fade, not been extended by double rollbackSamples");
}

// Regression test: after >27,000 idle quanta (~10.5 minutes at 44.1 kHz),
// mStreamTime and cp.mRingWritePosition must remain aligned with mRenderRing
// so retroactive play does not run an extra remixQuantum_internal pass.
void testLongIdleNoStreamTimeOrRingDrift()
{
    Rig rig;
    rig.topUp();
    for (int i = 0; i < 30000; ++i) {
        rig.discard(kQuantum);
        rig.topUp();
    }

    const unsigned long long expectedWritePos =
        rig.engine.mRenderRing.getWritePosition();
    const double expectedTime =
        (double)expectedWritePos / (double)kSampleRate;
    EXPECT(std::fabs(rig.engine.getEngineTime() - expectedTime) < 1e-6,
           "engine time drifted after 30000 quanta: got %.9f, expected %.9f",
           rig.engine.getEngineTime(), expectedTime);

    PulseSource s(2048, 0.5f, true);
    rig.engine.play(s, 0.5f);

    EXPECT(std::fabs(rig.engine.getEngineTime() - expectedTime) < 1e-6,
           "retroactive play after long idle shifted engine time: got %.9f, expected %.9f",
           rig.engine.getEngineTime(), expectedTime);

    const std::vector<float> out = rig.readAll();
    const long long first = firstAudibleFrame(out, 1e-4f);
    EXPECT(first >= 0 && first < 64,
           "retroactive play after long idle must still be audible at playhead, got %lld",
           first);
}

// ---- Fade starting values ---------------------------------------------------

enum class FadePath { Direct, RingFallback, RingRetroactive };

const char* fadePathName(FadePath path)
{
    switch (path) {
    case FadePath::Direct: return "direct mix";
    case FadePath::RingFallback: return "ring, non-restorable source";
    default: return "ring, retroactive";
    }
}

// A voice group whose two voices differ in volume, pan and speed. A fade on
// the group must start each voice from its own value, on the direct mix path
// and on both ring paths: a restorable source takes the retroactive re-mix,
// a non-restorable one its going-forward fallback. Every voice used to fade
// from the first voice's value, read through the group handle, and was set
// to the target at once when the target was that value.
void testGroupFadesStartFromEachVoice()
{
    constexpr double kFade = 4.0;
    const FadePath paths[] = {FadePath::Direct, FadePath::RingFallback,
                              FadePath::RingRetroactive};
    const char* const ops[] = {"fadeVolume(0.6)", "fadeVolume(0.2), voice 1's volume",
                               "fadePan(0)", "fadeRelativePlaySpeed(1.5)",
                               "scheduleFadeAt(playhead, 0.6)"};
    for (FadePath path : paths) {
        for (int op = 0; op < 5; ++op) {
            SoLoud::Soloud engine;
            if (path != FadePath::Direct)
                engine.setRenderAheadConfig(kDevicePeriod, kRenderAhead);
            const SoLoud::result result =
                engine.init(SoLoud::Soloud::CLIP_ROUNDOFF,
                            SoLoud::Soloud::NULLDRIVER, kSampleRate, kQuantum, 2);
            EXPECT(result == SoLoud::SO_NO_ERROR, "init failed: %d", result);
            PulseSource pulse(1 << 22, 0.5f);
            NonRestorableDcSource dc;
            SoLoud::AudioSource& source =
                path == FadePath::RingFallback ? static_cast<SoLoud::AudioSource&>(dc)
                                               : static_cast<SoLoud::AudioSource&>(pulse);
            const SoLoud::handle h1 = engine.play(source, 0.2f, -1.0f);
            const SoLoud::handle h2 = engine.play(source, 1.0f, 1.0f);
            engine.setRelativePlaySpeed(h2, 2.0f);
            const SoLoud::handle group = engine.createVoiceGroup();
            engine.addVoiceToGroup(group, h1);
            engine.addVoiceToGroup(group, h2);
            std::vector<float> buf(kQuantum * 2);
            auto advance = [&] {
                if (path == FadePath::Direct) {
                    engine.mix(buf.data(), kQuantum);
                } else {
                    engine.renderRingTopUp_internal();
                    engine.mRenderRing.read(buf.data(), kQuantum);
                }
            };
            for (int i = 0; i < 6; ++i)
                advance();

            switch (op) {
            case 0: engine.fadeVolume(group, 0.6f, kFade); break;
            case 1: engine.fadeVolume(group, 0.2f, kFade); break;
            case 2: engine.fadePan(group, 0.0f, kFade); break;
            case 3: engine.fadeRelativePlaySpeed(group, 1.5f, kFade); break;
            default:
                engine.scheduleFadeAt(group, engine.getPlayheadTime(), 0.6f, kFade, false);
                break;
            }

            // Voice 1 has its own fade, except where it already is at the
            // target; voice 2 always does.
            for (int v = (op == 1 ? 1 : 0); v < 2; ++v) {
                const SoLoud::handle h = v == 0 ? h1 : h2;
                const int slot = engine.getVoiceFromHandle_internal(h);
                EXPECT(slot >= 0, "%s, %s: voice %d is gone", fadePathName(path), ops[op], v + 1);
                if (slot < 0)
                    continue;
                const SoLoud::AudioSourceInstance* voice = engine.mVoice[slot];
                const SoLoud::Fader& fader = op == 2   ? voice->mPanFader
                                             : op == 3 ? voice->mRelativePlaySpeedFader
                                                       : voice->mVolumeFader;
                const float own = op == 2 ? (v == 0 ? -1.0f : 1.0f)
                                  : op == 3 ? (v == 0 ? 1.0f : 2.0f)
                                            : (v == 0 ? 0.2f : 1.0f);
                EXPECT(fader.mActive > 0 && std::fabs(fader.mFrom - own) < 1e-4f &&
                           std::fabs(fader.mTime - kFade) < 1e-6,
                       "%s, %s: voice %d fades from %f over %f s (active %d), "
                       "want from its own %f over %f s",
                       fadePathName(path), ops[op], v + 1, fader.mFrom, fader.mTime,
                       fader.mActive, own, kFade);
            }
            // A few quanta into the fade, voice 2 is still near its own value.
            for (int i = 0; i < 4; ++i)
                advance();
            const float now = op == 2 ? engine.getPan(h2)
                              : op == 3 ? engine.getRelativePlaySpeed(h2)
                                        : engine.getVolume(h2);
            const float own2 = op == 2 ? 1.0f : op == 3 ? 2.0f : 1.0f;
            EXPECT(std::fabs(now - own2) < 0.1f,
                   "%s, %s: voice 2 is at %f a few quanta into a %f s fade from %f",
                   fadePathName(path), ops[op], now, kFade, own2);
            engine.deinit();
        }
    }
}

// A fade the retroactive re-mix places at the playhead starts from the
// voice's value there. The re-mix restores the checkpoint at or before the
// playhead, and the fade used to start from the value restored with it,
// leaving out what changed the voice since: a setVolume() earlier in the
// same quantum, or the part of a running fade between the checkpoint and
// the playhead.
void testRetroactiveFadeStartsFromTheLiveValue()
{
    // setVolume(0), then a fade in before the next checkpoint: the fade
    // started from the volume before the setVolume(), and the voice was
    // back at full volume at once.
    {
        Rig rig;
        PulseSource a(1 << 20, 1.0f);
        const SoLoud::handle h = rig.engine.play(a);
        rig.topUp();
        rig.discard(2100);  // playhead mid-quantum (checkpoints at 2048 and 3072)
        rig.engine.setVolume(h, 0.0f);
        rig.discard(200);
        rig.engine.fadeVolume(h, 1.0f, 1.0);

        const int slot = rig.engine.getVoiceFromHandle_internal(h);
        EXPECT(slot >= 0, "the voice is gone");
        if (slot >= 0) {
            const SoLoud::Fader& fader = rig.engine.mVoice[slot]->mVolumeFader;
            EXPECT(fader.mActive > 0 && std::fabs(fader.mFrom) < 1e-4f,
                   "the fade in after setVolume(0) starts from %f (active %d), want 0",
                   fader.mFrom, fader.mActive);
        }
        // Past the quantum holding the playhead (window frame 3072 - 2300 =
        // 772) the voice is a few hundredths into its fade in.
        const std::vector<float> out = rig.readAll();
        float peak = 0;
        for (size_t i = 800; i < 1000 && i * 2 < out.size(); ++i)
            peak = std::max(peak, std::fabs(out[i * 2]));
        EXPECT(out.size() >= 2000 && peak < 0.05f,
               "%f just after a 1 s fade in from silence started", peak);
    }
    // A fade on top of one running since before the checkpoint: the voice
    // jumped back to where that fade was at the checkpoint.
    {
        Rig rig;
        PulseSource a(1 << 20, 1.0f);
        const SoLoud::handle h = rig.engine.play(a);
        const double fade = 8192.0 / kSampleRate;
        rig.engine.fadeVolume(h, 0.0f, fade);  // nothing mixed yet: from the write head
        rig.topUp();
        rig.discard(2500);
        rig.engine.fadeVolume(h, 1.0f, 1.0);   // retroactive, at the playhead

        const int slot = rig.engine.getVoiceFromHandle_internal(h);
        EXPECT(slot >= 0, "the voice is gone");
        if (slot >= 0) {
            const SoLoud::Fader& fader = rig.engine.mVoice[slot]->mVolumeFader;
            const double atPlayhead = 1.0 - (2500.0 / kSampleRate) / fade;
            EXPECT(fader.mActive > 0 && std::fabs(fader.mFrom - atPlayhead) < 1e-3,
                   "the new fade starts from %f (active %d), the voice is at %f "
                   "at the playhead", fader.mFrom, fader.mActive, atPlayhead);
        }
    }
}

// A fade to the value a voice has at the write head, but not yet at the
// playhead, still fades from the playhead. A 30 ms fade to 0.25 has finished
// at the write head while the playhead is 9 ms into it. fadeVolume(h, 0.25,
// 1 s) compared 0.25 with the write head's value and set the voice to it at
// the playhead, so the output dropped to half within one quantum, while
// scheduleFadeAt(h, playhead, 0.25, 1 s) faded. The two must give the same
// output, and fadePan and fadeRelativePlaySpeed must fade too.
void testFadeToTheWriteHeadValueFades()
{
    const double shortFade = 0.03;  // 1323 frames, from the playhead at 2100
    std::vector<float> outs[2];
    for (int scheduled = 0; scheduled < 2; ++scheduled) {
        Rig rig;
        PulseSource a(1 << 20, 0.5f);
        const SoLoud::handle h = rig.engine.play(a);
        rig.topUp();
        rig.discard(2100);
        rig.engine.fadeVolume(h, 0.25f, shortFade);
        rig.discard(400);
        if (scheduled)
            rig.engine.scheduleFadeAt(h, rig.engine.getPlayheadTime(), 0.25f, 1.0, false);
        else
            rig.engine.fadeVolume(h, 0.25f, 1.0);
        outs[scheduled] = rig.readAll();
    }
    float worst = outs[0].size() == outs[1].size() ? 0.0f : 1.0f;
    for (size_t i = 0; i < outs[0].size() && i < outs[1].size(); ++i)
        worst = std::max(worst, std::fabs(outs[0][i] - outs[1][i]));
    EXPECT(worst < 1e-6f,
           "fadeVolume(h, 0.25, 1 s) differs from scheduleFadeAt(h, playhead, "
           "0.25, 1 s) by up to %f", worst);
    EXPECT(outs[0].size() > 1000 && outs[0][800] > 0.9f * outs[0][0],
           "fadeVolume(h, 0.25, 1 s) drops the voice from %f to %f in 400 frames",
           outs[0].size() > 0 ? outs[0][0] : 0.0f,
           outs[0].size() > 800 ? outs[0][800] : 0.0f);

    for (int speed = 0; speed < 2; ++speed) {
        Rig rig;
        PulseSource a(1 << 20, 0.5f);
        const SoLoud::handle h = rig.engine.play(a);
        rig.topUp();
        // A speed change starts at the end of the quantum the device is
        // playing: the short speed fade, from the playhead at 1500, at 2048,
        // and the long one, from 2500, at 3072.
        rig.discard(speed ? 1500 : 2100);
        if (speed)
            rig.engine.fadeRelativePlaySpeed(h, 1.5f, shortFade);
        else
            rig.engine.fadePan(h, 0.5f, shortFade);
        rig.discard(speed ? 1000 : 400);
        if (speed)
            rig.engine.fadeRelativePlaySpeed(h, 1.5f, 1.0);
        else
            rig.engine.fadePan(h, 0.5f, 1.0);
        const int slot = rig.engine.getVoiceFromHandle_internal(h);
        EXPECT(slot >= 0, "the voice is gone");
        if (slot < 0)
            continue;
        const SoLoud::AudioSourceInstance* voice = rig.engine.mVoice[slot];
        const SoLoud::Fader& fader =
            speed ? voice->mRelativePlaySpeedFader : voice->mPanFader;
        // Where the short fade is where the long one starts: 400 frames in
        // for the pan, 1024 for the speed.
        const float live = speed ? 1.0f + 0.5f * 1024.0f / 1323.0f
                                 : 0.5f * 400.0f / 1323.0f;
        EXPECT(fader.mActive > 0 && std::fabs(fader.mTime - 1.0) < 1e-6 &&
                   std::fabs(fader.mFrom - live) < 0.01f,
               "%s to the write-head value: fades from %f over %f s (active %d), "
               "want from %f over 1 s",
               speed ? "fadeRelativePlaySpeed" : "fadePan", fader.mFrom,
               fader.mTime, fader.mActive, live);
    }
}

// ---- Speed changes --------------------------------------------------------

// Counts its frames: source frame i is (i + 1) / 4096, so the output shows
// which source frame plays where. Restorable, like PulseSource.
class CountInstance final : public SoLoud::AudioSourceInstance {
public:
    unsigned int getAudio(float* buffer, unsigned int samplesToRead,
                          unsigned int bufferSize) override {
        for (unsigned int ch = 0; ch < mChannels; ++ch)
            for (unsigned int i = 0; i < samplesToRead; ++i)
                buffer[ch * bufferSize + i] = (float)(offset_ + i + 1) / 4096.0f;
        offset_ += samplesToRead;
        return samplesToRead;
    }
    bool hasEnded() override { return false; }
    SoLoud::result rewind() override {
        offset_ = 0;
        mStreamPosition = 0;
        return SoLoud::SO_NO_ERROR;
    }
    SoLoud::SourceStateSnapshot* captureSourceState() override {
        auto* s = new PulseSnapshot();
        s->offset = offset_;
        return s;
    }
    void restoreSourceState(SoLoud::SourceStateSnapshot* state) override {
        offset_ = static_cast<PulseSnapshot*>(state)->offset;
    }

private:
    unsigned int offset_ = 0;
};

class CountSource final : public SoLoud::AudioSource {
public:
    CountSource() {
        mBaseSamplerate = static_cast<float>(kSampleRate);
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance* createInstance() override {
        return new CountInstance();
    }
};

// A speed change at the playhead neither skips nor repeats the source. The
// mixer sets a voice's speed once per quantum, for all of it, so the change
// cannot start inside the quantum the device is playing. With the playhead
// at 2900, 852 frames into the quantum from 2048, setRelativePlaySpeed(h, 2)
// re-mixed that quantum from 2048 at speed 2, and the device skipped about
// 850 source frames. The rest of that quantum must play as it would have,
// and the new speed from its end, at 3072, on. The same holds while a speed
// fade runs: the quantum keeps the speed the fade has at its end.
void testSpeedChangeAtThePlayheadDoesNotSkip()
{
    constexpr unsigned int kPlayhead = 2900;
    constexpr unsigned int kRest = 3072 - kPlayhead;  // to the quantum's end
    float step = 0.0f;  // output per source frame at speed 1
    for (int fading = 0; fading < 2; ++fading) {
        const float to = fading ? 1.0f : 2.0f;
        std::vector<float> outs[2];
        for (int change = 0; change < 2; ++change) {
            Rig rig;
            CountSource count;
            const SoLoud::handle h = rig.engine.play(count);
            if (fading)
                rig.engine.fadeRelativePlaySpeed(h, 2.0f, 0.5);
            rig.topUp();
            rig.discard(kPlayhead);
            if (change)
                rig.engine.setRelativePlaySpeed(h, to);
            outs[change] = rig.readAll();
        }
        const std::vector<float>& before = outs[0];
        const std::vector<float>& after = outs[1];
        if (!fading && before.size() > 2 * kRest)
            step = before[2 * kRest] - before[2 * kRest - 2];
        float worst = before.size() == after.size() ? 0.0f : 1.0f;
        for (size_t i = 0; i < 2 * kRest && i < before.size() && i < after.size(); ++i)
            worst = std::max(worst, std::fabs(after[i] - before[i]));
        EXPECT(worst < 1e-5f,
               "%s: the change moves the rest of the quantum at the playhead "
               "by up to %f source frames",
               fading ? "fading" : "steady", step > 0.0f ? worst / step : -1.0f);
        for (unsigned int k : {kRest + 8, kRest + 600}) {
            const float speed = step > 0.0f && after.size() > 2 * k + 2
                ? (after[2 * k + 2] - after[2 * k]) / step : -1.0f;
            EXPECT(std::fabs(speed - to) < 1e-3f,
                   "%s: speed %f at %u frames past the playhead, want %f",
                   fading ? "fading" : "steady", speed, k, to);
        }
    }
}

// A voice played at the playhead and given a new speed right away, the
// random-pitch sound-effect pattern, plays at that speed from its first
// frame: the device has heard none of it, so nothing can skip, and the
// change must not wait for the end of the quantum.
void testSpeedChangeOfANewVoiceStartsAtOnce()
{
    std::vector<float> outs[2];
    for (int change = 0; change < 2; ++change) {
        Rig rig;
        rig.topUp();
        rig.discard(2900);  // 852 frames into the quantum from 2048
        CountSource count;
        const SoLoud::handle h = rig.engine.play(count);
        if (change)
            rig.engine.setRelativePlaySpeed(h, 2.0f);
        outs[change] = rig.readAll();
    }
    for (unsigned int k : {40u, 100u, 160u}) {
        const float base = outs[0].size() > 2 * k + 2
            ? outs[0][2 * k + 2] - outs[0][2 * k] : 0.0f;
        const float speed = base > 0.0f && outs[1].size() > 2 * k + 2
            ? (outs[1][2 * k + 2] - outs[1][2 * k]) / base : -1.0f;
        EXPECT(std::fabs(speed - 2.0f) < 1e-3f,
               "new voice: speed %f at its frame %u, want 2", speed, k);
    }
}

// A voice started while the playhead is inside a quantum starts this many
// frames after it: after the crossfade the rewrite begins with.
constexpr long kFadeFrames = RETRO_REWRITE_CROSSFADE_FRAMES;

// ---- Voices that ended inside the window ------------------------------------

// A voice that ended in frames the device has not played yet plays its end
// again when an event mixes those frames again. That takes its instance, so
// the engine keeps the instance of an ended voice for a while when its source
// allows it (AudioSourceInstance::canBeRetired()), and puts it back for the
// re-mix. Before, such an event waited for the next mix buffer: sounds
// shorter than the window, started one after the other, fell on the grid of
// the mix buffer.

std::atomic<int> gEnded{0};
void countEnded(unsigned int*, double) { gEnded.fetch_add(1); }

// Mixes and plays `quanta` buffers.
void run(Rig& rig, int quanta)
{
    for (int i = 0; i < quanta; ++i) {
        rig.readAll();
        rig.topUp();
    }
    rig.readAll();
}

double gEndedPosition = -1;
void keepEndedPosition(unsigned int*, double position) { gEndedPosition = position; }

// The position a voice ended at is the one the device plays when the window is
// mixed again, not the one the mixer had reached ahead of it.
void testThePositionOfAVoiceEndedInTheWindow()
{
    Rig rig;
    rig.engine.setVoiceEndedCallback(keepEndedPosition);
    PulseSource longPulse(kSampleRate, 0.5f, true, true);
    const double frame = 1.0 / kSampleRate;

    // Stopped at the playhead.
    SoLoud::handle h = rig.engine.play(longPulse);
    rig.topUp();
    rig.discard(1000);
    gEndedPosition = -1;
    rig.engine.stop(h);
    EXPECT(std::fabs(gEndedPosition - 1000 * frame) < 2 * frame,
           "stopped at %f, the playhead was at %f", gEndedPosition, 1000 * frame);

    // Started at the playhead, and over before the write head. The source
    // gives whole blocks: it ends at the end of its first one.
    PulseSource shortPulse(64, 0.5f, true, true);
    rig.engine.play(longPulse);
    rig.topUp();
    rig.discard(300);
    gEndedPosition = -1;
    rig.engine.play(shortPulse);
    const double length = SAMPLE_GRANULARITY * frame;
    EXPECT(std::fabs(gEndedPosition - length) < 1e-9,
           "ended at %f, the sound is %f long", gEndedPosition, length);
    rig.engine.setVoiceEndedCallback(nullptr);
}

// A play() right after a voice ended in the window starts at the playhead,
// the end of that voice sounds as it did, and it is reported once.
void testAStartAfterAVoiceEndedInTheWindow()
{
    // The same window twice: untouched, then with the new voice.
    std::vector<float> want;
    for (int pass = 0; pass < 2; ++pass) {
        Rig rig;
        gEnded = 0;
        rig.engine.setVoiceEndedCallback(countEnded);
        PulseSource a(1500, 0.5f, true, true);  // ends inside the 2nd quantum
        PulseSource b(64, 1.0f, true, true);

        const SoLoud::handle ha = rig.engine.play(a);
        rig.topUp();  // A ends during this fill.
        EXPECT(gEnded.load() == 1, "A ended %d times", gEnded.load());
        EXPECT(!rig.engine.isValidVoiceHandle(ha), "A's handle is still valid");
        EXPECT(rig.engine.mRetiredVoiceCount == 1, "%u voices kept, expected 1",
               rig.engine.mRetiredVoiceCount);
        EXPECT(rig.engine.getActiveVoiceCount() == 0, "A is still active");

        rig.discard(1024);  // The playhead: A ends about 476 frames ahead.
        if (pass == 1) {
            const SoLoud::handle hb = rig.engine.play(b);
            EXPECT(hb != 0, "play failed");
            EXPECT(!rig.engine.isValidVoiceHandle(ha),
                   "the re-mix made A's handle valid again");
        }
        const std::vector<float> buf = rig.readAll();
        if (pass == 0) {
            want = buf;
            EXPECT(std::fabs(want[2 * 400]) > 0.1f && allSilent(want, 500, 0.02f),
                   "the reference does not hold A's end");
            continue;
        }

        long long onset = -1;
        double added = 0;
        bool sameAfter = buf.size() == want.size();
        for (unsigned int i = 0; i * 2 < buf.size() && sameAfter; ++i) {
            const float diff = buf[i * 2] - want[i * 2];
            if (onset < 0 && std::fabs(diff) > 0.02f)
                onset = i;
            if (i < 72)
                added += std::fabs(diff);
            else
                sameAfter = buf[i * 2] == want[i * 2] &&
                            buf[i * 2 + 1] == want[i * 2 + 1];
        }
        EXPECT(onset >= 0 && onset <= 4,
               "B starts at frame %lld, expected ~0 (-1: not in the window)",
               onset);
        EXPECT(std::fabs(added - 64 * 0.70710678) < 0.01,
               "heard %f of B", added);
        EXPECT(sameAfter, "the end of A changed in the re-mix");

        // More starts across A's end, then far past everything.
        PulseSource c(64, 0.0f, true, true);
        rig.engine.play(c, 0.0f);
        rig.engine.play(c, 0.0f);
        run(rig, 16);
        EXPECT(gEnded.load() == 4, "%d ended events, expected 4 (A, B, C, C)",
               gEnded.load());
        EXPECT(rig.engine.mRetiredVoiceCount == 0,
               "%u voices still kept long after they ended",
               rig.engine.mRetiredVoiceCount);
        rig.engine.setVoiceEndedCallback(nullptr);
    }
}

// Plays a sound of `soundFrames` frames every 100 ms through a device that
// reads 256 frames at a time, with a mix buffer of `quantum` frames and as
// many rendered ahead, and checks that each one starts where it was played.
// `configure`, when given, is called on each voice right after its play.
void playSoundsEvery100ms(
    unsigned int quantum, unsigned int soundFrames,
    const std::function<void(SoLoud::Soloud&, SoLoud::handle)>& configure =
        nullptr)
{
    const unsigned int period = 256;
    const unsigned long long first = 3000;
    const unsigned long long spacing = 4410;
    const int shots = 14;

    Rig rig(quantum, quantum, period);
    std::vector<short> pcm(soundFrames, 8000);
    SoLoud::Wav wav;
    const SoLoud::result load = wav.loadRawWave16(
        pcm.data(), (unsigned int)pcm.size(), (float)kSampleRate, 1);
    EXPECT(load == SoLoud::SO_NO_ERROR, "loadRawWave16 failed: %d", load);

    // What the device plays, left channel.
    std::vector<float> out;
    std::vector<float> tmp(period * 2);
    auto device = [&](unsigned long long until) {
        while (out.size() < until) {
            const unsigned int frames =
                (unsigned int)std::min<unsigned long long>(period, until - out.size());
            rig.topUp();
            const unsigned int got = rig.engine.mRenderRing.read(tmp.data(), frames);
            EXPECT(got == frames, "the ring ran dry");
            for (unsigned int i = 0; i < frames; ++i)
                out.push_back(tmp[i * 2]);
        }
    };
    for (int k = 0; k < shots; ++k) {
        device(first + k * spacing);
        const SoLoud::handle h = rig.engine.play(wav);
        EXPECT(h != 0, "play failed");
        if (configure)
            configure(rig.engine, h);
    }
    device(first + shots * spacing + soundFrames + 4 * quantum);

    // A sound starts where the level steps up: the sounds are constant, and
    // the ones that overlap add up.
    std::vector<long long> onsets;
    for (size_t i = 2; i < out.size(); ++i) {
        if (out[i] - out[i - 2] > 0.1f &&
            (onsets.empty() || (long long)i - onsets.back() > 64))
            onsets.push_back((long long)i);
    }
    EXPECT((int)onsets.size() == shots,
           "buffer %u, sound of %u frames: %zu sounds heard, expected %d",
           quantum, soundFrames, onsets.size(), shots);
    for (size_t k = 0; k < onsets.size() && (int)k < shots; ++k) {
        // At the playhead, or after the crossfade the rewrite begins with.
        const long long late = onsets[k] - (long long)(first + k * spacing);
        EXPECT(late >= 0 && late <= kFadeFrames + 4,
               "buffer %u, sound of %u frames: sound %zu starts %lld frames "
               "after it was played", quantum, soundFrames, k, late);
    }
    EXPECT(std::fabs(out.back()) < 0.02f,
           "buffer %u, sound of %u frames: a sound never ended", quantum,
           soundFrames);
}

// Sounds played one every 100 ms start 100 ms apart, whatever the mix buffer
// and whether they end inside the window they start in (5 ms) or several
// starts later (about half a second: 20000 frames, so that no sound ends
// where another starts, which would hide the step). They used to start on
// the buffer grid, 93 or 186 ms apart with 4096 frames, once a voice had
// ended inside the window.
void testSoundsPlayedInARowKeepTheirSpacing()
{
    for (const unsigned int quantum : {1024u, 2048u, 4096u}) {
        playSoundsEvery100ms(quantum, 220);
        playSoundsEvery100ms(quantum, 20000);
    }
}

// Apps protect a voice, or say what happens to it while inaudible, right
// after they play it. With the ring that play has just re-mixed the window,
// and both calls used to stop every checkpoint holding the voice from being
// rolled back to: the next sound started at the end of the ring, 50 to 170
// ms late with a 2048 or 4096-frame buffer, every other shot.
void testSettingUpAVoiceAfterItsPlayKeepsTheSpacing()
{
    const auto inaudible = [](SoLoud::Soloud& engine, SoLoud::handle h) {
        engine.setInaudibleBehavior(h, false, true);
    };
    const auto protect = [](SoLoud::Soloud& engine, SoLoud::handle h) {
        engine.setProtectVoice(h, true);
    };
    for (const unsigned int quantum : {1024u, 2048u, 4096u}) {
        playSoundsEvery100ms(quantum, 20000, inaudible);
        playSoundsEvery100ms(quantum, 20000, protect);
    }
}

// The clocked plays are placed from the anchor that the first one sets between
// the caller's clock and the engine's. An operation on any voice right after
// one re-mixes the window, which takes the mix back and not the caller's
// clock: the anchor used to go back with it, so every clocked play set its
// own again and started on the buffer grid.
void testClockedPlaysKeepTheirSpacingAfterARollback()
{
    const unsigned int period = 256;
    const unsigned long long first = 3000;
    const long long spacing = 4410;
    const int shots = 10;
    for (const unsigned int quantum : {1024u, 2048u, 4096u}) {
        Rig rig(quantum, quantum, period);
        std::vector<short> pcm(220, 8000);
        SoLoud::Wav wav;
        wav.loadRawWave16(pcm.data(), (unsigned int)pcm.size(), (float)kSampleRate, 1);
        std::vector<short> silence(2 * kSampleRate, 0);
        SoLoud::Wav background;
        background.loadRawWave16(silence.data(), (unsigned int)silence.size(),
                                 (float)kSampleRate, 1);
        const SoLoud::handle playing = rig.engine.play(background);

        std::vector<float> out;
        std::vector<float> tmp(period * 2);
        auto device = [&](unsigned long long until) {
            while (out.size() < until) {
                const unsigned int frames =
                    (unsigned int)std::min<unsigned long long>(period, until - out.size());
                rig.topUp();
                rig.engine.mRenderRing.read(tmp.data(), frames);
                for (unsigned int i = 0; i < frames; ++i)
                    out.push_back(tmp[i * 2]);
            }
        };
        for (int k = 0; k < shots; ++k) {
            device(first + k * spacing);
            EXPECT(rig.engine.playClocked(k * 0.1, wav) != 0, "playClocked failed");
            rig.engine.setVolume(playing, k % 2 ? 1.0f : 0.5f);
        }
        device(first + shots * spacing + 4 * quantum);

        std::vector<long long> onsets;
        for (size_t i = 0; i < out.size(); ++i) {
            if (std::fabs(out[i]) > 0.1f &&
                (onsets.empty() || (long long)i - onsets.back() > 400))
                onsets.push_back((long long)i);
        }
        EXPECT((int)onsets.size() == shots, "buffer %u: %zu sounds heard, expected %d",
               quantum, onsets.size(), shots);
        for (size_t k = 1; k < onsets.size(); ++k)
            EXPECT(std::llabs(onsets[k] - onsets[k - 1] - spacing) <= 1,
                   "buffer %u: sound %zu starts %lld frames after the one before, "
                   "expected %lld", quantum, k, onsets[k] - onsets[k - 1], spacing);
    }
}

// Those flags survive a rollback: the checkpoints and the journaled birth
// take them, instead of restoring the voice without them.
void testVoiceFlagsSurviveARollback()
{
    Rig rig;
    PulseSource a(1 << 20, 0.5f, false, true);
    PulseSource b(64, 0.5f, true, true);

    rig.topUp();
    rig.discard(1024);
    const SoLoud::handle h = rig.engine.play(a);
    rig.engine.setProtectVoice(h, true);
    rig.engine.setInaudibleBehavior(h, true, false);
    rig.discard(300);
    rig.engine.play(b);  // rolls back to before A's start
    rig.topUp();
    rig.discard(1500);
    rig.engine.play(b);  // and to a checkpoint holding A

    const int slot = (int)(h & 0xfff) - 1;
    const SoLoud::AudioSourceInstance* voice = rig.engine.mVoice[slot];
    EXPECT(voice != nullptr && rig.engine.isValidVoiceHandle(h), "A is gone");
    if (voice != nullptr) {
        EXPECT(voice->mFlags & SoLoud::AudioSourceInstance::PROTECTED,
               "A lost its protection in a rollback");
        EXPECT(voice->mFlags & SoLoud::AudioSourceInstance::INAUDIBLE_TICK,
               "A lost its inaudible behaviour in a rollback");
        EXPECT(!(voice->mFlags & SoLoud::AudioSourceInstance::INAUDIBLE_KILL),
               "A got back the inaudible behaviour it had before");
    }
}

// A voice moved to another bus (Bus::annexSound()) stays there: a rollback
// to a checkpoint from before the move does not put it back in the bus it
// left.
void testAVoiceMovedToABusStaysThere()
{
    Rig rig;
    PulseSource a(1 << 20, 0.5f, false, true);
    PulseSource b(64, 0.5f, true, true);
    SoLoud::Bus from, to;
    rig.engine.play(from);
    const SoLoud::handle toHandle = rig.engine.play(to);
    const SoLoud::handle h = from.play(a);

    rig.topUp();
    rig.discard(1024);
    rig.topUp();
    to.annexSound(h);
    rig.discard(300);
    rig.engine.play(b);  // at the playhead, before the move

    const int slot = (int)(h & 0xfff) - 1;
    const SoLoud::AudioSourceInstance* voice = rig.engine.mVoice[slot];
    EXPECT(voice != nullptr && rig.engine.isValidVoiceHandle(h), "A is gone");
    if (voice != nullptr)
        EXPECT(voice->mBusHandle == toHandle,
               "A is back in the bus it left after a rollback (bus %u, %u expected)",
               voice->mBusHandle, toHandle);
}

// A stop() cuts the voice at the playhead, inside a quantum. A play() right
// after starts at the playhead, and the re-mix cuts the stopped voice at the
// same frame again instead of playing it to the end of the quantum.
void testAStartAfterAStop()
{
    Rig rig;
    gEnded = 0;
    rig.engine.setVoiceEndedCallback(countEnded);
    PulseSource a(1 << 20, 0.5f, false, true);
    PulseSource b(64, 1.0f, true, true);

    const SoLoud::handle ha = rig.engine.play(a);
    rig.topUp();
    rig.discard(1500);
    rig.engine.stop(ha);
    EXPECT(gEnded.load() == 1, "A ended %d times", gEnded.load());
    EXPECT(rig.engine.mRetiredVoiceCount == 1, "%u voices kept, expected 1",
           rig.engine.mRetiredVoiceCount);

    rig.discard(100);
    EXPECT(rig.engine.play(b) != 0, "play failed");
    const std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= kFadeFrames && onset <= kFadeFrames + 4,
           "B starts at frame %lld, expected ~%ld (earlier: A came back; "
           "-1: B is not in the window)", onset, kFadeFrames);
    if (onset >= 0)
        EXPECT(allSilent(buf, (unsigned int)onset + 64 + 8, 0.02f),
               "the stopped voice sounds after B");

    run(rig, 16);
    EXPECT(gEnded.load() == 2, "%d ended events, expected 2", gEnded.load());
    rig.engine.setVoiceEndedCallback(nullptr);
}

// stopAll() stops a voice where the mixer is, so the frames already mixed
// keep it. A play() right after starts at the playhead and leaves those
// frames as they were; the voice does not sound past them.
void testAStartAfterAStopAtTheWriteHead()
{
    std::vector<float> want;
    for (int pass = 0; pass < 2; ++pass) {
        Rig rig;
        PulseSource a(1 << 20, 0.5f, false, true);
        PulseSource b(64, 1.0f, true, true);

        rig.engine.play(a);
        rig.topUp();
        rig.discard(1024);
        rig.engine.stopAll();
        if (pass == 1)
            EXPECT(rig.engine.play(b) != 0, "play failed");
        const std::vector<float> buf = rig.readAll();
        if (pass == 0) {
            want = buf;
            EXPECT(std::fabs(want[want.size() - 2]) > 0.1f,
                   "the reference does not hold A up to the write head");
            continue;
        }
        long long onset = -1;
        bool sameAfter = buf.size() == want.size();
        for (unsigned int i = 0; i * 2 < buf.size() && sameAfter; ++i) {
            if (onset < 0 && std::fabs(buf[i * 2] - want[i * 2]) > 0.02f)
                onset = i;
            if (i >= 72)
                sameAfter = buf[i * 2] == want[i * 2];
        }
        EXPECT(onset >= 0 && onset <= 4,
               "B starts at frame %lld, expected ~0 (-1: not in the window)",
               onset);
        EXPECT(sameAfter, "the frames A was in changed in the re-mix");

        rig.topUp();
        const std::vector<float> next = rig.readAll();
        EXPECT(allSilent(next, 0, 0.02f), "the stopped voice sounds again");
    }
}

// A source destroyed while one of its ended voices is kept takes that
// instance with it. An event that would have needed it waits for the next
// mix buffer, as before.
void testASourceDestroyedWithAKeptVoice()
{
    Rig rig;
    PulseSource b(64, 1.0f, true, true);
    {
        std::vector<short> pcm(1500, 16000);
        SoLoud::Wav wav;
        wav.loadRawWave16(pcm.data(), (unsigned int)pcm.size(),
                          (float)kSampleRate, 1);
        rig.engine.play(wav);
        rig.topUp();
        EXPECT(rig.engine.mRetiredVoiceCount == 1, "%u voices kept, expected 1",
               rig.engine.mRetiredVoiceCount);
    }
    EXPECT(rig.engine.mRetiredVoiceCount == 0,
           "%u voices kept after their source was destroyed",
           rig.engine.mRetiredVoiceCount);

    rig.discard(1024);
    EXPECT(rig.engine.play(b) != 0, "play failed");
    const std::vector<float> buf = rig.readAll();
    EXPECT(std::fabs(buf[2 * 400]) > 0.1f && allSilent(buf, 500, 0.02f),
           "the window changed");
    rig.topUp();
    const std::vector<float> next = rig.readAll();
    const long long onset = firstAudibleFrame(next, 0.02f);
    EXPECT(onset >= 0 && onset <= 4,
           "B starts at frame %lld of the next buffer, expected ~0", onset);
}

// The slot of a kept voice stays empty for it, until it is let go or every
// other slot is taken.
void testAKeptVoiceKeepsItsSlot()
{
    Rig rig;
    PulseSource a(1500, 0.5f, true, true);
    PulseSource b(64, 0.5f, true, true);
    PulseSource paused(64, 0.5f, true, true);

    const SoLoud::handle ha = rig.engine.play(a);
    rig.topUp();
    EXPECT(rig.engine.mRetiredVoiceCount == 1, "%u voices kept, expected 1",
           rig.engine.mRetiredVoiceCount);
    const SoLoud::handle hb = rig.engine.play(b);
    EXPECT((hb & 0xfff) != (ha & 0xfff), "B took the slot kept for A");

    run(rig, 16);
    EXPECT(rig.engine.mRetiredVoiceCount == 0, "%u voices still kept",
           rig.engine.mRetiredVoiceCount);
    const SoLoud::handle hc = rig.engine.play(a);
    EXPECT((hc & 0xfff) == (ha & 0xfff), "A's slot was not given back");
    rig.topUp();
    rig.topUp();
    EXPECT(!rig.engine.isValidVoiceHandle(hc) &&
           rig.engine.mRetiredVoiceCount >= 1, "the second A did not end");

    // Fill every other slot: the next voice gets the kept one.
    const unsigned int kept = rig.engine.mRetiredVoiceCount;
    int played = 0;
    for (int i = 0; i < VOICE_COUNT; ++i) {
        const SoLoud::handle h = rig.engine.play(paused, -1.0f, 0.0f, true);
        if (h == 0)
            break;
        ++played;
        if (rig.engine.mRetiredVoiceCount < kept)
            break;
    }
    EXPECT(played == VOICE_COUNT - (int)kept + 1,
           "a kept slot was taken after %d voices, expected %d", played,
           VOICE_COUNT - (int)kept + 1);
    EXPECT(rig.engine.mRetiredVoiceCount == kept - 1,
           "%u voices kept, expected %u", rig.engine.mRetiredVoiceCount,
           kept - 1);
}

// More voices end than are kept: the first to end are let go.
void testMoreVoicesEndThanAreKept()
{
    Rig rig;
    gEnded = 0;
    rig.engine.setVoiceEndedCallback(countEnded);
    PulseSource a(64, 0.01f, true, true);
    const int voices = RETRO_RETIRED_CAPACITY + 16;
    for (int i = 0; i < voices; ++i)
        rig.engine.play(a);
    run(rig, 2);
    EXPECT(gEnded.load() == voices, "%d ended events, expected %d",
           gEnded.load(), voices);
    EXPECT(rig.engine.mRetiredVoiceCount <= RETRO_RETIRED_CAPACITY,
           "%u voices kept", rig.engine.mRetiredVoiceCount);
    EXPECT(rig.engine.play(a) != 0, "play failed");
    run(rig, 16);
    EXPECT(rig.engine.mRetiredVoiceCount == 0, "%u voices still kept",
           rig.engine.mRetiredVoiceCount);
    rig.engine.setVoiceEndedCallback(nullptr);
}

// ---- Device reads during an event -------------------------------------------

#if defined(SOLOUD_RETRO_TEST_HOOKS)
int gPlayheadReads = 0;
int gDeviceReadsBefore = 0;
constexpr unsigned int kDeviceFrames = 16;

// The device, reading the ring right before the gDeviceReadsBefore-th
// playhead read.
void deviceReadsBeforePlayhead(SoLoud::Soloud* engine)
{
    if (++gPlayheadReads != gDeviceReadsBefore)
        return;
    std::vector<float> tmp(kDeviceFrames * 2);
    engine->mRenderRing.read(tmp.data(), kDeviceFrames);
}

// A retroactive play() starts the voice where it should even when the device,
// which takes no lock, reads the ring while play() holds the audio mutex:
// right after the crossfade the rewrite begins with at the playhead (the
// playhead is inside a quantum here). The
// playhead is 8 frames short of the checkpoint at 2048 and the device reads
// 16 frames, before each of the playhead reads in turn. When it read after
// the voice's start time was taken and before the rollback read the playhead
// again, the rollback restored the checkpoint at 2048, after that start time:
// the start delay came out as -8 frames and was cast to unsigned, which is
// undefined behaviour. Built with clang on arm64 it gave a delay of about
// 2^32 frames, so the voice never started; a build that saturates to 0
// starts it 8 frames before the playhead.
void testRetroactivePlayWhileTheDeviceReads()
{
    for (int before = 1; before <= 6; ++before) {
        Rig rig;
        rig.topUp();
        rig.discard(2040);
        CountSource count;
        gPlayheadReads = 0;
        gDeviceReadsBefore = before;
        rig.engine.mPlayheadTestHook = deviceReadsBeforePlayhead;
        rig.engine.play(count);
        rig.engine.mPlayheadTestHook = nullptr;

        // The voice's output frame at the playhead. With the linear
        // resampler its output frame j is source frame j - 1, so
        // out[k] = g * (k + j) / 4096 once the voice plays. It starts after
        // the rewrite's crossfade, so the playhead is that many frames
        // before its first one.
        const std::vector<float> out = rig.readAll();
        const float step = out.size() >= 84 ? out[82] - out[80] : 0.0f;
        const long frame = step > 1e-7f ? std::lround(out[80] / step) - 40 : -1;
        EXPECT(frame == -kFadeFrames,
               "device read before playhead read %d: the playhead is at output "
               "frame %ld of the new voice (-1: silent), want %ld",
               before, frame, -kFadeFrames);
    }
}

// The device, reading one period of the ring while a quantum has been
// re-mixed and is not copied into the ring yet.
constexpr unsigned int kPeriodFrames = 256;
// Re-mixes seen by the hook, and in how many of the first ones the device
// reads.
int gRemixCount = 0;
int gRemixReads = 0;
unsigned long long gRemixLastStartPos = ~0ull;
void resetRemixHook(int reads)
{
    gRemixCount = 0;
    gRemixReads = reads;
    gRemixLastStartPos = ~0ull;
}
void deviceReadsDuringRemix(SoLoud::Soloud* engine)
{
    // The hook runs for every quantum of a re-mix; the device reads in the
    // first one, the quantum the playhead is in. A new re-mix starts over
    // from an earlier ring position.
    const bool firstQuantum = engine->mRemixStartPos <= gRemixLastStartPos;
    gRemixLastStartPos = engine->mRemixStartPos;
    if (!firstQuantum || ++gRemixCount > gRemixReads)
        return;
    std::vector<float> tmp(kPeriodFrames * 2);
    engine->mRenderRing.read(tmp.data(), kPeriodFrames);
}

std::atomic<int> gEndedEvents{0};
void countEndedVoice(unsigned int*, double) { gEndedEvents.fetch_add(1); }

// The absolute sum of the left channel: how much of a pulse reached the ring.
double energy(const std::vector<float>& buf)
{
    double sum = 0;
    for (unsigned int i = 0; i * 2 < buf.size(); ++i)
        sum += std::fabs(buf[i * 2]);
    return sum;
}

// Plays a 64-frame pulse with the playhead at ring frame `playhead`, while
// the device reads a period during each of the first `deviceReads` re-mixes,
// and returns what is left in the ring after it.
std::vector<float> playPulseWhileTheDeviceReads(unsigned int playhead,
                                                int deviceReads,
                                                long long* onset)
{
    Rig rig;
    PulseSource a(64, 1.0f);

    rig.topUp();
    rig.discard(playhead);
    resetRemixHook(deviceReads);
    rig.engine.mRemixTestHook = deviceReadsDuringRemix;
    const SoLoud::handle h = rig.engine.play(a);
    rig.engine.mRemixTestHook = nullptr;
    EXPECT(h != 0, "play failed");

    std::vector<float> buf = rig.readAll();
    *onset = firstAudibleFrame(buf, 0.02f);
    return buf;
}

// A sound shorter than a device period is heard in full when the device reads
// a period while play() is re-mixing the window. The re-mix placed the sound
// at the playhead it read first; the device then took those frames before
// the re-mix was copied into the ring, and the whole sound was lost. The
// start is now placed again, at the first frame the device had not taken.
void testShortSoundSurvivesADeviceReadDuringTheRemix()
{
    // The reference: the whole sound, started on a quantum boundary with
    // nothing disturbing it.
    long long onset = -1;
    const double whole = energy(playPulseWhileTheDeviceReads(2048, 0, &onset));
    EXPECT(onset >= 0 && onset <= 4,
           "undisturbed onset at %lld, expected ~0", onset);
    EXPECT(gRemixCount == 1, "%d re-mixes, expected 1", gRemixCount);
    EXPECT(whole > 40, "the reference sound is too quiet: %f", whole);

    // The device reads during the first re-mix only: one more re-mix places
    // the sound after what the device took and the crossfade that follows.
    double heard = energy(playPulseWhileTheDeviceReads(2048, 1, &onset));
    EXPECT(onset >= kFadeFrames && onset <= kFadeFrames + 4,
           "onset at %lld after one device read, expected ~%ld (-1: the "
           "sound was lost)", onset, kFadeFrames);
    EXPECT(std::fabs(heard - whole) < 0.01,
           "heard %f of the sound after one device read, undisturbed %f",
           heard, whole);
    EXPECT(gRemixCount == 2, "%d re-mixes, expected 2", gRemixCount);

    // The device reads during the second re-mix too.
    heard = energy(playPulseWhileTheDeviceReads(2048, 2, &onset));
    EXPECT(onset >= kFadeFrames && onset <= kFadeFrames + 4,
           "onset at %lld after two device reads, expected ~%ld", onset,
           kFadeFrames);
    EXPECT(std::fabs(heard - whole) < 0.01,
           "heard %f of the sound after two device reads, undisturbed %f",
           heard, whole);
    EXPECT(gRemixCount == 3, "%d re-mixes, expected 3", gRemixCount);
}

// A device that reads while the windows are re-mixed, and what is heard of it:
// `frames` in one go while a quantum is mixed, for each bit set in `reads`,
// from the lowest on.
struct ListeningDevice {
    unsigned int reads = 0;
    unsigned int frames = kPeriodFrames;
    unsigned int taken = 0;  // frames, while quanta were mixed
    std::vector<float> heard;

    void read(SoLoud::Soloud& engine, unsigned int count) {
        std::vector<float> buf(count * 2);
        const unsigned int got = engine.mRenderRing.read(buf.data(), count);
        heard.insert(heard.end(), buf.begin(), buf.begin() + got * 2);
    }

    // Reads all there is, and then some more of what is mixed next.
    void readOn(Rig& rig) {
        for (int i = 0; i < 3; ++i) {
            read(rig.engine, rig.available());
            rig.topUp();
        }
        read(rig.engine, rig.available());
    }
} gDevice;

void deviceListensDuringRemix(SoLoud::Soloud* engine)
{
    const bool reads = (gDevice.reads & 1) != 0;
    gDevice.reads >>= 1;
    if (!reads)
        return;
    const size_t before = gDevice.heard.size();
    gDevice.read(*engine, gDevice.frames);
    gDevice.taken += (unsigned int)(gDevice.heard.size() - before) / 2;
}

// What a backend tells of it.
void clockOfTheDevice(SoLoud::Soloud*, SoLoud::DeviceClockState& state)
{
    state = SoLoud::DeviceClockState();
    state.mAtOnce = gDevice.frames;
}

// How often a sound is heard, and how many frames of it in all.
struct Heard {
    unsigned int times = 0;
    unsigned int frames = 0;
};

Heard heardOf(const std::vector<float>& buf, float threshold)
{
    Heard h;
    bool sounding = false;
    for (size_t i = 0; 2 * i < buf.size(); ++i) {
        const bool audible = std::fabs(buf[2 * i]) > threshold;
        h.frames += audible ? 1 : 0;
        h.times += audible && !sounding ? 1 : 0;
        sounding = audible;
    }
    return h;
}

// What the device reads while a start is being placed is heard too. Whenever
// it reads, the sound is heard once, from its first frame to its last: not a
// part of it and then all of it when it is placed again, not from its middle
// when it is placed past a checkpoint that has it playing already, and not with
// a hole where the device goes on into a quantum that is not mixed yet. It starts
// at the playhead, or as late as what the device takes meanwhile makes it.
void testAStartIsHeardOnceWheneverTheDeviceReads()
{
    struct Case {
        const char* name;
        unsigned int quantum, ahead, frames;  // `frames`: in one go
        std::vector<unsigned int> playheads;
        long scheduled;  // frames after the playhead, or -1: play()
        unsigned int pulse;
        bool finite;
    };
    const Case cases[] = {
        {"play", 1024, 4096, 256, {2048, 2304, 2772, 2972}, -1, 600, false},
        {"play, a short sound", 1024, 4096, 256, {2304, 2972}, -1, 64, true},
        {"playScheduled", 1024, 4096, 256, {2304, 2772}, 100, 600, true},
        {"play, a device that takes a quantum at once", 1024, 4096, 1024,
         {2304, 2972}, -1, 600, false},
        {"play, a device that takes two quanta at once", 512, 4096, 1024,
         {2048, 2448}, -1, 600, false},
    };
    // The device reads or not in each of the first quanta that are mixed.
    constexpr unsigned int kReads = 8;
    for (const Case& c : cases) {
        for (const unsigned int playhead : c.playheads) {
            unsigned int ways = 0, twice = 0, holes = 0, cut = 0, ends = 0,
                         late = 0, first = ~0u;
            // One engine for all the ways: on Windows an engine takes about
            // 20 ms to start and stop.
            Rig rig(c.quantum, c.ahead, kPeriodFrames);
            rig.engine.setVoiceEndedCallback(countEndedVoice);
            rig.engine.mBackendClockFunc = clockOfTheDevice;
            for (unsigned int reads = 0; reads < (1u << kReads); ++reads) {
                // Not faster than the engine mixes.
                if (c.frames > c.quantum && (reads & (reads >> 1)) != 0)
                    continue;
                ++ways;
                PulseSource a(c.pulse, 1.0f, c.finite);
                rig.startOver();
                rig.topUp();
                rig.discard(playhead);
                gEndedEvents = 0;
                gDevice = ListeningDevice();
                gDevice.reads = reads;
                gDevice.frames = c.frames;
                rig.engine.mRemixTestHook = deviceListensDuringRemix;
                const SoLoud::handle h = c.scheduled < 0
                    ? rig.engine.play(a)
                    : rig.engine.playScheduled(rig.engine.getPlayheadTime() +
                                                   (double)c.scheduled / kSampleRate,
                                               a);
                rig.engine.mRemixTestHook = nullptr;
                EXPECT(h != 0, "%s: play failed", c.name);
                gDevice.readOn(rig);

                const Heard heard = heardOf(gDevice.heard, 0.02f);
                const bool isTwice = heard.times > 1 && heard.frames > c.pulse + 4;
                const bool isHole = heard.times > 1 && !isTwice;
                const bool isCut = heard.times < 2 && heard.frames + 4 < c.pulse;
                const bool isEnd = c.finite && gEndedEvents.load() != 1;
                // The last time that it is placed it leaves the device as much
                // to take as it took before.
                const bool isLate =
                    firstAudibleFrame(gDevice.heard, 0.02f) >
                    std::max(c.scheduled, 0L) + 2 * (long)gDevice.taken + kFadeFrames + 4;
                twice += isTwice ? 1 : 0;
                holes += isHole ? 1 : 0;
                cut += isCut ? 1 : 0;
                ends += isEnd ? 1 : 0;
                late += isLate ? 1 : 0;
                if ((isTwice || isHole || isCut || isEnd || isLate) && first == ~0u)
                    first = reads;
            }
            EXPECT(first == ~0u,
                   "%s, playhead %u: of %u ways the device can read, the sound "
                   "is heard twice in %u, with a hole in %u, cut in %u, late in "
                   "%u, and its end is not reported once in %u (the first: "
                   "0x%02x)", c.name, playhead, ways, twice, holes, cut, late,
                   ends, first);
        }
    }
}

// The same of a sound that plays, when it is silenced: it does not come back,
// and it goes as smoothly as when the device does not read meanwhile.
void testAChangeIsHeardOnceWheneverTheDeviceReads()
{
    struct Change {
        const char* name;
        std::function<void(SoLoud::Soloud&, SoLoud::handle)> make;
    };
    const Change changes[] = {
        {"setVolume", [](SoLoud::Soloud& e, SoLoud::handle h) { e.setVolume(h, 0); }},
        {"stop", [](SoLoud::Soloud& e, SoLoud::handle h) { e.stop(h); }},
        {"setPause", [](SoLoud::Soloud& e, SoLoud::handle h) { e.setPause(h, true); }},
    };
    for (const Change& change : changes) {
        for (const unsigned int offset : {256u, 768u, 924u}) {
            float undisturbed = 0;
            Rig rig;
            PulseSource constant(1u << 30, 0.5f);
            // As many quanta as the window can have.
            for (unsigned int reads = 0; reads < 16; ++reads) {
                rig.startOver();
                gDevice = ListeningDevice();
                gDevice.reads = reads;
                const SoLoud::handle h = rig.engine.play(constant);
                rig.topUp();
                rig.discard(1024 + offset - 64);
                gDevice.read(rig.engine, 64);
                rig.engine.mRemixTestHook = deviceListensDuringRemix;
                change.make(rig.engine, h);
                rig.engine.mRemixTestHook = nullptr;
                gDevice.readOn(rig);

                float step = 0, rise = 0;
                for (size_t i = 2; i < gDevice.heard.size(); i += 2) {
                    const float d = gDevice.heard[i] - gDevice.heard[i - 2];
                    step = std::max(step, std::fabs(d));
                    rise = std::max(rise, d);
                }
                if (reads == 0)
                    undisturbed = step;
                EXPECT(gDevice.heard.front() > 0.35f &&
                           std::fabs(gDevice.heard.back()) < 1e-6f,
                       "%s: from %f to %f", change.name, gDevice.heard.front(),
                       gDevice.heard.back());
                EXPECT(rise < 1e-4f,
                       "%s %u frames after a boundary, device reads 0x%x: the "
                       "sound comes back by %f", change.name, offset, reads,
                       rise);
                // The change crossfades over 32 frames, wherever it starts.
                EXPECT(step <= std::max(undisturbed, 0.36f / 32),
                       "%s %u frames after a boundary, device reads 0x%x: a "
                       "step of %f, undisturbed %f", change.name, offset, reads,
                       step, undisturbed);
            }
        }
    }
}

// When the device reads on until the ring has no room left for a start, or takes
// the start each time that it is placed, the sound starts at the write head,
// from its first frame, and is a voice like any other: its position counts from
// there, it can be set up, and what is played next rolls back over the places
// it was not heard at.
void testAStartTheRingCannotTake()
{
    // Sounds that go on past the end of the window, and one that ends in it
    // wherever it is placed.
    const std::pair<unsigned int, bool> sounds[] = {
        {600, false}, {600, true}, {64, true}};
    for (const auto& [kFrames, finite] : sounds) {
        for (const bool toTheEnd : {false, true}) {
            Rig rig(kQuantum, 2 * kRenderAhead);
            PulseSource a(kFrames, 1.0f, finite);
            PulseSource b(64, 0.25f);
            gEndedEvents = 0;
            rig.engine.setVoiceEndedCallback(countEndedVoice);
            rig.topUp();
            const unsigned long long writeHead = 2 * kRenderAhead;
            rig.discard(toTheEnd ? writeHead - kQuantum - 100 : 2048 + 300);
            gDevice = ListeningDevice();
            resetRemixHook(0);
            if (toTheEnd) {
                // In every quantum, until it leaves 100 frames.
                rig.engine.mRemixTestHook = [](SoLoud::Soloud* engine) {
                    if (engine->mRenderRing.availableToRead() >= kPeriodFrames + 100)
                        gDevice.read(*engine, kPeriodFrames);
                };
            } else {
                // In the first quantum of each re-mix, the last time more than
                // before.
                rig.engine.mRemixTestHook = [](SoLoud::Soloud* engine) {
                    const bool first = engine->mRemixStartPos <= gRemixLastStartPos;
                    gRemixLastStartPos = engine->mRemixStartPos;
                    if (first)
                        gDevice.read(*engine, ++gRemixCount > RETRO_START_ATTEMPTS
                                                  ? 4 * kPeriodFrames
                                                  : kPeriodFrames);
                };
            }
            const SoLoud::handle h = rig.engine.play(a);
            rig.engine.mRemixTestHook = nullptr;
            EXPECT(h != 0 && rig.engine.isValidVoiceHandle(h), "play failed");
            EXPECT(toTheEnd || gRemixCount == 1 + RETRO_START_ATTEMPTS,
                   "%d re-mixes", gRemixCount);
            EXPECT(rig.engine.getStreamPosition(h) == 0, "the sound is at %f",
                   rig.engine.getStreamPosition(h));
            EXPECT(gEndedEvents.load() == 0 && rig.engine.mRetiredVoiceCount == 0,
                   "%d ended events, %u voices kept", gEndedEvents.load(),
                   rig.engine.mRetiredVoiceCount);

            // Set up right after its start, as an app does. The second change
            // is one that no checkpoint with the voice in it can be used after,
            // and only the sound that ended in the window is in none.
            rig.engine.setInaudibleBehavior(h, true, false);
            if (kFrames == 64)
                rig.engine.setPanAbsolute(h, 0.8f, 0.8f);
            // Rolls back to a checkpoint from before the write head.
            if (!toTheEnd)
                gDevice.read(rig.engine, kQuantum);
            const long long ahead = (long long)rig.available();
            const long long playhead = (long long)gDevice.heard.size() / 2;
            EXPECT(rig.engine.play(b) != 0, "play of the second sound failed");
            gDevice.readOn(rig);

            std::vector<float>& heard = gDevice.heard;
            const long long second = firstAudibleFrame(heard, 0.02f);
            EXPECT(toTheEnd || (second >= playhead && second <= playhead + kFadeFrames + 4),
                   "%u frames: the second sound starts at frame %lld, the "
                   "playhead was at %lld", kFrames, second, playhead);
            const Heard first = heardOf(heard, 0.4f);
            EXPECT(first.times == 1 && first.frames + 4 >= kFrames &&
                       first.frames <= kFrames + 4,
                   "heard %u times, %u frames of a sound of %u", first.times,
                   first.frames, kFrames);
            const long long onset = firstAudibleFrame(heard, 0.4f);
            EXPECT(onset >= playhead + ahead && onset <= playhead + ahead + 4,
                   "%u frames: the sound starts at frame %lld, the write head "
                   "is at %lld", kFrames, onset, playhead + ahead);
            EXPECT(gEndedEvents.load() == (finite ? 1 : 0), "%d ended events",
                   gEndedEvents.load());
        }
    }
}

// A voice that ends in the window is kept while its start is being placed, also
// when as many others are kept already as there can be.
void testAStartIsPlacedAgainWhenManyVoicesAreKept()
{
    Rig rig;
    // They end after the sound does, so all of them are back in the re-mix.
    PulseSource silent(1200, 0.0f, true, true);
    PulseSource a(64, 1.0f, true);
    rig.engine.setMaxActiveVoiceCount(128);
    rig.topUp();
    rig.discard(2048);
    for (int i = 0; i < RETRO_RETIRED_CAPACITY; ++i)
        EXPECT(rig.engine.play(silent) != 0, "play %d failed", i);
    EXPECT(rig.engine.mRetiredVoiceCount == RETRO_RETIRED_CAPACITY,
           "%u voices kept", rig.engine.mRetiredVoiceCount);

    gDevice = ListeningDevice();
    gDevice.reads = 1;
    rig.engine.mRemixTestHook = deviceListensDuringRemix;
    const SoLoud::handle h = rig.engine.play(a);
    rig.engine.mRemixTestHook = nullptr;
    EXPECT(h != 0, "play failed");
    EXPECT(rig.engine.mRetiredVoiceCount <= RETRO_RETIRED_CAPACITY,
           "%u voices kept", rig.engine.mRetiredVoiceCount);
    gDevice.readOn(rig);
    const Heard heard = heardOf(gDevice.heard, 0.02f);
    EXPECT(heard.times == 1 && heard.frames >= 60 && heard.frames <= 68,
           "heard %u times, %u frames of a sound of 64", heard.times,
           heard.frames);
}

// A start placed again after a device read can land past the next quantum
// boundary. The re-mix that was copied re-captured the checkpoint there, with
// the voice in it partly played: the replay puts the voice back to its birth,
// so it is still heard from its first frame.
void testAStartPlacedAgainPastAQuantumBoundary()
{
    long long onset = -1;
    const unsigned int playhead = 2048 + kQuantum - 100;
    auto play = [&](int deviceReads) {
        Rig rig;
        PulseSource a(128, 1.0f);
        rig.topUp();
        rig.discard(playhead);
        resetRemixHook(deviceReads);
        rig.engine.mRemixTestHook = deviceReadsDuringRemix;
        const SoLoud::handle h = rig.engine.play(a);
        rig.engine.mRemixTestHook = nullptr;
        EXPECT(h != 0, "play failed");
        std::vector<float> buf = rig.readAll();
        onset = firstAudibleFrame(buf, 0.02f);
        return energy(buf);
    };
    const double whole = play(0);
    const double heard = play(1);
    EXPECT(gRemixCount == 2, "%d re-mixes, expected 2", gRemixCount);
    EXPECT(onset >= kFadeFrames && onset <= kFadeFrames + 4,
           "onset at %lld, expected ~%ld", onset, kFadeFrames);
    EXPECT(std::fabs(heard - whole) < 0.01,
           "heard %f of a sound placed again past a quantum boundary, "
           "undisturbed %f", heard, whole);
}

// A rewrite that starts inside a quantum fades in from the old ring content
// over RETRO_REWRITE_CROSSFADE_FRAMES. A voice started there begins right
// after the fade, so it is heard whole instead of being faded in.
void testAVoiceStartsAfterTheCrossfade()
{
    long long onset = -1;
    const double whole = energy(playPulseWhileTheDeviceReads(2048, 0, &onset));

    const double heard = energy(playPulseWhileTheDeviceReads(2304, 0, &onset));
    EXPECT(onset >= kFadeFrames && onset <= kFadeFrames + 4,
           "onset at %lld with the playhead inside a quantum, expected ~%ld",
           onset, kFadeFrames);
    EXPECT(std::fabs(heard - whole) < 0.01,
           "heard %f of a sound started inside a quantum, whole %f: the "
           "crossfade attenuated its start", heard, whole);
    EXPECT(gRemixCount == 1, "%d re-mixes, expected 1", gRemixCount);
}

// A scheduled time inside the crossfade is moved after it; a later one is
// kept exactly.
void testScheduledStartsAndTheCrossfade()
{
    for (const long ahead : {10L, kFadeFrames, 100L}) {
        Rig rig;
        PulseSource a(64, 1.0f);
        rig.topUp();
        rig.discard(2304);
        const SoLoud::time playhead = rig.engine.getPlayheadTime();
        rig.engine.playScheduled(playhead + (double)ahead / kSampleRate, a);

        const long want = ahead < kFadeFrames ? kFadeFrames : ahead;
        std::vector<float> buf = rig.readAll();
        const long long onset = firstAudibleFrame(buf, 0.02f);
        EXPECT(onset >= want && onset <= want + 4,
               "scheduled %ld frames ahead: onset at %lld, expected ~%ld",
               ahead, onset, want);
        EXPECT(std::fabs(energy(buf) - 64 * 0.70710678) < 0.01,
               "scheduled %ld frames ahead: heard %f of the sound", ahead,
               energy(buf));
    }
}

// The device keeps reading during every re-mix: the start is placed again
// RETRO_START_ATTEMPTS times at most, and the voice ends exactly once, with no
// leak and no second ended event.
void testAStartThatKeepsMissingEndsTheVoiceOnce()
{
    Rig rig;
    PulseSource a(64, 1.0f, true);
    gEndedEvents = 0;
    rig.engine.setVoiceEndedCallback(countEndedVoice);

    rig.topUp();
    rig.discard(1024);
    resetRemixHook(100);
    rig.engine.mRemixTestHook = deviceReadsDuringRemix;
    const SoLoud::handle h = rig.engine.play(a);
    rig.engine.mRemixTestHook = nullptr;
    EXPECT(h != 0, "play failed");
    EXPECT(gRemixCount == 1 + RETRO_START_ATTEMPTS,
           "%d re-mixes, expected %d", gRemixCount, 1 + RETRO_START_ATTEMPTS);

    // The last time it leaves the device as much to read as it took: the sound
    // is heard then, whole, and not only from the write head on.
    const std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= 0 && onset <= (long)kPeriodFrames + kFadeFrames + 4,
           "onset at %lld, expected at most %ld", onset,
           (long)kPeriodFrames + kFadeFrames);
    EXPECT(std::fabs(energy(buf) - 64 * 0.70710678) < 0.01,
           "heard %f of the sound", energy(buf));

    // Whatever was placed, the engine is consistent: the finite voice ends
    // once the window has been mixed past it.
    for (int i = 0; i < 8; ++i) {
        rig.topUp();
        rig.readAll();
    }
    EXPECT(!rig.engine.isValidVoiceHandle(h), "the voice never ended");
    EXPECT(gEndedEvents.load() == 1, "%d ended events, expected 1",
           gEndedEvents.load());
    EXPECT(rig.engine.getActiveVoiceCount() == 0, "a voice is still active");
}

// A finite sound shorter than the window that the device does not disturb
// ends once, as before.
void testShortFiniteSoundEndsOnce()
{
    Rig rig;
    PulseSource a(64, 1.0f, true);
    gEndedEvents = 0;
    rig.engine.setVoiceEndedCallback(countEndedVoice);

    rig.topUp();
    rig.discard(2048);
    const SoLoud::handle h = rig.engine.play(a);
    std::vector<float> buf = rig.readAll();
    const long long onset = firstAudibleFrame(buf, 0.02f);
    EXPECT(onset >= 0 && onset <= 4, "onset at %lld, expected ~0", onset);
    EXPECT(!rig.engine.isValidVoiceHandle(h),
           "the voice outlived the window it ended in");
    EXPECT(gEndedEvents.load() == 1, "%d ended events, expected 1",
           gEndedEvents.load());
}

// A sound longer than what the device took keeps its beginning: the start is
// placed again instead of losing the first period of the sound.
void testLongSoundKeepsItsAttackAfterADeviceRead()
{
    Rig rig;
    CountSource count;

    rig.topUp();
    rig.discard(2048);
    resetRemixHook(1);
    rig.engine.mRemixTestHook = deviceReadsDuringRemix;
    rig.engine.play(count);
    rig.engine.mRemixTestHook = nullptr;

    // As in testRetroactivePlayWhileTheDeviceReads: which source frame the
    // playhead is at, once the 32-frame crossfade is over.
    const std::vector<float> out = rig.readAll();
    const float step = out.size() >= 84 ? out[82] - out[80] : 0.0f;
    const long frame = step > 1e-7f ? std::lround(out[80] / step) - 40 : -1;
    EXPECT(frame == -kFadeFrames,
           "the playhead is at output frame %ld of the new voice, want %ld: "
           "the beginning of the sound was lost",
           frame, -kFadeFrames);
}

// The frequency of the tone in the left channel of `buf` from frame `from`
// to frame `to`, from its rising zero crossings; 0 without two of them.
double toneFrequency(const std::vector<float>& buf, long long from,
                     long long to)
{
    double first = -1, last = -1;
    int crossings = 0;
    for (long long i = from + 1; i < to && (size_t)(2 * i) < buf.size(); ++i) {
        const float a = buf[2 * (i - 1)], b = buf[2 * i];
        if (a < 0 && b >= 0) {
            const double t = (double)(i - 1) + a / (a - b);
            if (first < 0)
                first = t;
            last = t;
            ++crossings;
        }
    }
    return crossings < 2 ? 0.0
                         : (crossings - 1) * (double)kSampleRate / (last - first);
}

// A voice born with its pitch kept (PreservePitchRequest) whose start is
// placed again because the device read during the re-mix: the new placement
// replays its birth from the journal, which has the voice with its time
// stretch, so the voice keeps its pitch from the frame it is heard at. A
// sine of 440 Hz at twice the speed, with the speech algorithm and with the
// music one: 440 Hz, 880 Hz from a birth replayed without the stretch.
// play() gets the speed right after, as an app sets the speed of a voice it
// has just played; playScheduled() at the playhead has it. The voice placed
// again starts after the crossfade, where it plays what the same start with
// the device not reading plays from the playhead. Before the crossfade ends,
// the ring still fades out the voice as the first re-mix placed it. The
// speed set after play() replays the birth again, from the playhead, so from
// the start placed again to its end the voice of play() plays what the voice
// of playScheduled() plays. A birth that cannot be replayed gets the speed
// at the end of the ring instead: the voice plays the ring at speed 1, at
// 440 Hz all the same, and falls behind.
void testAStartPlacedAgainKeepsItsPitch()
{
    const unsigned int frames = 2 * kSampleRate;
    std::vector<float> sine(frames);
    for (unsigned int i = 0; i < frames; ++i)
        sine[i] = 0.5f * (float)std::sin(2.0 * M_PI * 440.0 * i / kSampleRate);

    for (const unsigned int mode : {(unsigned int)SoLoud::TimeStretch::SPEECH,
                                    (unsigned int)SoLoud::TimeStretch::MUSIC}) {
        // The whole voice placed again, of play() and of playScheduled().
        std::vector<float> placedAgain[2];
        for (int scheduled = 0; scheduled < 2; ++scheduled) {
            const char* how = scheduled
                ? (mode == SoLoud::TimeStretch::MUSIC ? "playScheduled, music"
                                                      : "playScheduled, speech")
                : (mode == SoLoud::TimeStretch::MUSIC ? "play, music"
                                                      : "play, speech");
            // Without a device read, then with one during the first re-mix.
            std::vector<float> bufs[2];
            int remixes[2] = {0, 0};
            for (int reads = 0; reads < 2; ++reads) {
                Rig rig;
                // Made after the engine, so it goes first: a sound stops its
                // voices in the engine as it goes.
                SoLoud::Wav wav;
                wav.loadRawWave(sine.data(), frames, (float)kSampleRate, 1, true, false);
                rig.topUp();
                rig.discard(2048);
                SoLoud::PreservePitchRequest request = {mode, SoLoud::SO_NO_ERROR};
                resetRemixHook(reads);
                rig.engine.mRemixTestHook = deviceReadsDuringRemix;
                const SoLoud::handle h = scheduled
                    ? rig.engine.playScheduled(rig.engine.getPlayheadTime(), wav,
                                               1.0f, 0.0f, 0, 2.0f, false, 0, 0,
                                               -1, -1, 0, 0, &request)
                    : rig.engine.play(wav, 1.0f, 0.0f, false, 0, &request);
                rig.engine.mRemixTestHook = nullptr;
                remixes[reads] = gRemixCount;
                if (!scheduled)
                    rig.engine.setRelativePlaySpeed(h, 2.0f);
                EXPECT(h != 0 && request.mResult == SoLoud::SO_NO_ERROR &&
                           rig.engine.getPreservePitch(h),
                       "%s, %d device reads: handle %u, result %d, pitch kept %d",
                       how, reads, h, (int)request.mResult,
                       rig.engine.getPreservePitch(h));
                bufs[reads] = rig.readAll();
                if (reads == 1) {
                    // 1.5 s: the voice lasts 1 s at twice the speed.
                    std::vector<float>& voice = placedAgain[scheduled];
                    voice = bufs[reads];
                    for (int i = 0; i < 64 && voice.size() < 3 * (size_t)kSampleRate; ++i) {
                        rig.topUp();
                        const std::vector<float> more = rig.readAll();
                        voice.insert(voice.end(), more.begin(), more.end());
                    }
                }
            }
            EXPECT(remixes[0] == 1 && remixes[1] == 2,
                   "%s: %d re-mixes without a device read, %d with one, expected "
                   "1 and 2: the start was not placed again",
                   how, remixes[0], remixes[1]);
            const std::vector<float>& whole = bufs[0];
            const std::vector<float>& again = bufs[1];
            float worst = 0.0f;
            for (size_t k = 0; k < 4096 && 2 * (kFadeFrames + k) < again.size() &&
                               2 * k < whole.size();
                 ++k)
                worst = std::max(worst,
                                 std::fabs(again[2 * (kFadeFrames + k)] - whole[2 * k]));
            EXPECT(worst < 1e-5f,
                   "%s: placed again after the crossfade, the voice differs by up "
                   "to %f from its start without the device read",
                   how, worst);
            // 30 ms of the tone, after its first 5 ms.
            const double f = toneFrequency(again, kFadeFrames + 220,
                                           kFadeFrames + 220 + 1323);
            EXPECT(std::fabs(f / 440.0 - 1.0) <= 0.02,
                   "%s: %.1f Hz from the start placed again, 440 expected", how, f);
        }
        const std::vector<float>& ofPlay = placedAgain[0];
        const std::vector<float>& ofScheduled = placedAgain[1];
        float worst = 0.0f;
        long long at = -1;
        for (size_t k = kFadeFrames; 2 * k < ofPlay.size() && 2 * k < ofScheduled.size(); ++k) {
            const float d = std::fabs(ofPlay[2 * k] - ofScheduled[2 * k]);
            if (d > worst) {
                worst = d;
                at = (long long)k - kFadeFrames;
            }
        }
        EXPECT(worst < 1e-5f,
               "%s: from the start placed again, the voice of play() with the "
               "speed set right after differs by up to %f (frame %lld) from the "
               "voice of playScheduled() with the speed",
               mode == SoLoud::TimeStretch::MUSIC ? "music" : "speech", worst, at);
    }
}
#endif

// Every test. The pulse sources of the tests that do not say so are kept
// after their voices end, or not, as gRetirablePulses says.
void runAll()
{
    testRetroactivePlayInsertion();
    testAStartRightAfterTheVoiceLimitIsSet();
    testAStartRightAfterTheVoiceLimitIsSetWhilePlaying();
    testAStartRightAfterTheGlobalVolumeChanges();
    testChordJournalReplay();
    testScheduledInWindow();
    testFallbackNonRestorable();
    testEndedReconciliation();
    testEmptyRemixBitExact();
    testFeatureOffUnchanged();
    testWavRetroactive();
    testRetroactivePlay3dScheduledNow();
    testRetroactivePlay3dScheduledInWindow();
    testRetroactivePlay3dKeepsItsGains();
    testRetroactivePlay3dDistanceDelay();
    testRetroactiveStop();
    testRetroactiveVolume();
    testParamJournalReplay();
    testRetroactivePause();
    testScheduledStopInWindow();
    testScheduledFadeInWindow();
    testShortFadeThenStopWhenTheRemixIsRefused();
    testStopWithFade();
    testStopWithFadeAndARollback();
    testPauseWithFadeAndARollback();
    testHoldAndARollback();
    testScheduledStopWithFadeAndARollback();
    testScheduledStopWithFade();
    testScheduledStopWithFadeWhenTheRemixIsRefused();
    testAStopScheduledAgainDuringItsFade();
    testFadeInOfAStart();
    testFadeBackInAndARollback();
    testWriteHeadScheduledFadeSurvivesRetroactivePlay();
    testPitchShiftedResamplerBlockBoundaryContinuity();
    testSubSampleMicrosecondRoundingNoSpuriousRollback();
    testRepeatedRollbacksDoNotDoubleExtendStopSamplesLeft();
    testLongIdleNoStreamTimeOrRingDrift();
    testGroupFadesStartFromEachVoice();
    testRetroactiveFadeStartsFromTheLiveValue();
    testFadeToTheWriteHeadValueFades();
    testSpeedChangeAtThePlayheadDoesNotSkip();
    testSpeedChangeOfANewVoiceStartsAtOnce();
#if defined(SOLOUD_RETRO_TEST_HOOKS)
    testRetroactivePlayWhileTheDeviceReads();
    testShortSoundSurvivesADeviceReadDuringTheRemix();
    testAStartIsHeardOnceWheneverTheDeviceReads();
    testAChangeIsHeardOnceWheneverTheDeviceReads();
    testAStartTheRingCannotTake();
    testAStartIsPlacedAgainWhenManyVoicesAreKept();
    testAStartPlacedAgainPastAQuantumBoundary();
    testAVoiceStartsAfterTheCrossfade();
    testScheduledStartsAndTheCrossfade();
    testAStartThatKeepsMissingEndsTheVoiceOnce();
    testShortFiniteSoundEndsOnce();
    testLongSoundKeepsItsAttackAfterADeviceRead();
    testAStartPlacedAgainKeepsItsPitch();
#endif
    testThePositionOfAVoiceEndedInTheWindow();
    testAStartAfterAVoiceEndedInTheWindow();
    testSoundsPlayedInARowKeepTheirSpacing();
    testSettingUpAVoiceAfterItsPlayKeepsTheSpacing();
    testClockedPlaysKeepTheirSpacingAfterARollback();
    testVoiceFlagsSurviveARollback();
    testAVoiceMovedToABusStaysThere();
    testAStartAfterAStop();
    testAStartAfterAStopAtTheWriteHead();
    testASourceDestroyedWithAKeptVoice();
    testAKeptVoiceKeepsItsSlot();
    testMoreVoicesEndThanAreKept();
}

} // namespace

int main()
{
    for (const bool retirable : {false, true}) {
        gRetirablePulses = retirable;
        runAll();
        EXPECT(gPulseInstances == 0, "%d pulse instances were never deleted",
               gPulseInstances);
    }

    std::fprintf(stderr, "\n%d assertions, %d failures\n", gAssertions,
                 gFailures);
    return gFailures == 0 ? 0 : 1;
}
