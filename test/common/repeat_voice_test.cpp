// Standalone native tests for the repeating voice: playClocked(),
// playScheduled() and their 3d versions with aRepeatEvery, which make one
// voice start the sound again at a fixed period until it is stopped, and
// stopRepeating(), which lets the passes that sound finish.
//
// A pass starts on its exact frame whatever the size of the mix blocks, the
// passes still sounding are not cut, and the voice stays re-mixable, so it
// does not switch off the retroactive starts of the render-ahead ring.
//
// Null backend, no audio hardware: the tests mix by hand.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/repeat_voice_test.sh

#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"
#include "soloud_wav.h"

#include <cmath>
#include <cstdio>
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

double seconds(double frames) { return frames / kSampleRate; }

// A mono click: one frame at `level`, then silence up to `frames`.
void loadClick(SoLoud::Wav& wav, unsigned int frames, float level = 1.0f) {
    std::vector<float> data(frames, 0.0f);
    data[0] = level;
    const SoLoud::result r = wav.loadRawWave(
        data.data(), frames, static_cast<float>(kSampleRate), 1, true, false);
    EXPECT(r == SoLoud::SO_NO_ERROR, "loadRawWave failed: %d", r);
}

// A mono constant level lasting `frames`.
void loadLevel(SoLoud::Wav& wav, unsigned int frames, float level) {
    std::vector<float> data(frames, level);
    const SoLoud::result r = wav.loadRawWave(
        data.data(), frames, static_cast<float>(kSampleRate), 1, true, false);
    EXPECT(r == SoLoud::SO_NO_ERROR, "loadRawWave failed: %d", r);
}

// A source that is not a Wav, so it cannot repeat.
class ToneInstance final : public SoLoud::AudioSourceInstance {
public:
    unsigned int getAudio(float* buffer, unsigned int samplesToRead,
                          unsigned int bufferSize) override {
        for (unsigned int ch = 0; ch < mChannels; ++ch)
            for (unsigned int i = 0; i < samplesToRead; ++i)
                buffer[ch * bufferSize + i] = 0.25f;
        return samplesToRead;
    }
    bool hasEnded() override { return false; }
};

class ToneSource final : public SoLoud::AudioSource {
public:
    ToneSource() {
        mBaseSamplerate = static_cast<float>(kSampleRate);
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance* createInstance() override {
        return new ToneInstance();
    }
};

// An engine without the render-ahead ring, mixed in blocks of a given size.
struct Engine {
    Engine() {
        const SoLoud::result result =
            soloud.init(SoLoud::Soloud::CLIP_ROUNDOFF,
                        SoLoud::Soloud::NULLDRIVER, kSampleRate, kQuantum, 2);
        EXPECT(result == SoLoud::SO_NO_ERROR, "init failed: %d", result);
    }

    ~Engine() { soloud.deinit(); }

    // Mixes `frames` frames in blocks of `block` and returns the left channel.
    std::vector<float> mix(unsigned int frames, unsigned int block = 256) {
        std::vector<float> left;
        left.reserve(frames);
        std::vector<float> out(block * 2);
        for (unsigned int done = 0; done < frames;) {
            const unsigned int n = frames - done < block ? frames - done : block;
            soloud.mix(out.data(), n);
            for (unsigned int i = 0; i < n; ++i)
                left.push_back(out[i * 2]);
            done += n;
        }
        return left;
    }

    SoLoud::Soloud soloud;
};

// An engine with the render-ahead ring, driven as the device would.
struct RingEngine {
    RingEngine() {
        soloud.setRenderAheadConfig(kDevicePeriod, kRenderAhead);
        const SoLoud::result result =
            soloud.init(SoLoud::Soloud::CLIP_ROUNDOFF,
                        SoLoud::Soloud::NULLDRIVER, kSampleRate, kQuantum, 2);
        EXPECT(result == SoLoud::SO_NO_ERROR, "init failed: %d", result);
        EXPECT(soloud.isRenderAheadEnabled(), "ring must be enabled");
    }

    ~RingEngine() { soloud.deinit(); }

    // Reads `frames` frames as the device does, a period at a time, topping
    // the ring up first, and appends the left channel to `left`.
    void read(std::vector<float>& left, unsigned int frames) {
        std::vector<float> out(kDevicePeriod * 2);
        for (unsigned int done = 0; done < frames;) {
            const unsigned int n =
                frames - done < kDevicePeriod ? frames - done : kDevicePeriod;
            soloud.renderRingTopUp_internal();
            soloud.mRenderRing.read(out.data(), n);
            for (unsigned int i = 0; i < n; ++i)
                left.push_back(out[i * 2]);
            done += n;
        }
    }

    SoLoud::Soloud soloud;
};

// The frames at which a click starts: a sample above `threshold` right after
// one below it.
std::vector<long long> onsets(const std::vector<float>& left,
                              float threshold = 0.2f) {
    std::vector<long long> found;
    bool above = false;
    for (size_t i = 0; i < left.size(); ++i) {
        const bool now = std::fabs(left[i]) > threshold;
        if (now && !above)
            found.push_back((long long)i);
        above = now;
    }
    return found;
}

// Whether `found` holds a click every `periodFrames` (a fractional number of
// frames) from its first one, each within `slack` frames of its ideal frame.
void expectGrid(const std::vector<long long>& found, double periodFrames,
                size_t atLeast, long long slack, const char* what) {
    EXPECT(found.size() >= atLeast, "%s: %zu clicks, expected at least %zu",
           what, found.size(), atLeast);
    if (found.empty())
        return;
    long long worst = 0;
    for (size_t k = 0; k < found.size(); ++k) {
        const long long ideal =
            found[0] + (long long)std::floor((double)k * periodFrames + 0.5);
        const long long error = std::llabs(found[k] - ideal);
        if (error > worst)
            worst = error;
    }
    EXPECT(worst <= slack, "%s: a click is %lld frames off its time", what,
           worst);
}

// ---- Tests ----------------------------------------------------------------

// The passes start a whole period apart, to the frame, whatever the size of
// the mix blocks, and the cadence does not drift.
void testPassesStartOnTheirFrames()
{
    for (unsigned int block : {64u, 256u, 1000u, 1024u}) {
        Engine engine;
        SoLoud::Wav click;
        loadClick(click, 100);
        const SoLoud::handle h = engine.soloud.playScheduled(
            0, click, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1,
            seconds(1000));
        EXPECT(h != 0, "playScheduled failed");
        const std::vector<long long> found = onsets(engine.mix(200000, block));
        expectGrid(found, 1000, 199, 0, "period of 1000 frames");
        EXPECT(engine.soloud.isValidVoiceHandle(h),
               "the repeating voice ended by itself");
    }
}

// A period that is not a whole number of frames keeps its long-term cadence:
// each pass starts on the frame nearest to its ideal time.
void testFractionalPeriodDoesNotDrift()
{
    Engine engine;
    SoLoud::Wav click;
    loadClick(click, 50);
    const double period = 441.37;
    const SoLoud::handle h = engine.soloud.playScheduled(
        0, click, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1,
        seconds(period));
    EXPECT(h != 0, "playScheduled failed");
    const std::vector<long long> found = onsets(engine.mix(900000));
    expectGrid(found, period, 2000, 0, "period of 441.37 frames");
}

// A new pass does not cut the ones still sounding: they add up.
void testPassesOverlap()
{
    Engine engine;
    SoLoud::Wav level;
    loadLevel(level, 3000, 0.1f);
    const SoLoud::handle h = engine.soloud.playScheduled(
        0, level, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1,
        seconds(1000));
    EXPECT(h != 0, "playScheduled failed");
    const std::vector<float> left = engine.mix(12000);
    const float one = left[500];
    EXPECT(one > 0.01f, "the first pass is silent: %f", one);
    EXPECT(std::fabs(left[1500] - 2 * one) < 0.02f * one,
           "two passes: %f, expected %f", left[1500], 2 * one);
    EXPECT(std::fabs(left[2500] - 3 * one) < 0.02f * one,
           "three passes: %f, expected %f", left[2500], 3 * one);
    // From then on a pass ends as another starts.
    for (unsigned int at : {3500u, 5500u, 8500u, 11500u})
        EXPECT(std::fabs(left[at] - 3 * one) < 0.02f * one,
               "steady state at %u: %f, expected %f", at, left[at], 3 * one);
}

// The play speed set with the call does not change the cadence: the period
// is in output time. A later change of speed scales it with the pitch.
void testThePeriodIsInOutputTime()
{
    Engine engine;
    SoLoud::Wav click;
    // Long enough to read as one click at any of the speeds below.
    std::vector<float> data(64, 0.0f);
    for (unsigned int i = 0; i < 8; ++i)
        data[i] = 1.0f;
    click.loadRawWave(data.data(), 64, static_cast<float>(kSampleRate), 1,
                      true, false);

    const SoLoud::handle h = engine.soloud.playScheduled(
        0, click, 1.0f, 0.0f, 0, 2.0f, false, 0.0, 0.0, -1, -1,
        seconds(1000));
    EXPECT(h != 0, "playScheduled failed");
    expectGrid(onsets(engine.mix(100000)), 1000, 99, 1,
               "speed 2 set with the call");

    engine.soloud.setRelativePlaySpeed(h, 1.0f);
    engine.mix(4000);  // let the speed change settle
    expectGrid(onsets(engine.mix(100000)), 2000, 49, 1,
               "speed halved while repeating");
}

// Stopping the voice ends every pass.
void testStopEndsTheRepetition()
{
    Engine engine;
    SoLoud::Wav level;
    loadLevel(level, 3000, 0.1f);
    const SoLoud::handle h = engine.soloud.playScheduled(
        0, level, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1,
        seconds(1000));
    engine.mix(8000);
    EXPECT(engine.soloud.isValidVoiceHandle(h), "the voice ended by itself");
    engine.soloud.stop(h);
    EXPECT(!engine.soloud.isValidVoiceHandle(h), "stop left the voice alive");
    engine.mix(2048);  // the tail of the stop
    const std::vector<float> left = engine.mix(8000);
    float peak = 0;
    for (float sample : left)
        peak = std::fabs(sample) > peak ? std::fabs(sample) : peak;
    EXPECT(peak < 1e-4f, "sound after the stop: %f", peak);
}

// stopRepeating() starts no further pass and lets the ones that sound play
// to their end, where stop() cuts them; the voice then ends by itself.
void testStopRepeatingLetsThePassesFinish()
{
    Engine engine;
    SoLoud::Wav level;
    loadLevel(level, 3000, 0.1f);
    const SoLoud::handle h = engine.soloud.playScheduled(
        0, level, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1,
        seconds(1000));
    // Mixed in whole blocks, so the voice has read exactly 10240 frames:
    // the passes from frames 8000, 9000 and 10000 sound.
    std::vector<float> left = engine.mix(10240, 1024);
    const float one = left[500];
    EXPECT(std::fabs(left[10200] - 3 * one) < 0.02f * one,
           "three passes before the call: %f", left[10200]);

    engine.soloud.stopRepeating(h);
    EXPECT(engine.soloud.isValidVoiceHandle(h),
           "stopRepeating cut the passes that sound");
    left = engine.mix(8192, 1024);  // from frame 10240
    // The pass of frame 8000 ends at 11000, that of 9000 at 12000, that of
    // 10000 at 13000, and no pass starts at 11000 or later.
    EXPECT(std::fabs(left[500] - 3 * one) < 0.02f * one,
           "at 10740: %f, expected three passes", left[500]);
    EXPECT(std::fabs(left[1200] - 2 * one) < 0.02f * one,
           "at 11440: %f, expected two passes", left[1200]);
    EXPECT(std::fabs(left[2200] - 1 * one) < 0.02f * one,
           "at 12440: %f, expected one pass", left[2200]);
    float peak = 0;
    for (size_t i = 2800; i < left.size(); ++i)
        peak = std::fabs(left[i]) > peak ? std::fabs(left[i]) : peak;
    EXPECT(peak < 1e-4f, "sound after the last pass: %f", peak);
    EXPECT(!engine.soloud.isValidVoiceHandle(h),
           "the voice did not end with its last pass");
    EXPECT(engine.soloud.getVoiceCount() == 0, "a voice is left: %u",
           engine.soloud.getVoiceCount());
}

// stopRepeating() before the first pass ends the voice without a sound, a
// second call changes nothing, and a voice that does not repeat is left
// alone.
void testStopRepeatingEdges()
{
    {
        Engine engine;
        SoLoud::Wav click;
        loadClick(click, 100);
        const SoLoud::handle h = engine.soloud.playScheduled(
            seconds(20000), click, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1,
            -1, seconds(1000));
        engine.mix(4096);
        engine.soloud.stopRepeating(h);
        const std::vector<float> left = engine.mix(60000);
        EXPECT(onsets(left).empty(), "a pass started after stopRepeating");
        EXPECT(!engine.soloud.isValidVoiceHandle(h),
               "the voice did not end");
    }
    {
        Engine engine;
        SoLoud::Wav click;
        loadClick(click, 100);
        const SoLoud::handle h = engine.soloud.playScheduled(
            0, click, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1,
            seconds(1000));
        engine.mix(10240, 1024);  // the pass of frame 10000 sounds
        engine.soloud.stopRepeating(h);
        engine.mix(512);
        engine.soloud.stopRepeating(h);
        const std::vector<float> left = engine.mix(30000);
        EXPECT(onsets(left).empty(), "a pass started after stopRepeating");
        EXPECT(!engine.soloud.isValidVoiceHandle(h),
               "the voice did not end");
    }
    {
        Engine engine;
        SoLoud::Wav level;
        loadLevel(level, 30000, 0.1f);
        const SoLoud::handle h = engine.soloud.play(level);
        engine.mix(2048);
        engine.soloud.stopRepeating(h);
        engine.soloud.stopRepeating(0);
        engine.soloud.stopRepeating(0x0BAD0BAD);
        const std::vector<float> left = engine.mix(8192);
        EXPECT(std::fabs(left[8000]) > 0.01f,
               "stopRepeating touched a voice that does not repeat");
        EXPECT(engine.soloud.isValidVoiceHandle(h),
               "stopRepeating ended a voice that does not repeat");
    }
}

// With the render-ahead ring, a re-mix of the window after stopRepeating()
// does not bring the repetition back: the stop is a position on the
// timeline of the voice, which the rollback does not restore.
void testStopRepeatingThroughTheRing()
{
    RingEngine engine;
    SoLoud::Wav click;
    loadClick(click, 100);
    SoLoud::Wav quiet;
    loadClick(quiet, 100, 0.001f);

    std::vector<float> left;
    engine.read(left, 3000);
    const SoLoud::handle h = engine.soloud.playScheduled(
        engine.soloud.getPlayheadTime() + seconds(700), click, 1.0f, 0.0f, 0,
        1.0f, false, 0.0, 0.0, -1, -1, seconds(1000));
    engine.read(left, 20000);
    engine.soloud.stopRepeating(h);
    const size_t stopFrame = left.size();
    // Each start rolls the window back and mixes it again.
    for (int i = 0; i < 30; ++i) {
        engine.read(left, 700 + 37 * i);
        EXPECT(engine.soloud.play(quiet) != 0, "play failed");
    }
    engine.read(left, 20000);

    const std::vector<long long> found = onsets(left);
    expectGrid(found, 1000, 19, 0, "before stopRepeating");
    // What the ring had rendered when the call came still plays: at most the
    // ring depth and one mix quantum of passes.
    const long long last = found.empty() ? -1 : found.back();
    EXPECT(last < (long long)(stopFrame + kRenderAhead + kQuantum),
           "a pass started at frame %lld, after stopRepeating at %zu", last,
           stopFrame);
    EXPECT(!engine.soloud.isValidVoiceHandle(h), "the voice did not end");
}

// A repeating voice does not loop, and seeking moves it on the timeline of
// the repetition.
void testLoopingAndSeek()
{
    Engine engine;
    SoLoud::Wav click;
    loadClick(click, 100);
    const SoLoud::handle h = engine.soloud.playScheduled(
        0, click, 1.0f, 0.0f, 0, 1.0f, true, 0.0, 0.0, -1, -1,
        seconds(1000));
    EXPECT(h != 0, "playScheduled failed");
    EXPECT(!engine.soloud.getLooping(h), "the repeating voice loops");
    expectGrid(onsets(engine.mix(50000)), 1000, 49, 0, "looping asked");

    // 300 frames before the pass at 20 periods. As for any voice, the seek
    // is heard once the frames the voice has already read are played: up to
    // one block of 512, which here hold the click of the old position.
    EXPECT(engine.soloud.seek(h, seconds(20 * 1000 - 300)) ==
               SoLoud::SO_NO_ERROR,
           "seek failed");
    std::vector<long long> found = onsets(engine.mix(50000));
    if (!found.empty() && found[0] < 300)
        found.erase(found.begin());
    EXPECT(!found.empty() && found[0] >= 300 && found[0] <= 300 + 512,
           "first click after the seek at %lld, expected 300 to 812",
           found.empty() ? -1 : found[0]);
    expectGrid(found, 1000, 48, 0, "after the seek");
}

// What cannot repeat plays nothing and returns no handle.
void testRefusals()
{
    Engine engine;
    SoLoud::Wav level;
    loadLevel(level, 3000, 0.1f);
    ToneSource tone;
    SoLoud::Wav empty;

    EXPECT(tone.checkRepeat(0.1, 1.0f) == SoLoud::NOT_IMPLEMENTED,
           "a source that is not a Wav must not repeat");
    EXPECT(engine.soloud.playScheduled(0, tone, 1.0f, 0.0f, 0, 1.0f, false,
                                       0.0, 0.0, -1, -1, 0.1) == 0,
           "a source that is not a Wav repeated");
    EXPECT(empty.checkRepeat(0.1, 1.0f) == SoLoud::INVALID_PARAMETER,
           "a Wav with no data must not repeat");

    // Under one source frame.
    EXPECT(level.checkRepeat(seconds(0.5), 1.0f) == SoLoud::INVALID_PARAMETER,
           "a period under one frame was accepted");
    // More passes at once than SOLOUD_REPEAT_MAX_OVERLAP.
    const double tooOften = 3000.0 / (SOLOUD_REPEAT_MAX_OVERLAP + 1);
    EXPECT(level.checkRepeat(seconds(tooOften), 1.0f) ==
               SoLoud::INVALID_PARAMETER,
           "too many passes at once were accepted");
    EXPECT(level.checkRepeat(seconds(3000.0 / SOLOUD_REPEAT_MAX_OVERLAP), 1.0f) ==
               SoLoud::SO_NO_ERROR,
           "the most passes at once were refused");
    // The speed counts: twice as fast reads twice the frames per period.
    EXPECT(level.checkRepeat(seconds(tooOften), 2.0f) == SoLoud::SO_NO_ERROR,
           "the play speed was not counted");
    EXPECT(level.checkRepeat(std::nan(""), 1.0f) == SoLoud::INVALID_PARAMETER,
           "a NaN period was accepted");
    EXPECT(level.checkRepeat(1e300, 1.0f) == SoLoud::INVALID_PARAMETER,
           "an endless period was accepted");

    EXPECT(engine.soloud.playScheduled(0, level, 1.0f, 0.0f, 0, 1.0f, false,
                                       0.0, 0.0, -1, -1,
                                       seconds(tooOften)) == 0,
           "playScheduled accepted too many passes at once");
    EXPECT(engine.soloud.playClocked(0, level, 1.0f, 0.0f, 0, 1.0f, false, 0.0,
                                     0.0, -1, -1, seconds(tooOften)) == 0,
           "playClocked accepted too many passes at once");
    EXPECT(engine.soloud.play3dScheduled(0, level, 0, 0, 0, 0, 0, 0, 1.0f, 0,
                                         1.0f, false, 0.0, 0.0, -1, -1,
                                         seconds(tooOften)) == 0,
           "play3dScheduled accepted too many passes at once");
    EXPECT(engine.soloud.play3dClocked(0, level, 0, 0, 0, 0, 0, 0, 1.0f, 0,
                                       1.0f, false, 0.0, 0.0, -1, -1,
                                       seconds(tooOften)) == 0,
           "play3dClocked accepted too many passes at once");
    EXPECT(engine.soloud.getVoiceCount() == 0,
           "a refused call left a voice: %u", engine.soloud.getVoiceCount());
}

// The clocked, the 3d and the bus calls repeat as playScheduled does.
void testEveryPlayCallRepeats()
{
    {
        Engine engine;
        SoLoud::Wav click;
        loadClick(click, 100);
        EXPECT(engine.soloud.playClocked(0, click, 1.0f, 0.0f, 0, 1.0f, false,
                                         0.0, 0.0, -1, -1,
                                         seconds(1000)) != 0,
               "playClocked failed");
        expectGrid(onsets(engine.mix(60000)), 1000, 55, 0, "playClocked");
    }
    {
        Engine engine;
        SoLoud::Wav click;
        loadClick(click, 100);
        EXPECT(engine.soloud.play3dScheduled(0, click, 0, 0, 0, 0, 0, 0, 1.0f,
                                             0, 1.0f, false, 0.0, 0.0, -1, -1,
                                             seconds(1000)) != 0,
               "play3dScheduled failed");
        expectGrid(onsets(engine.mix(60000)), 1000, 59, 0, "play3dScheduled");
    }
    {
        Engine engine;
        SoLoud::Wav click;
        loadClick(click, 100);
        EXPECT(engine.soloud.play3dClocked(0, click, 0, 0, 0, 0, 0, 0, 1.0f, 0,
                                           1.0f, false, 0.0, 0.0, -1, -1,
                                           seconds(1000)) != 0,
               "play3dClocked failed");
        expectGrid(onsets(engine.mix(60000)), 1000, 55, 0, "play3dClocked");
    }
    {
        Engine engine;
        SoLoud::Bus bus;
        SoLoud::Wav click;
        loadClick(click, 100);
        engine.soloud.play(bus);
        EXPECT(bus.playScheduled(0, click, 1.0f, 0.0f, 1.0f, false, 0.0, 0.0,
                                 -1, -1, seconds(1000)) != 0,
               "Bus::playScheduled failed");
        expectGrid(onsets(engine.mix(60000)), 1000, 59, 0,
                   "Bus::playScheduled");
    }
}

// With the render-ahead ring the passes are on their frames too, the first
// one at its scheduled time inside the rendered window, and a re-mix of the
// window (another voice started while the repetition sounds) reproduces them:
// the repeating voice is restorable, so the ring keeps its retroactive
// starts.
void testRepeatsThroughTheRing()
{
    RingEngine engine;
    SoLoud::Wav click;
    loadClick(click, 100);
    SoLoud::Wav quiet;
    loadClick(quiet, 100, 0.001f);

    std::vector<float> left;
    engine.read(left, 3000);

    // The playhead is at frame 3000; start 700 frames later, inside the
    // window that is already rendered.
    const double playhead = engine.soloud.getPlayheadTime();
    const SoLoud::handle h = engine.soloud.playScheduled(
        playhead + seconds(700), click, 1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0,
        -1, -1, seconds(1000));
    EXPECT(h != 0, "playScheduled failed");

    // Start a voice every so often: each start rolls the window back and
    // mixes it again, over passes of the repetition.
    for (int i = 0; i < 40; ++i) {
        engine.read(left, 1500 + 37 * i);
        EXPECT(engine.soloud.play(quiet) != 0, "play failed");
    }
    engine.read(left, 20000);

    const std::vector<long long> found = onsets(left);
    EXPECT(!found.empty() && found[0] >= 3699 && found[0] <= 3701,
           "first pass at frame %lld, expected 3700",
           found.empty() ? -1 : found[0]);
    expectGrid(found, 1000, 100, 0, "through the ring");
    EXPECT(engine.soloud.isValidVoiceHandle(h),
           "the repeating voice ended by itself");

    engine.soloud.stop(h);
    left.clear();
    engine.read(left, 2 * kRenderAhead);  // what was rendered, and the tail
    left.clear();
    engine.read(left, 20000);
    EXPECT(onsets(left).empty(), "passes after the stop");
}

// The 3d call repeats through the ring as well.
void test3dRepeatsThroughTheRing()
{
    RingEngine engine;
    SoLoud::Wav click;
    loadClick(click, 100);

    std::vector<float> left;
    engine.read(left, 3000);
    const double playhead = engine.soloud.getPlayheadTime();
    const SoLoud::handle h = engine.soloud.play3dScheduled(
        playhead + seconds(700), click, 0, 0, 0, 0, 0, 0, 1.0f, 0, 1.0f,
        false, 0.0, 0.0, -1, -1, seconds(1000));
    EXPECT(h != 0, "play3dScheduled failed");
    engine.read(left, 60000);
    const std::vector<long long> found = onsets(left);
    EXPECT(!found.empty() && found[0] >= 3699 && found[0] <= 3701,
           "first pass at frame %lld, expected 3700",
           found.empty() ? -1 : found[0]);
    expectGrid(found, 1000, 55, 0, "3d through the ring");
}

}  // namespace

int main()
{
    testPassesStartOnTheirFrames();
    testFractionalPeriodDoesNotDrift();
    testPassesOverlap();
    testThePeriodIsInOutputTime();
    testStopEndsTheRepetition();
    testStopRepeatingLetsThePassesFinish();
    testStopRepeatingEdges();
    testStopRepeatingThroughTheRing();
    testLoopingAndSeek();
    testRefusals();
    testEveryPlayCallRepeats();
    testRepeatsThroughTheRing();
    test3dRepeatsThroughTheRing();

    if (gFailures == 0) {
        std::printf("repeat_voice_test: all %d assertions passed\n",
                    gAssertions);
        return 0;
    }
    std::fprintf(stderr, "repeat_voice_test: %d of %d assertions FAILED\n",
                 gFailures, gAssertions);
    return 1;
}
