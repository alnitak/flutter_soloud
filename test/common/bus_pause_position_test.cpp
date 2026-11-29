// Standalone native tests for the position of a voice that plays through a
// paused mixing bus (a flutter_soloud local patch in soloud.cpp).
//
// A paused bus does not mix the voices routed through it: their audio holds
// and goes on from the same place when the bus resumes. Their position
// (Soloud::getStreamPosition) used to keep advancing meanwhile, because the
// voices themselves are not paused, so after a pause it was ahead of what
// was heard by the length of the pause.
//
// The position now holds while a bus up the chain is paused, at any depth,
// and advances again when it resumes. Voices on other buses, and on the
// engine itself, are not affected.
//
// The engine runs on SoLoud's null driver and is mixed by hand.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/bus_pause_position_test.sh

#include "soloud.h"
#include "soloud_bus.h"
#include "soloud_wav.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

constexpr unsigned int kSampleRate = 44100;
constexpr unsigned int kBlockFrames = 512;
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

/// A SoLoud engine on the null driver, mixed by hand. Declare it before any
/// source or bus: those stop themselves through it when destroyed.
struct Engine {
    SoLoud::Soloud soloud;
    std::vector<float> out = std::vector<float>(kBlockFrames * kChannels);

    Engine() {
        const SoLoud::result r = soloud.init(
            0, SoLoud::Soloud::NULLDRIVER, kSampleRate, kBlockFrames,
            kChannels);
        EXPECT(r == SoLoud::SO_NO_ERROR, "init failed: %d", r);
    }
    ~Engine() { soloud.deinit(); }

    /// Mixes [blocks] blocks and returns the peak of the last one.
    float mix(int blocks) {
        for (int i = 0; i < blocks; i++) soloud.mix(out.data(), kBlockFrames);
        float peak = 0.0f;
        for (float sample : out)
            peak = std::fabs(sample) > peak ? std::fabs(sample) : peak;
        return peak;
    }

    double position(SoLoud::handle voice) {
        return soloud.getStreamPosition(voice);
    }
};

/// Ten seconds of a ramp, so that the level tells where the playback is.
void loadRamp(SoLoud::Wav& wav) {
    const unsigned int frames = kSampleRate * 10;
    std::vector<float> data(frames);
    for (unsigned int i = 0; i < frames; i++)
        data[i] = 0.1f + 0.8f * (float)i / (float)frames;
    const SoLoud::result r = wav.loadRawWave(
        data.data(), frames, (float)kSampleRate, 1, true, false);
    EXPECT(r == SoLoud::SO_NO_ERROR, "loadRawWave failed: %d", r);
}

/// The seconds a block lasts.
constexpr double kBlock = (double)kBlockFrames / kSampleRate;

// The position of a voice holds while its bus is paused, and goes on from
// there when the bus resumes, as its audio does.
void testPositionHoldsWhileTheBusIsPaused()
{
    Engine engine;
    SoLoud::Bus bus;
    SoLoud::Wav ramp;
    loadRamp(ramp);
    const SoLoud::handle busVoice = engine.soloud.play(bus);
    const SoLoud::handle voice = bus.play(ramp);
    EXPECT(voice != 0, "play failed");

    engine.mix(20);
    const double before = engine.position(voice);
    EXPECT(std::fabs(before - 20 * kBlock) < 2 * kBlock,
           "position after 20 blocks: %f", before);

    engine.soloud.setPause(busVoice, true);
    const float held = engine.mix(100);
    EXPECT(held < 1e-6f, "sound from a paused bus: %f", held);
    EXPECT(std::fabs(engine.position(voice) - before) < 1e-9,
           "the position moved by %f s while the bus was paused",
           engine.position(voice) - before);
    // The voice is not paused itself, and still alive.
    EXPECT(!engine.soloud.getPause(voice), "the voice reads as paused");
    EXPECT(engine.soloud.isValidVoiceHandle(voice), "the voice ended");

    engine.soloud.setPause(busVoice, false);
    engine.mix(10);
    const double after = engine.position(voice);
    EXPECT(std::fabs(after - (before + 10 * kBlock)) < 2 * kBlock,
           "position after resuming: %f, expected about %f", after,
           before + 10 * kBlock);
}

// A bus inside a paused bus is held too, with the voices under it; its own
// pause flag is not set.
void testANestedBusIsHeldByItsParent()
{
    Engine engine;
    SoLoud::Bus outer;
    SoLoud::Bus inner;
    SoLoud::Wav ramp;
    loadRamp(ramp);
    const SoLoud::handle outerVoice = engine.soloud.play(outer);
    const SoLoud::handle innerVoice = outer.play(inner);
    const SoLoud::handle voice = inner.play(ramp);
    EXPECT(innerVoice != 0 && voice != 0, "play failed");

    engine.mix(20);
    const double before = engine.position(voice);
    EXPECT(before > 10 * kBlock, "the voice did not play: %f", before);

    engine.soloud.setPause(outerVoice, true);
    engine.mix(100);
    EXPECT(std::fabs(engine.position(voice) - before) < 1e-9,
           "the position moved by %f s under a paused outer bus",
           engine.position(voice) - before);

    engine.soloud.setPause(outerVoice, false);
    engine.mix(10);
    EXPECT(engine.position(voice) > before + 5 * kBlock,
           "the position did not go on: %f", engine.position(voice));

    // The inner bus alone.
    const double mid = engine.position(voice);
    engine.soloud.setPause(innerVoice, true);
    engine.mix(50);
    EXPECT(std::fabs(engine.position(voice) - mid) < 1e-9,
           "the position moved by %f s under a paused inner bus",
           engine.position(voice) - mid);
}

// Pausing a bus leaves the voices of another bus, and those played on the
// engine itself, alone.
void testOtherVoicesAdvance()
{
    Engine engine;
    SoLoud::Bus paused;
    SoLoud::Bus playing;
    SoLoud::Wav ramp;
    loadRamp(ramp);
    const SoLoud::handle pausedVoice = engine.soloud.play(paused);
    engine.soloud.play(playing);
    const SoLoud::handle held = paused.play(ramp);
    const SoLoud::handle onBus = playing.play(ramp);
    const SoLoud::handle onEngine = engine.soloud.play(ramp);

    engine.soloud.setPause(pausedVoice, true);
    engine.mix(40);
    EXPECT(engine.position(held) < 1e-9, "the held voice moved: %f",
           engine.position(held));
    EXPECT(std::fabs(engine.position(onBus) - 40 * kBlock) < 2 * kBlock,
           "a voice on another bus is at %f", engine.position(onBus));
    EXPECT(std::fabs(engine.position(onEngine) - 40 * kBlock) < 2 * kBlock,
           "a voice on the engine is at %f", engine.position(onEngine));
}

// What is heard after the pause is what the position says: the ramp goes on
// from the level it had, not from further on.
void testThePositionMatchesWhatIsHeard()
{
    Engine engine;
    SoLoud::Bus bus;
    SoLoud::Wav ramp;
    loadRamp(ramp);
    const SoLoud::handle busVoice = engine.soloud.play(bus);
    const SoLoud::handle voice = bus.play(ramp, 1.0f, 0.0f);
    const float before = engine.mix(40);

    engine.soloud.setPause(busVoice, true);
    engine.mix(400);  // more than five seconds
    engine.soloud.setPause(busVoice, false);
    const float after = engine.mix(2);

    // Two blocks on, the ramp is barely higher; five seconds on it would be
    // about 0.4 higher.
    EXPECT(after >= before && after - before < 0.02f,
           "the level went from %f to %f over the pause", before, after);
    // And the position is where the playback is: 42 blocks in.
    EXPECT(std::fabs(engine.position(voice) - 42 * kBlock) < 2 * kBlock,
           "position %f after 42 mixed blocks", engine.position(voice));
}

}  // namespace

int main()
{
    testPositionHoldsWhileTheBusIsPaused();
    testANestedBusIsHeldByItsParent();
    testOtherVoicesAdvance();
    testThePositionMatchesWhatIsHeard();

    if (gFailures == 0) {
        std::printf("bus_pause_position_test: all %d assertions passed\n",
                    gAssertions);
        return 0;
    }
    std::fprintf(stderr,
                 "bus_pause_position_test: %d of %d assertions FAILED\n",
                 gFailures, gAssertions);
    return 1;
}
