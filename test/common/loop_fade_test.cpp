// Tests the fade at the wrap of a loop region (Soloud::setLoopFadeTime).
//
// A voice that loops a region cut at any point jumps between two unrelated
// samples at the wrap, which clicks. With a loop fade time, it fades out
// just before the region's end and in just after it wrapped to its start.
// Without one, the wrap stays sample-exact, as sample instruments with
// prepared loop points need.
//
// Renders a constant source through the null backend at 1000 Hz with a
// point resampler, so that every output frame is one source frame, and
// compares each frame with the same render without a fade.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/loop_fade_test.sh

#include "soloud.h"
#include "soloud_audiosource.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <vector>

namespace {

constexpr unsigned int kSampleRate = 1000;
constexpr float kLevel = 0.5f;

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

// [frameCount] frames at kLevel.
class ConstantSource final : public SoLoud::AudioSource {
public:
    class Instance final : public SoLoud::AudioSourceInstance {
    public:
        explicit Instance(ConstantSource* parent) : parent_(parent) {}

        unsigned int getAudio(float* buffer, unsigned int samplesToRead,
                              unsigned int /*bufferSize*/) override {
            const unsigned int available =
                parent_->frameCount - std::min(offset_, parent_->frameCount);
            const unsigned int count = std::min(samplesToRead, available);
            std::fill(buffer, buffer + count, kLevel);
            offset_ += count;
            return count;
        }

        bool hasEnded() override { return offset_ >= parent_->frameCount; }

        SoLoud::result seek(SoLoud::time seconds, float* /*scratch*/,
                            unsigned int /*scratchSize*/) override {
            offset_ = std::min(
                static_cast<unsigned int>(std::floor(seconds * kSampleRate + 0.5)),
                parent_->frameCount);
            mStreamPosition = static_cast<float>(offset_) / kSampleRate;
            return SoLoud::SO_NO_ERROR;
        }

        SoLoud::result rewind() override {
            offset_ = 0;
            mStreamPosition = 0;
            return SoLoud::SO_NO_ERROR;
        }

    private:
        ConstantSource* parent_;
        unsigned int offset_ = 0;
    };

    explicit ConstantSource(unsigned int frameCount) : frameCount(frameCount) {
        mBaseSamplerate = kSampleRate;
        mChannels = 1;
    }

    SoLoud::AudioSourceInstance* createInstance() override {
        return new Instance(this);
    }

    unsigned int frameCount;
};

// The first [frames] output frames of a voice that loops [loopStart] to
// [loopEnd] (0 for the source's end) of a source [sourceFrames] long, with
// [fadeSeconds] of loop fade. With [splitAfter], [atSplit] changes the voice
// after that many output frames.
std::vector<float> render(
    unsigned int sourceFrames, unsigned int loopStart, unsigned int loopEnd,
    double fadeSeconds, unsigned int frames, unsigned int splitAfter = 0,
    const std::function<void(SoLoud::Soloud&, SoLoud::handle)>& atSplit = {}) {
    // Declared first, so that it outlives the source, which stops its
    // voices in its destructor.
    SoLoud::Soloud engine;
    ConstantSource source(sourceFrames);
    EXPECT(engine.init(0, SoLoud::Soloud::NULLDRIVER, kSampleRate, 512, 1) ==
               SoLoud::SO_NO_ERROR,
           "null backend initialization failed");
    engine.setMainResampler(SoLoud::Soloud::RESAMPLER_POINT);
    const SoLoud::handle handle = engine.play(source, 1.0f, 0.0f, true);
    engine.setLoopPoint(handle, static_cast<double>(loopStart) / kSampleRate);
    if (loopEnd > 0) {
        engine.setLoopEndPoint(handle, static_cast<double>(loopEnd) / kSampleRate);
    }
    engine.setLooping(handle, true);
    engine.setLoopFadeTime(handle, fadeSeconds);
    engine.setPause(handle, false);
    std::vector<float> output(frames, 0.0f);
    if (splitAfter > 0) {
        engine.mix(output.data(), splitAfter);
        atSplit(engine, handle);
    }
    engine.mix(output.data() + splitAfter, frames - splitAfter);
    engine.deinit();
    return output;
}

// The gain of each output frame of [faded] against the same render [plain].
std::vector<float> gains(const std::vector<float>& faded,
                         const std::vector<float>& plain) {
    std::vector<float> result(faded.size());
    for (size_t i = 0; i < faded.size(); ++i) {
        result[i] = plain[i] == 0 ? 0 : faded[i] / plain[i];
    }
    return result;
}

bool isNear(float actual, float expected) {
    return std::fabs(actual - expected) < 1e-4f;
}

void testFadesOutBeforeAndInAfterEachWrap() {
    std::printf("Test: fades out before and in after each wrap\n");
    // Loops 100..300 of 400 frames, with 5 frames of fade: the output wraps
    // after frames 300 and 500.
    const auto plain = render(400, 100, 300, 0, 900);
    const auto gain = gains(render(400, 100, 300, 0.005, 900), plain);

    for (unsigned int wrap : {300u, 500u, 700u}) {
        for (unsigned int i = 0; i < 5; ++i) {
            const float out = (5.0f - i) / 6.0f;
            const float in = (i + 1.0f) / 6.0f;
            EXPECT(isNear(gain[wrap - 5 + i], out),
                   "frame %u before the wrap at %u: gain %f, expected %f", i,
                   wrap, gain[wrap - 5 + i], out);
            EXPECT(isNear(gain[wrap + i], in),
                   "frame %u after the wrap at %u: gain %f, expected %f", i,
                   wrap, gain[wrap + i], in);
        }
        EXPECT(isNear(gain[wrap - 6], 1) && isNear(gain[wrap + 5], 1),
               "the fades at %u take 5 frames each", wrap);
    }
}

void testReachingTheRegionFromBeforeDoesNotFadeIn() {
    std::printf("Test: playing into the region from before it does not fade\n");
    const auto plain = render(400, 100, 300, 0, 300);
    const auto gain = gains(render(400, 100, 300, 0.005, 300), plain);

    for (unsigned int frame = 0; frame < 295; ++frame) {
        EXPECT(isNear(gain[frame], 1), "frame %u: gain %f before the first wrap",
               frame, gain[frame]);
    }
}

void testSeekingBeforeTheRegionAfterAWrapDoesNotFadeIn() {
    std::printf("Test: after a wrap, playing into the region from a seek "
                "before it does not fade\n");
    // Loops 1000..3000 of 4000 frames, with 100 frames of fade. The output
    // wraps at frame 3000; at 3500 the voice seeks to source frame 200, and
    // plays through the loop point again without a wrap.
    const auto seek = [](SoLoud::Soloud& engine, SoLoud::handle handle) {
        engine.seek(handle, 0.2);
    };
    const auto plain = render(4000, 1000, 3000, 0, 6000, 3500, seek);
    const auto gain = gains(render(4000, 1000, 3000, 0.1, 6000, 3500, seek), plain);

    // The fade in after the wrap spans two blocks of source frames.
    for (unsigned int i = 0; i < 100; ++i) {
        const float in = (i + 1.0f) / 101.0f;
        EXPECT(isNear(gain[3000 + i], in),
               "frame %u after the wrap at 3000: gain %f, expected %f", i,
               gain[3000 + i], in);
    }
    // The next fade out starts 1900 source frames after the loop point,
    // which is past the end of this render.
    for (unsigned int frame = 3500; frame < 6000; ++frame) {
        EXPECT(isNear(gain[frame], 1), "frame %u: gain %f after the seek", frame,
               gain[frame]);
    }
}

void testLoopEndPastTheSourceEndDoesNotFade() {
    std::printf("Test: a loop end point past the source's end does not fade\n");
    // The voice wraps at the source's end (300), which has no fade out, so
    // nothing fades in after it either.
    const auto plain = render(300, 100, 400, 0, 900);
    const auto gain = gains(render(300, 100, 400, 0.005, 900), plain);

    for (unsigned int frame = 0; frame < 900; ++frame) {
        EXPECT(isNear(gain[frame], 1), "frame %u: gain %f", frame, gain[frame]);
    }
}

void testLoopingTurnedOffInsideTheFadeOutFinishesIt() {
    std::printf("Test: looping turned off inside the fade out lets it finish, "
                "and the voice fades back in\n");
    // Loops 100..1600 of 4000 frames, with 100 frames of fade. At output
    // frame 1520 the fade out runs (it began at 1500) and the source frames
    // from 1536 on are still to read, when looping is turned off: the voice
    // plays on past the loop end at 1600 instead of wrapping.
    unsigned int loopCount = 99;
    const auto stopLooping = [&](SoLoud::Soloud& engine, SoLoud::handle handle) {
        engine.setLooping(handle, false);
        loopCount = engine.getLoopCount(handle);
    };
    const auto plain = render(4000, 100, 1600, 0, 2500, 1520, stopLooping);
    const auto gain =
        gains(render(4000, 100, 1600, 0.1, 2500, 1520, stopLooping), plain);

    EXPECT(loopCount == 0, "the voice did not wrap before: %u", loopCount);
    for (unsigned int i = 0; i < 100; ++i) {
        const float out = (100.0f - i) / 101.0f;
        const float in = (i + 1.0f) / 101.0f;
        EXPECT(isNear(gain[1500 + i], out),
               "frame %u of the fade out: gain %f, expected %f", i,
               gain[1500 + i], out);
        EXPECT(isNear(gain[1600 + i], in),
               "frame %u after the loop end: gain %f, expected %f", i,
               gain[1600 + i], in);
    }
    for (unsigned int frame = 1700; frame < 2500; ++frame) {
        EXPECT(isNear(gain[frame], 1), "frame %u: gain %f after the fades", frame,
               gain[frame]);
    }
}

void testFadeTimeSetToZeroInsideTheFadeOutFinishesIt() {
    std::printf("Test: a fade time set to zero inside the fade out lets it "
                "finish, with its fade in\n");
    // As above, but the voice keeps looping: it wraps at 1600 and fades in.
    const auto noFade = [](SoLoud::Soloud& engine, SoLoud::handle handle) {
        engine.setLoopFadeTime(handle, 0);
    };
    const auto plain = render(4000, 100, 1600, 0, 3400, 1520, noFade);
    const auto gain = gains(render(4000, 100, 1600, 0.1, 3400, 1520, noFade), plain);

    for (unsigned int i = 0; i < 100; ++i) {
        const float out = (100.0f - i) / 101.0f;
        const float in = (i + 1.0f) / 101.0f;
        EXPECT(isNear(gain[1500 + i], out),
               "frame %u of the fade out: gain %f, expected %f", i,
               gain[1500 + i], out);
        EXPECT(isNear(gain[1600 + i], in),
               "frame %u after the wrap: gain %f, expected %f", i,
               gain[1600 + i], in);
    }
    // The next wrap, at 3100, has no fade.
    for (unsigned int frame = 1700; frame < 3400; ++frame) {
        EXPECT(isNear(gain[frame], 1), "frame %u: gain %f after the fades", frame,
               gain[frame]);
    }
}

void testWithoutFadeTheWrapStaysExact() {
    std::printf("Test: without a fade time the wrap stays sample-exact\n");
    const auto output = render(400, 100, 300, 0, 900);

    // The engine scales its output as a whole, so every frame matches the
    // first one rather than kLevel.
    EXPECT(output[0] > 0, "the voice sounds: %f", output[0]);
    for (unsigned int frame = 0; frame < 900; ++frame) {
        EXPECT(isNear(output[frame], output[0]), "frame %u: %f, not %f", frame,
               output[frame], output[0]);
    }
}

void testLoopingAtTheSourceEndDoesNotFade() {
    std::printf("Test: a loop without an end point does not fade\n");
    const auto plain = render(300, 100, 0, 0, 900);
    const auto gain = gains(render(300, 100, 0, 0.005, 900), plain);

    for (unsigned int frame = 0; frame < 900; ++frame) {
        EXPECT(isNear(gain[frame], 1), "frame %u: gain %f", frame, gain[frame]);
    }
}

void testFadesTakeAQuarterOfAShortRegionAtMost() {
    std::printf("Test: each fade takes a quarter of a short region at most\n");
    // A region of 20 frames with 50 frames of fade fades over 5 frames.
    const auto plain = render(100, 10, 30, 0, 200);
    const auto gain = gains(render(100, 10, 30, 0.05, 200), plain);

    EXPECT(isNear(gain[25], 5.0f / 6.0f) && isNear(gain[29], 1.0f / 6.0f),
           "the fade out takes the last 5 frames: %f, %f", gain[25], gain[29]);
    EXPECT(isNear(gain[24], 1), "frame 24 is not faded: %f", gain[24]);
}

void testGetterReadsTheFadeTime() {
    std::printf("Test: the getter reads the fade time, negative as zero\n");
    SoLoud::Soloud engine;
    ConstantSource source(100);
    engine.init(0, SoLoud::Soloud::NULLDRIVER, kSampleRate, 512, 1);
    const SoLoud::handle handle = engine.play(source, 1.0f, 0.0f, true);

    EXPECT(engine.getLoopFadeTime(handle) == 0, "a voice has no fade by default");
    engine.setLoopFadeTime(handle, 0.005);
    EXPECT(isNear(static_cast<float>(engine.getLoopFadeTime(handle)), 0.005f),
           "the getter reads 0.005, not %f", engine.getLoopFadeTime(handle));
    engine.setLoopFadeTime(handle, -1);
    EXPECT(engine.getLoopFadeTime(handle) == 0, "a negative fade time is zero");
    engine.deinit();
}

} // namespace

int main() {
    testFadesOutBeforeAndInAfterEachWrap();
    testReachingTheRegionFromBeforeDoesNotFadeIn();
    testSeekingBeforeTheRegionAfterAWrapDoesNotFadeIn();
    testLoopEndPastTheSourceEndDoesNotFade();
    testLoopingTurnedOffInsideTheFadeOutFinishesIt();
    testFadeTimeSetToZeroInsideTheFadeOutFinishesIt();
    testWithoutFadeTheWrapStaysExact();
    testLoopingAtTheSourceEndDoesNotFade();
    testFadesTakeAQuarterOfAShortRegionAtMost();
    testGetterReadsTheFadeTime();
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
