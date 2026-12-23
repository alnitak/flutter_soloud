// Standalone native tests for filter instances and the core filter
// operations, on the null backend (no audio device needed).
//
// Scenarios (pass one name to run only that one):
//
//   getter  getFilterParameter() on a voice handle races voices that end in
//           the mix and new voices that take their slots. The handle must be
//           resolved under the audio mutex: resolving it first reads the
//           voice table (and the voice's play index) while the mixer can
//           delete that voice. Run under ThreadSanitizer (--tsan), which
//           reports the unsynchronized voice-table read.
//
//   compressor  A new compressor instance (each voice that plays with the
//           filter gets one) fed a steady signal well below its threshold
//           must leave it untouched from the first sample: its level
//           detector has to start from silence. One that starts at full
//           scale ducks the start of every voice until it releases.
//
//   restore  An echo or flanger snapshot taken before the filter's first
//           block (play() takes one for the checkpoint journal) has no delay
//           line. Restoring it must also empty the live delay line, or a
//           retroactive re-mix plays what the line heard since a second
//           time. Checked on a filter instance directly, and end to end: a
//           second play() inside the render-ahead window re-mixes a voice
//           that carries the filter.
//
//   flanger  The flanger's LFO must sweep each channel over the block's
//           frames from the same phase: two channels with the same input
//           come out the same, a stereo channel the same as a mono one, and
//           the output barely depends on the block size the mixer calls it
//           with (only isolated samples where the delay rounds the other
//           way).
//
//   range   A fade and an oscillation keep every parameter of every built-in
//           filter within its range, whatever ends they are given and
//           whichever end is the higher, and the output stays finite and
//           bounded. Past it some filters blow up (a biquad with a resonance
//           of 0, an echo with a filter of 2, a reverb with a damp of -1),
//           and a pitch shift of -1e6 reads out of bounds.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/filter_ops_test.sh [--asan|--tsan] [scenario]

#include "filters/amplitude_modulator_filter.h"
#include "filters/compressor.h"
#include "filters/filters.h"
#include "filters/limiter.h"
#include "filters/parametric_eq_filter.h"
#include "filters/pitch_shift_filter.h"

#include "soloud.h"
#include "soloud_bassboostfilter.h"
#include "soloud_biquadresonantfilter.h"
#include "soloud_echofilter.h"
#include "soloud_flangerfilter.h"
#include "soloud_freeverbfilter.h"
#include "soloud_lofifilter.h"
#include "soloud_robotizefilter.h"
#include "soloud_waveshaperfilter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace {

constexpr unsigned int kSampleRate = 44100;
constexpr unsigned int kBuffer = 512;
constexpr unsigned int kChannels = 2;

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

// A stereo tone. With a frame limit the voice ends after that many frames,
// which the mixer notices and stops (deleting the voice instance) inside
// the mix block.
class ToneSource;

class ToneInstance final : public SoLoud::AudioSourceInstance {
public:
    explicit ToneInstance(ToneSource *parent) : parent_(parent) {}
    unsigned int getAudio(float *buffer, unsigned int samples,
                          unsigned int bufferSize) override;
    bool hasEnded() override;

private:
    ToneSource *parent_;
    unsigned int offset_ = 0;
};

class ToneSource final : public SoLoud::AudioSource {
public:
    explicit ToneSource(unsigned int frames = 0) : frames(frames) {
        mBaseSamplerate = static_cast<float>(kSampleRate);
        mChannels = kChannels;
    }
    SoLoud::AudioSourceInstance *createInstance() override {
        return new ToneInstance(this);
    }
    const unsigned int frames;
};

unsigned int ToneInstance::getAudio(float *buffer, unsigned int samples,
                                    unsigned int bufferSize) {
    unsigned int count = samples;
    if (parent_->frames != 0)
        count = std::min(samples, parent_->frames - std::min(offset_, parent_->frames));
    for (unsigned int ch = 0; ch < mChannels; ++ch)
        for (unsigned int i = 0; i < count; ++i)
            buffer[ch * bufferSize + i] =
                0.25f * std::sin(0.05f * static_cast<float>(offset_ + i) +
                                 static_cast<float>(ch));
    offset_ += count;
    return count;
}

bool ToneInstance::hasEnded() {
    return parent_->frames != 0 && offset_ >= parent_->frames;
}

bool initEngine(SoLoud::Soloud &soloud) {
    const SoLoud::result r = soloud.init(SoLoud::Soloud::CLIP_ROUNDOFF,
                                         SoLoud::Soloud::NULLDRIVER,
                                         kSampleRate, kBuffer, kChannels);
    EXPECT(r == SoLoud::SO_NO_ERROR, "soloud.init failed: %u", r);
    return r == SoLoud::SO_NO_ERROR;
}

// ---- getter -----------------------------------------------------------------

void testFilterGetterRacesVoiceEnd() {
    std::printf("getter: getFilterParameter racing voices that end in the mix\n");

    SoLoud::Soloud soloud;
    if (!initEngine(soloud))
        return;

    // Shorter than one block: every voice ends, and is deleted, in the first
    // mix block that renders it.
    ToneSource blip(64);
    SoLoud::BiquadResonantFilter biquad;
    blip.setFilter(0, &biquad);

    std::atomic<bool> stop{false};
    std::atomic<SoLoud::handle> latest{0};
    std::atomic<unsigned long> reads{0};
    std::atomic<unsigned long> plays{0};

    std::thread mixer([&] {
        std::vector<float> out(256 * kChannels);
        while (!stop.load())
            soloud.mix(out.data(), 256);
    });
    std::thread player([&] {
        while (!stop.load()) {
            const SoLoud::handle h = soloud.play(blip);
            if (h != 0) {
                latest.store(h);
                plays.fetch_add(1);
            }
            std::this_thread::yield();
        }
    });
    std::thread getter([&] {
        while (!stop.load()) {
            const SoLoud::handle h = latest.load();
            if (h != 0) {
                (void)soloud.getFilterParameter(h, 0, 0);
                reads.fetch_add(1);
            }
            // A pure spin starves the player and the mixer on small CI runners.
            std::this_thread::yield();
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    stop.store(true);
    getter.join();
    player.join();
    mixer.join();

    std::printf("  %lu plays, %lu filter reads\n", plays.load(), reads.load());
    EXPECT(plays.load() > 20, "too few voices were played to race: %lu",
           plays.load());
    EXPECT(reads.load() > 100, "too few filter reads: %lu", reads.load());

    soloud.stopAll();
    std::vector<float> out(kBuffer * kChannels);
    soloud.mix(out.data(), kBuffer);
    blip.setFilter(0, nullptr);
    soloud.deinit();
}

// ---- compressor -------------------------------------------------------------

void testCompressorStartsFromSilence() {
    std::printf("compressor: a signal below the threshold passes untouched from the start\n");
    constexpr unsigned int kFrames = 512;
    constexpr float kLevel = 0.1f; // -20 dBFS, below the default -6 dB threshold

    Compressor parent(kSampleRate);
    std::unique_ptr<SoLoud::FilterInstance> instance(parent.createInstance());

    std::vector<float> buffer(kFrames * kChannels);
    int changed = 0;
    float firstGain = 1.0f;
    float minGain = 1.0f;
    for (int block = 0; block < 16; ++block) {
        for (unsigned int ch = 0; ch < kChannels; ++ch)
            for (unsigned int i = 0; i < kFrames; ++i)
                buffer[ch * kFrames + i] = (i % 2 == 0) ? kLevel : -kLevel;
        instance->filter(buffer.data(), kFrames, kFrames, kChannels,
                         static_cast<float>(kSampleRate), 0.0);
        if (block == 0)
            firstGain = std::fabs(buffer[0]) / kLevel;
        for (float s : buffer) {
            minGain = std::min(minGain, std::fabs(s) / kLevel);
            if (std::fabs(std::fabs(s) - kLevel) > 1e-4f)
                ++changed;
        }
    }
    EXPECT(changed == 0,
           "%d of %u samples changed; the first came out at %.2f dB, the lowest at "
           "%.2f dB",
           changed, 16 * kFrames * kChannels, 20.0f * std::log10(firstGain),
           20.0f * std::log10(minGain));

    // A signal above the threshold is still compressed, once the attack has
    // caught up with it.
    for (unsigned int ch = 0; ch < kChannels; ++ch)
        for (unsigned int i = 0; i < kFrames; ++i)
            buffer[ch * kFrames + i] = (i % 2 == 0) ? 0.9f : -0.9f;
    for (int block = 0; block < 8; ++block)
        instance->filter(buffer.data(), kFrames, kFrames, kChannels,
                         static_cast<float>(kSampleRate), 0.0);
    const float loudGain = std::fabs(buffer[kFrames - 1]) / 0.9f;
    EXPECT(loudGain < 0.9f, "a signal 5 dB over the threshold is not compressed "
           "(gain %.3f)", loudGain);
}

// ---- restore ----------------------------------------------------------------

// A filter instance that has not run yet, snapshotted, run on a block,
// restored and run on the same block again must repeat its output.
void checkFreshSnapshotReplays(const char *name, SoLoud::Filter &filter) {
    constexpr unsigned int kFrames = 256;
    std::unique_ptr<SoLoud::FilterInstance> instance(filter.createInstance());
    std::unique_ptr<SoLoud::FilterStateSnapshot> fresh(instance->captureState());
    EXPECT(fresh != nullptr, "%s: no snapshot", name);
    if (fresh == nullptr)
        return;

    std::vector<float> input(kFrames * kChannels);
    for (unsigned int i = 0; i < input.size(); ++i)
        input[i] = 0.5f * std::sin(0.07f * static_cast<float>(i));
    std::vector<float> first = input;
    instance->filter(first.data(), kFrames, kFrames, kChannels,
                     static_cast<float>(kSampleRate), 0.0);
    instance->restoreState(fresh.get());
    std::vector<float> replay = input;
    instance->filter(replay.data(), kFrames, kFrames, kChannels,
                     static_cast<float>(kSampleRate), 0.0);

    float worst = 0.0f;
    unsigned int worstAt = 0;
    for (unsigned int i = 0; i < first.size(); ++i)
        if (std::fabs(first[i] - replay[i]) > worst) {
            worst = std::fabs(first[i] - replay[i]);
            worstAt = i;
        }
    EXPECT(worst == 0.0f, "%s: the replay after restoring a fresh snapshot differs by "
           "%g at sample %u (%g, first %g)", name, worst, worstAt, replay[worstAt],
           first[worstAt]);
}

// A steady mono source whose whole state is its position, so a retroactive
// re-mix can restore it.
class LevelSnapshot final : public SoLoud::SourceStateSnapshot {
public:
    unsigned int position = 0;
};

class LevelInstance final : public SoLoud::AudioSourceInstance {
public:
    explicit LevelInstance(float level) : level_(level) {}
    unsigned int getAudio(float *buffer, unsigned int samples,
                          unsigned int bufferSize) override {
        for (unsigned int ch = 0; ch < mChannels; ++ch)
            for (unsigned int i = 0; i < samples; ++i)
                buffer[ch * bufferSize + i] = level_;
        position_ += samples;
        return samples;
    }
    bool hasEnded() override { return false; }
    SoLoud::SourceStateSnapshot *captureSourceState() override {
        auto *s = new LevelSnapshot();
        s->position = position_;
        return s;
    }
    void restoreSourceState(SoLoud::SourceStateSnapshot *s) override {
        position_ = static_cast<LevelSnapshot *>(s)->position;
    }

private:
    float level_;
    unsigned int position_ = 0;
};

class LevelSource final : public SoLoud::AudioSource {
public:
    explicit LevelSource(float level) : level_(level) {
        mChannels = 1;
        mBaseSamplerate = 48000.0f;
    }
    ~LevelSource() override { stop(); }
    SoLoud::AudioSourceInstance *createInstance() override {
        return new LevelInstance(level_);
    }

private:
    float level_;
};

// Plays a steady voice, with [filter] on it when given, at the playhead of
// a render-ahead engine, then, when [secondPlay], a silent voice, which
// re-mixes the window the first one is in. Returns that window.
std::vector<float> renderWindow(SoLoud::Filter *filter, bool secondPlay) {
    SoLoud::Soloud engine;
    engine.setRenderAheadConfig(128, 2048);
    std::vector<float> window;
    if (engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER, 48000,
                    512, 1) != SoLoud::SO_NO_ERROR) {
        EXPECT(false, "the render-ahead engine should initialize");
        return window;
    }
    LevelSource steady(0.1f);
    LevelSource silent(0.0f);
    if (filter != nullptr)
        steady.setFilter(0, filter);
    // The device has played the first 128 frames.
    engine.renderRingTopUp_internal();
    std::vector<float> played(128);
    engine.mRenderRing.read(played.data(), 128);

    engine.play(steady);
    if (secondPlay)
        engine.play(silent);
    window.resize(engine.mRenderRing.availableToRead());
    engine.mRenderRing.read(window.data(), static_cast<unsigned int>(window.size()));
    engine.stopAll();
    engine.deinit();
    return window;
}

// The filter's share of each sample (filtered / unfiltered output: the
// voice's start ramp is applied after its filters) must not depend on
// whether a second play re-mixed the voice: the re-mix restores the
// filter's state from the voice's birth, when its delay line was empty.
void checkRemixKeepsTheFilterFresh(const char *name, SoLoud::Filter &filter) {
    const std::vector<float> once = renderWindow(&filter, false);
    const std::vector<float> onceDry = renderWindow(nullptr, false);
    const std::vector<float> remixed = renderWindow(&filter, true);
    const std::vector<float> remixedDry = renderWindow(nullptr, true);
    const size_t n = std::min(std::min(once.size(), onceDry.size()),
                              std::min(remixed.size(), remixedDry.size()));
    EXPECT(n > 1024, "%s: only %zu frames rendered", name, n);

    float worst = 0.0f;
    size_t worstAt = 0;
    for (size_t i = 0; i < n; ++i) {
        if (onceDry[i] < 1e-3f || remixedDry[i] < 1e-3f)
            continue;
        const float d = std::fabs(remixed[i] / remixedDry[i] - once[i] / onceDry[i]);
        if (d > worst) {
            worst = d;
            worstAt = i;
        }
    }
    EXPECT(worst < 1e-4f, "%s: the re-mix changes the filter's gain by %g at frame %zu "
           "(%g, once %g)", name, worst, worstAt,
           worstAt < n ? remixed[worstAt] / remixedDry[worstAt] : 0.0f,
           worstAt < n ? once[worstAt] / onceDry[worstAt] : 0.0f);
}

void testRestoreOfABufferlessSnapshot() {
    std::printf("restore: a delay line restored from a snapshot without one starts empty\n");

    SoLoud::EchoFilter echo;
    echo.setParams(0.001f, 0.5f, 0.0f); // 48 frames at 48 kHz
    SoLoud::FlangerFilter flanger;
    flanger.setParams(0.005f, 10.0f); // up to 240 frames at 48 kHz

    checkFreshSnapshotReplays("echo", echo);
    checkFreshSnapshotReplays("flanger", flanger);
    checkRemixKeepsTheFilterFresh("echo", echo);
    checkRemixKeepsTheFilterFresh("flanger", flanger);
}

// ---- flanger ----------------------------------------------------------------

// Flanges [channels] copies of one signal laid out planar with a stride of
// kFlangerFrames, calling the filter on blocks of [block] frames the way the
// mixer does (a pointer into the block, the full stride).
constexpr unsigned int kFlangerFrames = 8192;

std::vector<float> flange(unsigned int channels, unsigned int block, float freq) {
    SoLoud::FlangerFilter flanger;
    flanger.setParams(0.005f, freq);
    std::unique_ptr<SoLoud::FilterInstance> instance(flanger.createInstance());
    std::vector<float> buffer(kFlangerFrames * channels);
    for (unsigned int ch = 0; ch < channels; ++ch)
        for (unsigned int i = 0; i < kFlangerFrames; ++i)
            buffer[ch * kFlangerFrames + i] = 0.4f * std::sin(0.13f * static_cast<float>(i));
    for (unsigned int i = 0; i < kFlangerFrames; i += block)
        instance->filter(buffer.data() + i, std::min(block, kFlangerFrames - i),
                         kFlangerFrames, channels, 48000.0f, i / 48000.0);
    return buffer;
}

void testFlangerLfoIsPerFrame() {
    std::printf("flanger: the LFO sweeps every channel alike, in any block size\n");

    for (const float freq : {10.0f, 40.0f}) {
        const std::vector<float> mono = flange(1, 128, freq);
        const std::vector<float> stereo = flange(2, 128, freq);
        const std::vector<float> stereoOneBlock = flange(2, kFlangerFrames, freq);

        int leftRight = 0;
        int leftMono = 0;
        for (unsigned int i = 0; i < kFlangerFrames; ++i) {
            if (stereo[i] != stereo[kFlangerFrames + i])
                ++leftRight;
            if (stereo[i] != mono[i])
                ++leftMono;
        }
        EXPECT(leftRight == 0, "%g Hz: %d of %u frames differ between two channels with "
               "the same input", freq, leftRight, kFlangerFrames);
        EXPECT(leftMono == 0, "%g Hz: %d of %u stereo frames differ from the mono "
               "output", freq, leftMono, kFlangerFrames);

        int differ = 0;
        float worst = 0.0f;
        for (unsigned int i = 0; i < stereo.size(); ++i) {
            const float d = std::fabs(stereo[i] - stereoOneBlock[i]);
            worst = std::max(worst, d);
            if (d > 1e-6f)
                ++differ;
        }
        std::printf("  %g Hz: %d of %zu samples differ between one block and blocks of "
                    "128\n", freq, differ, stereo.size());
        EXPECT(differ < static_cast<int>(stereo.size() / 100),
               "%g Hz: %d of %zu samples (worst %g) differ between one %u-frame block "
               "and blocks of 128", freq, differ, stereo.size(), worst, kFlangerFrames);
    }
}

// ---- range --------------------------------------------------------------------

struct BuiltInFilter {
    FilterType type;
    const char *name;
    // Only to read the parameters' ranges.
    std::unique_ptr<SoLoud::Filter> filter;
};

struct Automated {
    bool finite = true;
    float peak = 0;
    // The parameter, read after every block.
    float lowest = 1e30f, highest = -1e30f;
};

// A custom filter that only looks at the audio: after the filter under test
// and before the engine clips its output, which would hide a blow-up.
void listen(float *buffer, unsigned int samples, unsigned int stride,
            unsigned int channels, float, double, const float *, uint64_t,
            unsigned int, void *userData) {
    auto *result = static_cast<Automated *>(userData);
    for (unsigned int c = 0; c < channels; ++c)
        for (unsigned int i = 0; i < samples; ++i) {
            const float v = buffer[c * stride + i];
            result->finite = result->finite && std::isfinite(v);
            result->peak = std::max(result->peak, std::fabs(v));
        }
}

// What comes out of a new global filter [type] of [soloud] while [automate]
// moves a parameter.
template <typename F>
Automated runAutomated(SoLoud::Soloud &soloud, FilterType type, int param,
                       F automate) {
    Automated result;
    Filters filters(&soloud, nullptr, nullptr);
    EXPECT(filters.addFilter(type) == noError, "addFilter %d", (int)type);
    filters.getOrCreateCustomFilter(0)->setCallback(listen, &result, 1);
    EXPECT(filters.addFilter(CustomFilter, 0) == noError, "add the listener");
    std::vector<float> out(kBuffer * kChannels);
    for (int block = 0; block < 44; ++block) {
        if (block == 4)
            EXPECT(automate(filters) == noError,
                   "filter %d, parameter %d: refused", (int)type, param);
        soloud.mix(out.data(), kBuffer);
        float value = 0;
        filters.getFilterParams(0, type, param, &value);
        result.lowest = std::min(result.lowest, value);
        result.highest = std::max(result.highest, value);
    }
    filters.removeAllFilters();
    return result;
}

void testAutomationStaysInRange() {
    std::printf("range: fades and oscillations stay in the parameters' ranges\n");

    SoLoud::Soloud soloud;
    if (!initEngine(soloud))
        return;
    ToneSource tone;
    soloud.play(tone);

    std::vector<BuiltInFilter> all;
    auto add = [&](FilterType type, const char *name, SoLoud::Filter *filter) {
        all.push_back({type, name, std::unique_ptr<SoLoud::Filter>(filter)});
    };
    add(BiquadResonantFilter, "biquad", new SoLoud::BiquadResonantFilter());
    add(EchoFilter, "echo", new SoLoud::EchoFilter());
    add(LofiFilter, "lofi", new SoLoud::LofiFilter());
    add(FlangerFilter, "flanger", new SoLoud::FlangerFilter());
    add(BassboostFilter, "bassboost", new SoLoud::BassboostFilter());
    add(WaveShaperFilter, "waveshaper", new SoLoud::WaveShaperFilter());
    add(RobotizeFilter, "robotize", new SoLoud::RobotizeFilter());
    add(FreeverbFilter, "freeverb", new SoLoud::FreeverbFilter());
    add(PitchShiftFilter, "pitch shift", new PitchShift());
    add(LimiterFilter, "limiter", new Limiter(kSampleRate));
    add(CompressorFilter, "compressor", new Compressor(kSampleRate));
    add(ParametricEQFilter, "parametric EQ", new ParametricEq(&soloud));
    add(AmplitudeModulatorFilter, "amplitude modulator", new AmplitudeModulator());
    EXPECT(all.size() == (size_t)CustomFilter,
           "a built-in filter is missing here: %zu of %d", all.size(),
           (int)CustomFilter);

    constexpr float kTime = 0.1f;
    // The loudest in range is the compressor's makeup gain of 40 dB, x100.
    constexpr float kMaxPeak = 40.0f;
    float loudest = 0;
    for (const BuiltInFilter &f : all) {
        for (int p = 0; p < f.filter->getParamCount(); ++p) {
            // The parametric EQ has 64 bands with the same three parameters:
            // the first of each.
            if (f.type == ParametricEQFilter && p > ParametricEq::BAND_GAIN_OFFSET &&
                p != ParametricEq::BAND_FREQ_OFFSET && p != ParametricEq::BAND_Q_OFFSET)
                continue;
            const float lo = f.filter->getParamMin(p);
            const float hi = f.filter->getParamMax(p);
            const float span = hi - lo;
            auto check = [&](const Automated &a, const char *what, float from,
                             float to) {
                EXPECT(a.finite && a.peak <= kMaxPeak,
                       "%s, %s %s %g..%g: %s, peak %g", f.name,
                       f.filter->getParamName(p), what, from, to,
                       a.finite ? "finite" : "NaN or infinite", a.peak);
                EXPECT(a.lowest >= lo - 1e-5f * span && a.highest <= hi + 1e-5f * span,
                       "%s, %s %s %g..%g: moves in %g..%g, its range is %g..%g",
                       f.name, f.filter->getParamName(p), what, from, to,
                       a.lowest, a.highest, lo, hi);
                loudest = std::max(loudest, a.peak);
            };

            for (float to : {lo - span, hi + span, -1e6f, 1e6f, 0.0f}) {
                const Automated a = runAutomated(soloud, f.type, p, [&](Filters &filters) {
                    return filters.fadeFilterParameter(0, f.type, p, to, kTime);
                });
                check(a, "faded", to, to);
            }
            // With no time the parameter is there at once.
            const Automated jump = runAutomated(soloud, f.type, p, [&](Filters &filters) {
                return filters.fadeFilterParameter(0, f.type, p, lo - span, 0.0f);
            });
            check(jump, "faded in no time", lo - span, lo - span);

            const float ends[][2] = {{lo - span, hi + span}, {hi + span, lo - span},
                                     {hi, lo}, {hi - span / 4, lo + span / 4}};
            for (const auto &e : ends) {
                const Automated a = runAutomated(soloud, f.type, p, [&](Filters &filters) {
                    return filters.oscillateFilterParameter(0, f.type, p, e[0],
                                                            e[1], kTime);
                });
                check(a, "oscillated", e[0], e[1]);
                EXPECT(a.highest - a.lowest > span / 4,
                       "%s, %s oscillated %g..%g only moves in %g..%g", f.name,
                       f.filter->getParamName(p), e[0], e[1], a.lowest, a.highest);
            }
        }
    }
    std::printf("  the loudest peak is %g\n", loudest);
    soloud.stopAll();
    soloud.deinit();
}

} // namespace

int main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : nullptr;
    auto wanted = [&](const char *name) {
        return only == nullptr || std::strcmp(only, name) == 0;
    };

    if (wanted("getter"))
        testFilterGetterRacesVoiceEnd();
    if (wanted("compressor"))
        testCompressorStartsFromSilence();
    if (wanted("restore"))
        testRestoreOfABufferlessSnapshot();
    if (wanted("flanger"))
        testFlangerLfoIsPerFrame();
    if (wanted("range"))
        testAutomationStaysInRange();

    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
