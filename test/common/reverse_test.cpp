// Tests the voices that play backwards (Soloud::setReverse(), negative play
// speeds, plays with a negative scale) on a Wav, the source that keeps its
// sound decoded in memory.
//
// Three properties cover most of it:
//
// - Mirror: a sound played backwards from its end is, bit for bit, the sound
//   with its frames in the other order played forwards, at any speed, with any
//   resampler, through a filter or a bus, with a loop region and its fade.
// - Rewind: a voice that turns plays again, in the other order, what it has
//   played, starting with the sample that would have come next: nothing is
//   skipped, repeated or cut, wherever in a block it turns.
// - Re-mix: with the render-ahead ring, a rollback mixes a voice that plays
//   backwards, or turns, to the same samples.
//
// Null backend, no audio hardware: the tests mix by hand.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/reverse_test.sh

#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"
#include "soloud_filter.h"
#include "soloud_timestretch.h"
#include "soloud_wav.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <random>
#include <vector>

namespace {

using SoLoud::Soloud;

constexpr unsigned int kRate = 1000;
constexpr unsigned int kQuantum = 512;       // engine mix quantum (bufferSize)
constexpr unsigned int kRenderAhead = 2048;  // render-ahead depth in frames
constexpr float kMin = SoLoud::AudioSourceInstance::MIN_PLAY_SPEED;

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

const unsigned int kResamplers[] = {Soloud::RESAMPLER_POINT,
                                    Soloud::RESAMPLER_LINEAR,
                                    Soloud::RESAMPLER_CATMULLROM};

// ---- Sounds ----------------------------------------------------------------

// Planar noise, different in each channel.
std::vector<float> noise(unsigned int frames, unsigned int channels) {
    std::mt19937 random(frames * 31 + channels);
    std::uniform_real_distribution<float> level(-0.5f, 0.5f);
    std::vector<float> data(static_cast<size_t>(frames) * channels);
    for (float& sample : data) sample = level(random);
    return data;
}

// The frames in the other order.
std::vector<float> mirrored(const std::vector<float>& data,
                            unsigned int channels) {
    std::vector<float> result(data);
    const size_t frames = data.size() / channels;
    for (unsigned int ch = 0; ch < channels; ++ch)
        std::reverse(result.begin() + ch * frames,
                     result.begin() + (ch + 1) * frames);
    return result;
}

// Each frame tells which one it is (see frameOf()).
std::vector<float> ramp(unsigned int frames) {
    std::vector<float> data(frames);
    for (unsigned int i = 0; i < frames; ++i) data[i] = (i + 1) / 65536.0f;
    return data;
}

// The frame of a ramp() a sample comes from, -1 for silence.
double frameOf(float sample) { return sample * 65536.0 - 1; }

void load(SoLoud::Wav& wav, std::vector<float> data, unsigned int channels = 1,
          float rate = kRate) {
    const SoLoud::result r = wav.loadRawWave(
        data.data(), static_cast<unsigned int>(data.size()), rate, channels,
        true, false);
    EXPECT(r == SoLoud::SO_NO_ERROR, "loadRawWave failed: %d", r);
}

// A source that makes its frames up as it goes.
class Generated final : public SoLoud::AudioSource {
    class Instance final : public SoLoud::AudioSourceInstance {
        unsigned int getAudio(float* buffer, unsigned int samplesToRead,
                              unsigned int /*bufferSize*/) override {
            std::fill(buffer, buffer + samplesToRead, 0.25f);
            return samplesToRead;
        }
        bool hasEnded() override { return false; }
    };

public:
    Generated() {
        mBaseSamplerate = kRate;
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance* createInstance() override {
        return new Instance();
    }
};

// ---- Filters ---------------------------------------------------------------

// A one pole low pass: its output depends on all the frames before.
class Smoothing final : public SoLoud::Filter {
    class Instance final : public SoLoud::FilterInstance {
        void filterChannel(float* buffer, unsigned int samples, float, SoLoud::time,
                           unsigned int channel, unsigned int) override {
            for (unsigned int i = 0; i < samples; ++i) {
                last_[channel] += 0.3f * (buffer[i] - last_[channel]);
                buffer[i] = last_[channel];
            }
        }
        float last_[MAX_CHANNELS] = {};
    };

public:
    SoLoud::FilterInstance* createInstance() override { return new Instance(); }
};

// Keeps what it is given.
class Recorder final : public SoLoud::Filter {
    class Instance final : public SoLoud::FilterInstance {
    public:
        explicit Instance(Recorder* parent) : parent_(parent) {}
        void filterChannel(float* buffer, unsigned int samples, float, SoLoud::time,
                           unsigned int channel, unsigned int) override {
            if (channel == 0)
                parent_->given.insert(parent_->given.end(), buffer,
                                      buffer + samples);
        }

    private:
        Recorder* parent_;
    };

public:
    SoLoud::FilterInstance* createInstance() override {
        return new Instance(this);
    }
    std::vector<float> given;
};

// ---- Engines ---------------------------------------------------------------

double gEndedAt = -1;
int gEnded = 0;
void onVoiceEnded(unsigned int* /*handle*/, double position) {
    gEndedAt = position;
    ++gEnded;
}

struct Rig {
    explicit Rig(unsigned int resampler = Soloud::RESAMPLER_POINT,
                 unsigned int channels = 1, unsigned int renderAhead = 0)
        : channels(channels), ring(renderAhead > 0) {
        if (ring) engine.setRenderAheadConfig(64, renderAhead);
        EXPECT(engine.init(0, Soloud::NULLDRIVER, kRate, kQuantum, channels) ==
                   SoLoud::SO_NO_ERROR,
               "init failed");
        engine.setMainResampler(resampler);
        engine.setPostClipScaler(1.0f);
        gEndedAt = -1;
        gEnded = 0;
        engine.setVoiceEndedCallback(onVoiceEnded);
    }
    ~Rig() { engine.deinit(); }

    // Mixes frames in passes of at most `pass`, or reads them from the ring
    // as the device does. Interleaved.
    std::vector<float> mix(unsigned int frames, unsigned int pass = kQuantum) {
        std::vector<float> out(static_cast<size_t>(frames) * channels, 0.0f);
        if (ring) pass = 64;
        for (unsigned int done = 0; done < frames;) {
            const unsigned int n = std::min(pass, frames - done);
            if (ring) {
                engine.renderRingTopUp_internal();
                engine.mRenderRing.read(out.data() + done * channels, n);
            } else {
                engine.mix(out.data() + done * channels, n);
            }
            done += n;
        }
        return out;
    }

    // Where the voice is, in frames of a source at kRate.
    double frame(SoLoud::handle h) {
        return engine.getStreamPosition(h) * kRate;
    }

    Soloud engine;
    unsigned int channels;
    bool ring;
};

// Plays a bus, and gives the handle its voices are played with.
SoLoud::handle playBus(Rig& rig, SoLoud::Bus& bus, unsigned int resampler) {
    bus.setResampler(resampler);
    const SoLoud::handle h = rig.engine.play(bus);
    rig.engine.setPanAbsolute(h, 1.0f, 1.0f);
    bus.findBusHandle();
    return h;
}

// The left channel.
std::vector<float> left(const std::vector<float>& out, unsigned int channels) {
    std::vector<float> result;
    for (size_t i = 0; i < out.size(); i += channels) result.push_back(out[i]);
    return result;
}

// How a voice starts. The loop region is in frames, an end of 0 is the end of
// the sound.
struct Start {
    float speed = 1;
    bool looping = false;
    unsigned int loopStart = 0;
    unsigned int loopEnd = 0;
    unsigned int loopFade = 0;
    double from = -1;  // a seek before it starts
};

// Starts a voice at full level on each channel, backwards from its end when
// the speed is negative.
SoLoud::handle start(Rig& rig, SoLoud::AudioSource& source, const Start& s,
                     unsigned int bus = 0) {
    Soloud& engine = rig.engine;
    const SoLoud::handle h = engine.play(source, 1.0f, 0.0f, true, bus);
    engine.setPanAbsolute(h, 1.0f, 1.0f);
    // From the first sample: the mixer ramps to a new pan over a pass.
    SoLoud::AudioSourceInstance* voice =
        engine.mVoice[engine.getVoiceFromHandle_internal(h)];
    std::fill_n(voice->mCurrentChannelVolume, 2, 1.0f);
    engine.setRelativePlaySpeed(h, std::fabs(s.speed));
    if (s.looping) {
        engine.setLoopPoint(h, static_cast<double>(s.loopStart) / kRate);
        engine.setLoopEndPoint(h, static_cast<double>(s.loopEnd) / kRate);
        engine.setLooping(h, true);
        engine.setLoopFadeTime(h, static_cast<double>(s.loopFade) / kRate);
    }
    if (s.speed < 0)
        EXPECT(engine.startReversed(h) == SoLoud::SO_NO_ERROR,
               "the voice does not start backwards");
    if (s.from >= 0) engine.seek(h, s.from / kRate);
    engine.setPause(h, false);
    return h;
}

// The first sample two renders differ at by more than the tolerance, or -1.
long long firstDifference(const std::vector<float>& a,
                          const std::vector<float>& b, float tolerance = 0) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i)
        if (!(std::fabs(a[i] - b[i]) <= tolerance))
            return static_cast<long long>(i);
    return a.size() == b.size() ? -1 : static_cast<long long>(n);
}

#define EXPECT_SAME(a, b, tolerance, format, ...) do { \
    const long long at_ = firstDifference(a, b, tolerance); \
    EXPECT(at_ < 0, format ": sample %lld, %g instead of %g", ##__VA_ARGS__, \
           at_, at_ < (long long)(a).size() ? (a)[at_] : NAN, \
           at_ < (long long)(b).size() ? (b)[at_] : NAN); \
} while (0)

// ---- Backwards from the end ------------------------------------------------

void testEveryFrameOnce() {
    std::puts("Test: from its end, every frame comes out once, the last one first");
    for (unsigned int frames : {1u, 2u, 511u, 512u, 513u, 1024u, 1700u}) {
        for (unsigned int pass : {64u, 100u, 512u}) {
            Rig rig;
            SoLoud::Wav sound;
            load(sound, ramp(frames));
            const SoLoud::handle h = start(rig, sound, {-1.0f});
            const std::vector<float> out = rig.mix(frames, pass);
            for (unsigned int i = 0; i < frames; ++i) {
                if (frameOf(out[i]) == frames - 1.0 - i) continue;
                EXPECT(false, "%u frames, passes of %u: frame %g at %u", frames,
                       pass, frameOf(out[i]), i);
                break;
            }
            const std::vector<float> after = rig.mix(2 * kQuantum + 512, pass);
            EXPECT(*std::max_element(after.begin(), after.end()) == 0,
                   "%u frames: something is heard after the first one", frames);
            EXPECT(!rig.engine.isValidVoiceHandle(h),
                   "%u frames: the voice does not end", frames);
            EXPECT(gEnded == 1 && gEndedAt == 0,
                   "%u frames: ended %d times, at %g", frames, gEnded, gEndedAt);
        }
    }
}

// Renders `source` with `s` through what `setUp` adds, and tells where the
// voice is after each pass.
struct Render {
    std::vector<float> out;
    std::vector<double> positions;
    std::vector<unsigned int> loops;
    bool alive = false;
};

struct Case {
    unsigned int channels = 1;
    unsigned int resampler = Soloud::RESAMPLER_POINT;
    bool filter = false;
    bool bus = false;
    unsigned int frames = 4000;
    double stopAt = 0;  // a scheduled stop, with a fade before it
};

Render render(const Case& c, const std::vector<float>& data, const Start& s) {
    Rig rig(c.resampler, 2);
    SoLoud::Bus bus;
    Smoothing smoothing;
    SoLoud::Wav sound;
    load(sound, data, c.channels);
    if (c.filter) sound.setFilter(0, &smoothing);
    const SoLoud::handle busHandle = c.bus ? playBus(rig, bus, c.resampler) : 0;
    const SoLoud::handle h = start(rig, sound, s, busHandle);
    if (c.stopAt > 0) rig.engine.scheduleStopAt(h, c.stopAt, 0.05);
    Render r;
    for (unsigned int done = 0; done < c.frames; done += 200) {
        const std::vector<float> pass = rig.mix(200, 200);
        r.out.insert(r.out.end(), pass.begin(), pass.end());
        r.alive = rig.engine.isValidVoiceHandle(h);
        r.positions.push_back(r.alive ? rig.engine.getStreamPosition(h) : gEndedAt);
        r.loops.push_back(rig.engine.getLoopCount(h));
    }
    return r;
}

void testMirror() {
    std::puts("Test: backwards, a sound is its mirror image played forwards");
    constexpr unsigned int kFrames = 2600;
    struct Region {
        bool looping;
        unsigned int start, end, fade;
    };
    const Region regions[] = {
        {false, 0, 0, 0},      {true, 0, 0, 0},       {true, 700, 0, 0},
        {true, 300, 1900, 0},  {true, 300, 1900, 40}, {true, 1000, 1030, 0},
        {true, 1000, 1200, 90}};
    for (unsigned int channels : {1u, 2u}) {
        const std::vector<float> data = noise(kFrames, channels);
        const std::vector<float> mirror = mirrored(data, channels);
        for (unsigned int resampler : kResamplers) {
            for (float speed : {1.0f, 0.05f, 0.37f, 1.5f, 2.75f}) {
                for (const Region& region : regions) {
                    for (int through = 0; through < 4; ++through) {
                        Case c;
                        c.channels = channels;
                        c.resampler = resampler;
                        c.filter = through & 1;
                        c.bus = through & 2;
                        const unsigned int end = region.end ? region.end : kFrames;
                        Start back{-speed, region.looping, region.start,
                                   region.end, region.fade};
                        // Forwards, the mirror image of the region starts where
                        // the voice does.
                        Start ahead{speed, region.looping, kFrames - end,
                                    region.end ? kFrames - region.start : 0,
                                    region.fade, double(kFrames - end)};
                        // A region without an end of its own reaches the end of
                        // the sound: mirrored, it needs one.
                        if (region.looping && !region.end && region.start)
                            ahead.loopEnd = kFrames - region.start;
                        const Render a = render(c, data, back);
                        const Render b = render(c, mirror, ahead);
                        EXPECT_SAME(a.out, b.out, 0,
                                    "%u channels, resampler %u, speed %g, loop "
                                    "%u-%u fade %u, %s%s",
                                    channels, resampler, speed, region.start,
                                    region.end, region.fade,
                                    c.filter ? "filter " : "", c.bus ? "bus" : "");
                        // Both ears of all the frames it has to play.
                        const double lasts = kFrames / speed;
                        const bool toTheEnd = region.looping || lasts > c.frames;
                        const double sounding = toTheEnd ? c.frames : lasts;
                        EXPECT(a.out.size() - std::count(a.out.begin(), a.out.end(), 0.0f) >
                                   1.9 * sounding,
                               "speed %g, loop %u-%u: too much silence", speed,
                               region.start, region.end);
                        EXPECT(a.loops == b.loops, "loop %u-%u: loop counts differ",
                               region.start, region.end);
                        EXPECT(a.alive == b.alive &&
                                   a.alive == toTheEnd,
                               "speed %g, loop %u-%u: alive %d, mirrored %d", speed,
                               region.start, region.end, a.alive, b.alive);
                        for (size_t i = 0; i < a.positions.size(); ++i) {
                            const double expected =
                                double(kFrames) / kRate - b.positions[i];
                            if (std::fabs(a.positions[i] - std::max(0.0, expected)) < 1e-3)
                                continue;
                            EXPECT(false,
                                   "speed %g, loop %u-%u, pass %zu: at %g instead "
                                   "of %g",
                                   speed, region.start, region.end, i,
                                   a.positions[i], expected);
                            break;
                        }
                    }
                }
            }
        }
    }
}

void testScheduledStop() {
    std::puts("Test: a scheduled stop, with its fade, cuts a reversed voice where it does its mirror image");
    constexpr unsigned int kFrames = 2600;
    const std::vector<float> data = noise(kFrames, 1);
    const std::vector<float> mirror = mirrored(data, 1);
    for (float speed : {1.0f, 0.4f, 1.7f}) {
        Case c;
        c.stopAt = 1.2345;
        const Render a = render(c, data, {-speed});
        const double endedBack = a.positions.back();
        const Render b = render(c, mirror, {speed});
        const double endedAhead = b.positions.back();
        EXPECT_SAME(a.out, b.out, 0, "speed %g", speed);
        EXPECT(!a.alive && !b.alive, "speed %g: the voice goes on", speed);
        EXPECT(std::fabs(endedBack + endedAhead - double(kFrames) / kRate) < 2e-3,
               "speed %g: ended at %g, its mirror image at %g", speed, endedBack,
               endedAhead);
    }
}

// ---- Turns -----------------------------------------------------------------

// The sound of the tests that go back over it: noise, or frames that tell which
// one they are for the point resampler. That one takes the frame a point is in,
// and one between two frames belongs to the one played first: on the way back
// it is the other one.
std::vector<float> trail(unsigned int resampler, unsigned int frames) {
    return resampler == Soloud::RESAMPLER_POINT ? ramp(frames) : noise(frames, 1);
}

// The first `count` samples of `out` against those of `past` from `at` back.
void expectRewind(const std::vector<float>& out, const std::vector<float>& past,
                  unsigned int at, unsigned int count, const char* what,
                  float speed, unsigned int resampler) {
    const float tolerance =
        resampler == Soloud::RESAMPLER_POINT ? 1.0001f / 65536 : 2e-6f;
    for (unsigned int k = 0; k < count; ++k) {
        if (std::fabs(out[k] - past[at - k]) <= tolerance) continue;
        EXPECT(false, "%s, speed %g, turned at %u: %g instead of %g after %u",
               what, speed, at, out[k], past[at - k], k);
        return;
    }
    EXPECT(true, "ok");
}

void testRewind() {
    std::puts("Test: a voice that turns goes back over what it played, from the sample that would have come next");
    constexpr unsigned int kFrames = 12000;
    constexpr unsigned int kPast = 2400;
    for (unsigned int resampler : kResamplers) {
        const std::vector<float> data = trail(resampler, kFrames);
        for (float speed : {1.0f, 0.05f, 0.37f, 1.5f, 2.75f}) {
            for (int first = 0; first < 2; ++first) {
                const bool backwards = first == 1;
                const Start s{backwards ? -speed : speed};
                std::vector<float> past;
                {
                    Rig rig(resampler);
                    SoLoud::Wav sound;
                    load(sound, data);
                    start(rig, sound, s);
                    past = rig.mix(kPast + 1);
                }
                for (unsigned int at :
                     {1u, 2u, 3u, 7u, 170u, 255u, 256u, 257u, 341u, 342u, 511u,
                      512u, 513u, 767u, 1023u, 1024u, 1025u, 1383u, 1500u, 2047u,
                      kPast}) {
                    Rig rig(resampler);
                    SoLoud::Wav sound;
                    load(sound, data);
                    const SoLoud::handle h = start(rig, sound, s);
                    rig.mix(at, 256);
                    const double before = rig.frame(h);
                    EXPECT(rig.engine.setReverse(h, !backwards) ==
                               SoLoud::SO_NO_ERROR,
                           "setReverse failed");
                    EXPECT(rig.engine.getReverse(h) != backwards,
                           "the voice has not turned");
                    const double after = rig.frame(h);
                    EXPECT(std::fabs(before - after) < 0.01,
                           "speed %g, turned at %u: the position goes from %g to %g",
                           speed, at, before, after);
                    const std::vector<float> out = rig.mix(at, 256);
                    expectRewind(out, past, at, at, "one turn", s.speed, resampler);
                    // After `at` samples it is back where it was, up to where
                    // the first sample was heard.
                    if (rig.engine.isValidVoiceHandle(h)) {
                        const double origin = backwards ? kFrames : 0;
                        EXPECT(std::fabs(rig.frame(h) - origin) < 0.01,
                               "speed %g, turned at %u: back at %g", speed, at,
                               rig.frame(h));
                    }
                }
            }
        }
    }
}

void testTurnsInARow() {
    std::puts("Test: turns in a row lose nothing, with or without something played between them");
    constexpr unsigned int kFrames = 12000;
    const std::vector<float> data = noise(kFrames, 1);
    for (unsigned int resampler : kResamplers) {
        for (float speed : {1.0f, 0.05f, 0.37f, 2.75f}) {
            std::vector<float> plain;
            {
                Rig rig(resampler);
                SoLoud::Wav sound;
                load(sound, data);
                start(rig, sound, {speed});
                plain = rig.mix(3000);
            }
            // Not in the first frames, where the resampler still reads the
            // silence before the sound.
            for (unsigned int at : {100u, 512u, 700u, 1400u}) {
                for (unsigned int back : {0u, 1u, 2u, 5u, 33u}) {
                    Rig rig(resampler);
                    SoLoud::Wav sound;
                    load(sound, data);
                    const SoLoud::handle h = start(rig, sound, {speed});
                    rig.mix(at);
                    // Many times over: an error of a turn would add up.
                    for (int i = 0; i < 20; ++i) {
                        rig.engine.setReverse(h, true);
                        rig.mix(back);
                        rig.engine.setReverse(h, false);
                        rig.mix(back);
                    }
                    const std::vector<float> out = rig.mix(1000);
                    const std::vector<float> expected(
                        plain.begin() + at, plain.begin() + at + 1000);
                    EXPECT_SAME(out, expected, 2e-6f,
                                "resampler %u, speed %g, at %u, %u back",
                                resampler, speed, at, back);
                }
            }
        }
    }
}

void testRewindThroughLoops() {
    std::puts("Test: a voice that turns goes back through the wraps of its loop, with their fades");
    constexpr unsigned int kStart = 300, kEnd = 1000, kFade = 50;
    // The point resampler is left out: at the wrap, the frame on the other
    // side of a point is at the other end of the region.
    const std::vector<float> data = noise(1500, 1);
    for (unsigned int resampler :
         {Soloud::RESAMPLER_LINEAR, Soloud::RESAMPLER_CATMULLROM}) {
        for (float speed : {1.0f, 0.37f, 1.5f}) {
            for (int first = 0; first < 2; ++first) {
                const bool backwards = first == 1;
                Start s{backwards ? -speed : speed, true, kStart, kEnd, kFade};
                if (!backwards) s.from = kStart;
                // The first pass over the region does not fade in: from the
                // second one on, all is the same both ways.
                const unsigned int from =
                    static_cast<unsigned int>((kFade + 8) / speed);
                const unsigned int length =
                    static_cast<unsigned int>(2.4 * (kEnd - kStart) / speed);
                std::vector<float> past;
                {
                    Rig rig(resampler);
                    SoLoud::Wav sound;
                    load(sound, data);
                    start(rig, sound, s);
                    past = rig.mix(length + 1);
                }
                for (unsigned int at = from + 1; at <= length; at += 13) {
                    Rig rig(resampler);
                    SoLoud::Wav sound;
                    load(sound, data);
                    const SoLoud::handle h = start(rig, sound, s);
                    rig.mix(at);
                    rig.engine.setReverse(h, !backwards);
                    const std::vector<float> out = rig.mix(at - from);
                    // The interpolation of the frames next to the wrap uses
                    // the same frames, each with its gain: only rounding
                    // differs.
                    expectRewind(out, past, at, at - from, "loop", s.speed, resampler);
                }
            }
        }
    }
}

void testThePositionInALoop() {
    std::puts("Test: in a loop the position is what is heard, both ways, also through a bus and after a re-mix of the ring");
    constexpr unsigned int kFrames = 1500;
    const unsigned int regions[][2] = {{300, 1000}, {700, 705}, {200, 0}};
    for (unsigned int renderAhead : {0u, 2048u}) {
        for (bool throughABus : {false, true}) {
            for (float speed : {1.0f, 0.37f, 2.0f, -1.0f, -0.37f, -2.0f}) {
                for (const auto& region : regions) {
                    Rig rig(Soloud::RESAMPLER_POINT, 1, renderAhead);
                    SoLoud::Bus bus;
                    SoLoud::Wav sound, other;
                    load(sound, ramp(kFrames));
                    load(other, std::vector<float>(100, 0.1f));
                    const SoLoud::handle busHandle =
                        throughABus ? playBus(rig, bus, Soloud::RESAMPLER_POINT) : 0;
                    const SoLoud::handle h =
                        start(rig, sound, {speed, true, region[0], region[1]}, busHandle);
                    const double loopStart = region[0];
                    const double loopEnd = region[1] > 0 ? region[1] : kFrames;
                    const double length = loopEnd - loopStart;
                    // A frame of the output, which a bus, whose rate is its
                    // own, can have played a part of.
                    const double tolerance = 0.5 + std::max(1.0f, std::fabs(speed));
                    double worst = 0;
                    for (unsigned int pass = 0; pass < 200; ++pass) {
                        rig.mix(64 + 64 * (pass % 3));
                        // The ring is mixed again from the playhead for a
                        // sound that starts now.
                        if (pass % 7 == 3) rig.engine.play(other);
                        // The position is the one of the mixer, which the
                        // ring keeps ahead of what is read.
                        const double played =
                            rig.engine.mStreamTime * kRate * std::fabs(speed);
                        double heard = speed > 0 ? played : loopEnd - played;
                        if (speed > 0 && heard >= loopEnd)
                            heard = loopStart + std::fmod(heard - loopStart, length);
                        if (speed < 0 && heard <= loopStart)
                            heard = loopEnd - std::fmod(played, length);
                        // The ends of the region are the same place.
                        double off = std::fabs(rig.frame(h) - heard);
                        if (played >= length) off = std::min(off, std::fabs(off - length));
                        worst = std::max(worst, off);
                    }
                    EXPECT(worst < tolerance,
                           "ring %u, bus %d, speed %g, loop %u-%u: the position "
                           "is up to %.1f frames off what is heard",
                           renderAhead, throughABus, speed, region[0], region[1], worst);
                }
            }
        }
    }
}

void testTurnInAFadeWithoutItsLoop() {
    std::puts("Test: a voice turned in the fade after a wrap goes back down that fade, also when it does not loop any more");
    constexpr unsigned int kStart = 300, kEnd = 1000, kFade = 50;
    for (unsigned int resampler : kResamplers) {
        Rig rig(resampler);
        SoLoud::Wav sound;
        load(sound, std::vector<float>(1500, 0.5f));
        // The block of the mixer that holds the wrap ends 20 frames into the
        // fade after it.
        const SoLoud::handle h =
            start(rig, sound, {1.0f, true, kStart, kEnd, kFade, kEnd + 20.0 - 512});
        rig.mix(512 - 20 + 10);
        rig.engine.setLooping(h, false);
        rig.engine.setReverse(h, true);
        EXPECT(std::fabs(rig.frame(h) - (kStart + 10)) < 0.01, "at %g", rig.frame(h));
        const std::vector<float> out = rig.mix(200);
        for (unsigned int i = 0; i < 100; ++i) {
            // Down to the wrap, and up again as it plays on past it. An
            // interpolated sample is a frame or two late.
            const double expected =
                0.5 * std::min(1.0, i < 10 ? (10.0 - i) / (kFade + 1)
                                           : (i - 10 + 1.0) / (kFade + 1));
            if (std::fabs(out[i] - expected) < 0.5 * 2.1 / kFade) continue;
            EXPECT(false, "resampler %u: %g instead of %g after %u", resampler,
                   out[i], expected, i);
            break;
        }
        EXPECT(out[100] == 0.5f, "back at %g", out[100]);
    }
}

void testTurnBeforeTheRegion() {
    std::puts("Test: a voice that turns before its loop region plays down to the start, then loops from the region's end");
    Rig rig;
    SoLoud::Wav sound;
    load(sound, ramp(1000));
    const SoLoud::handle h = start(rig, sound, {1.0f, true, 500, 900});
    rig.mix(200);
    rig.engine.setReverse(h, true);
    const std::vector<float> out = rig.mix(1100);
    for (unsigned int i = 0; i < out.size(); ++i) {
        const double expected = i < 200 ? 199.0 - i : 899.0 - (i - 200) % 400;
        if (frameOf(out[i]) == expected) continue;
        EXPECT(false, "frame %g instead of %g at %u", frameOf(out[i]), expected, i);
        break;
    }
    // The mixer reads a block ahead: it may have wrapped once more.
    const unsigned int loops = rig.engine.getLoopCount(h);
    EXPECT(loops == 3 || loops == 4, "%u loops", loops);
}

void testTurnThroughFilter() {
    std::puts("Test: the filters of a voice that turns get no jump");
    for (unsigned int at : {1u, 100u, 511u, 512u, 513u, 700u, 1400u}) {
        for (int turns = 1; turns <= 3; ++turns) {
            Rig rig;
            Recorder recorder;
            SoLoud::Wav sound;
            load(sound, ramp(20000));
            sound.setFilter(0, &recorder);
            const SoLoud::handle h = start(rig, sound, {1.0f});
            rig.mix(at);
            bool reverse = false;
            for (int i = 0; i < turns; ++i) {
                reverse = !reverse;
                rig.engine.setReverse(h, reverse);
                rig.mix(200);
            }
            // To the end of the block that had been given to the filter.
            rig.mix(512);
            for (size_t i = 1; i < recorder.given.size(); ++i) {
                const double step =
                    frameOf(recorder.given[i]) - frameOf(recorder.given[i - 1]);
                if (std::fabs(step) <= 1) continue;
                EXPECT(false, "turned at %u, %d times: a jump of %g frames", at,
                       turns, step);
                break;
            }
            if (!rig.engine.isValidVoiceHandle(h)) continue;
            const std::vector<float> next = rig.mix(1);
            if (next[0] == 0) continue;  // back at the start
            // The position is the frame the next sample starts at.
            const double heard = rig.frame(h) + (reverse ? 0 : -1);
            EXPECT(std::fabs(heard - frameOf(next[0])) < 0.01,
                   "turned at %u, %d times: at %g while frame %g is heard", at,
                   turns, heard, frameOf(next[0]));
        }
    }
}

void testTurnAtTheEdges() {
    std::puts("Test: a voice turned at the start of its sound ends, and one turned back at its end too");
    {
        Rig rig;
        SoLoud::Wav sound;
        load(sound, ramp(1000));
        const SoLoud::handle h = rig.engine.play(sound, 1.0f, 0.0f, true);
        EXPECT(rig.engine.setReverse(h, true) == SoLoud::SO_NO_ERROR, "refused");
        rig.engine.setPause(h, false);
        rig.mix(3 * kQuantum);
        EXPECT(!rig.engine.isValidVoiceHandle(h), "it goes on at the start");
    }
    {
        Rig rig;
        SoLoud::Wav sound;
        load(sound, ramp(1000));
        const SoLoud::handle h = start(rig, sound, {-1.0f});
        rig.engine.setReverse(h, false);
        rig.mix(3 * kQuantum);
        EXPECT(!rig.engine.isValidVoiceHandle(h), "it goes on at the end");
    }
    {
        // Looping, it goes on from the other side.
        Rig rig;
        SoLoud::Wav sound;
        load(sound, ramp(1000));
        const SoLoud::handle h = start(rig, sound, {1.0f, true});
        rig.engine.setReverse(h, true);
        const std::vector<float> out = rig.mix(3);
        EXPECT(frameOf(out[0]) == 999 && frameOf(out[2]) == 997,
               "a loop goes on with frame %g", frameOf(out[0]));
    }
}

void testTurnWhileEnding() {
    std::puts("Test: a voice whose sound is over, in the fade that ends its filters, is not brought back");
    for (float speed : {1.0f, -1.0f}) {
        Rig rig;
        Smoothing smoothing;
        SoLoud::Wav sound;
        load(sound, std::vector<float>(700, 0.5f));
        sound.setFilter(0, &smoothing);
        const SoLoud::handle h = start(rig, sound, {speed});
        const SoLoud::AudioSourceInstance* voice =
            rig.engine.mVoice[rig.engine.getVoiceFromHandle_internal(h)];
        rig.mix(700);
        unsigned int more = 0;
        while (more < 2000 &&
               voice->mDeclickAction != SoLoud::AudioSourceInstance::DECLICK_STOP) {
            rig.mix(1);
            ++more;
        }
        EXPECT(more < 2000, "speed %g: no fade", speed);
        EXPECT(rig.engine.setReverse(h, speed > 0) == SoLoud::SO_NO_ERROR, "refused");
        const std::vector<float> out = rig.mix(50);
        EXPECT(*std::max_element(out.begin(), out.end()) < 0.01f,
               "speed %g: it starts again", speed);
        EXPECT(!rig.engine.isValidVoiceHandle(h), "speed %g: it goes on", speed);
    }
}

// ---- Speeds ----------------------------------------------------------------

void testSignedSpeeds() {
    std::puts("Test: the sign of the speed is the direction");
    Rig rig;
    SoLoud::Wav sound;
    load(sound, ramp(30000));
    Soloud& engine = rig.engine;
    const SoLoud::handle h = start(rig, sound, {1.0f});
    rig.mix(5000);
    const auto expectSpeed = [&](float set, float expected) {
        EXPECT(engine.setRelativePlaySpeed(h, set) == SoLoud::SO_NO_ERROR,
               "%g is refused", set);
        EXPECT(engine.getRelativePlaySpeed(h) == expected,
               "%g sets %g instead of %g", set, engine.getRelativePlaySpeed(h),
               expected);
        EXPECT(engine.getReverse(h) == (expected < 0), "%g: wrong direction", set);
        const double before = rig.frame(h);
        rig.mix(100);
        EXPECT(std::fabs(rig.frame(h) - before - 100 * expected) < 0.01,
               "%g: moved by %g in 100 frames", set, rig.frame(h) - before);
    };
    expectSpeed(1.5f, 1.5f);
    expectSpeed(-1.5f, -1.5f);
    expectSpeed(-0.5f, -0.5f);
    // 0 is the slowest speed in the direction it has.
    expectSpeed(0.0f, -kMin);
    expectSpeed(2.0f, 2.0f);
    expectSpeed(0.0f, kMin);
    expectSpeed(-0.0f, kMin);
    expectSpeed(-1.0f, -1.0f);
    EXPECT(engine.setRelativePlaySpeed(h, NAN) == SoLoud::INVALID_PARAMETER,
           "NaN is accepted");
    EXPECT(engine.getRelativePlaySpeed(h) == -1.0f, "NaN changes the speed");
    // setReverse() keeps the speed.
    expectSpeed(-0.7f, -0.7f);
    EXPECT(engine.setReverse(h, true) == SoLoud::SO_NO_ERROR, "refused");
    EXPECT(engine.getRelativePlaySpeed(h) == -0.7f, "setReverse changes the speed");
    EXPECT(engine.setReverse(h, false) == SoLoud::SO_NO_ERROR, "refused");
    EXPECT(engine.getRelativePlaySpeed(h) == 0.7f, "setReverse changes the speed");
}

void testFadeThroughZero() {
    std::puts("Test: a fade of the speed through zero slows down, turns and speeds up again");
    for (unsigned int renderAhead : {0u, kRenderAhead}) {
        Rig rig(Soloud::RESAMPLER_LINEAR, 1, renderAhead);
        SoLoud::Wav sound;
        load(sound, ramp(30000));
        const SoLoud::handle h = start(rig, sound, {1.0f});
        rig.mix(12000);
        EXPECT(rig.engine.fadeRelativePlaySpeed(h, -2.0f, 6.0) ==
                   SoLoud::SO_NO_ERROR,
               "refused");
        // The speed is set once in a pass.
        const std::vector<float> out = rig.mix(8000, 64);
        unsigned int top = 0;
        for (unsigned int i = 1; i < out.size(); ++i) {
            if (out[i] > out[top]) top = i;
            const double step = frameOf(out[i]) - frameOf(out[i - 1]);
            if (step <= 1.001 && step >= -2.001 &&
                (std::fabs(step) >= 0.049 || i - top < 2))
                continue;
            EXPECT(false, "ahead %u: from frame %g to %g", renderAhead,
                   frameOf(out[i - 1]), frameOf(out[i]));
            break;
        }
        // From 1 to -2 in 6 s: zero after 2 s, or up to a pass before.
        EXPECT(top >= 2000 - (renderAhead ? 2 * kQuantum : 64) && top <= 2002,
               "ahead %u: it turns after %u", renderAhead, top);
        EXPECT(rig.engine.getRelativePlaySpeed(h) == -2.0f, "ahead %u: speed %g",
               renderAhead, rig.engine.getRelativePlaySpeed(h));
        const double step = frameOf(out[7999]) - frameOf(out[7998]);
        EXPECT(std::fabs(step + 2) < 0.01, "ahead %u: the fade ends at speed %g",
               renderAhead, step);
    }
}

void testFadeToZero() {
    std::puts("Test: a fade to zero ends at the slowest speed, in the direction the voice has");
    for (float from : {1.0f, -1.0f}) {
        Rig rig;
        SoLoud::Wav sound;
        load(sound, ramp(30000));
        const SoLoud::handle h = start(rig, sound, {1.0f});
        rig.mix(5000);
        rig.engine.setRelativePlaySpeed(h, from);
        rig.engine.fadeRelativePlaySpeed(h, 0, 0.5);
        rig.mix(1000);
        EXPECT(rig.engine.getRelativePlaySpeed(h) == (from < 0 ? -kMin : kMin),
               "from %g: speed %g", from, rig.engine.getRelativePlaySpeed(h));
    }
}

void testOscillation() {
    std::puts("Test: an oscillation of the speed between two directions rocks the voice");
    Rig rig(Soloud::RESAMPLER_LINEAR);
    SoLoud::Wav sound;
    load(sound, ramp(30000));
    const SoLoud::handle h = start(rig, sound, {1.0f});
    rig.mix(20000);
    EXPECT(rig.engine.oscillateRelativePlaySpeed(h, -1.5f, 1.5f, 4.0) ==
               SoLoud::SO_NO_ERROR,
           "refused");
    const std::vector<float> out = rig.mix(16000, 64);
    int turns = 0;
    double last = 1;
    for (unsigned int i = 1; i < out.size(); ++i) {
        const double step = frameOf(out[i]) - frameOf(out[i - 1]);
        if (std::fabs(step) > 1.501) {
            EXPECT(false, "from frame %g to %g", frameOf(out[i - 1]),
                   frameOf(out[i]));
            break;
        }
        if (std::fabs(step) > 0.02 && (step < 0) != (last < 0)) {
            ++turns;
            last = step;
        }
    }
    // Four periods of 4 s: two turns each.
    EXPECT(turns == 8 || turns == 7, "%d turns", turns);
    // An end at zero is the slowest speed on the side of the other.
    EXPECT(rig.engine.oscillateRelativePlaySpeed(h, 0, -1, 1.0) ==
               SoLoud::SO_NO_ERROR,
           "refused");
    for (int i = 0; i < 20; ++i) {
        rig.mix(kQuantum);
        EXPECT(rig.engine.getRelativePlaySpeed(h) <= -kMin + 1e-6f, "speed %g",
               rig.engine.getRelativePlaySpeed(h));
    }
}

// ---- Seek, pause -----------------------------------------------------------

void testSeekAndPause() {
    std::puts("Test: a reversed voice seeks to a place counted from the start, and pauses");
    Rig rig;
    SoLoud::Wav sound;
    load(sound, ramp(5000));
    Soloud& engine = rig.engine;
    const SoLoud::handle h = start(rig, sound, {-1.0f});
    rig.mix(300);
    // Between two frames, the nearest one.
    for (double to : {2000.0, 1234.6, 700.4, 4999.7, 5000.0, 9000.0}) {
        EXPECT(engine.seek(h, to / kRate) == SoLoud::SO_NO_ERROR, "seek failed");
        const std::vector<float> out = rig.mix(50);
        const double first = std::min(5000.0, std::floor(to + 0.5)) - 1;
        EXPECT(frameOf(out[0]) == first && frameOf(out[49]) == first - 49,
               "seek to %g: frames %g to %g", to, frameOf(out[0]),
               frameOf(out[49]));
        EXPECT(std::fabs(rig.frame(h) - (first + 1 - 50)) < 0.01,
               "seek to %g: at %g", to, rig.frame(h));
    }
    const double paused = rig.frame(h);
    engine.setPause(h, true);
    rig.mix(500);
    EXPECT(rig.frame(h) == paused, "it moves while paused");
    engine.setPause(h, false);
    const std::vector<float> out = rig.mix(2);
    EXPECT(frameOf(out[0]) == std::floor(paused + 0.5) - 1,
           "it resumes with frame %g, not %g", frameOf(out[0]), paused - 1);
    // Ends after exactly what is before the place, wherever it is.
    for (double to : {700.4, 700.6, 1.0, 0.4, 0.0}) {
        const SoLoud::handle v = start(rig, sound, {-1.0f, false, 0, 0, 0, to});
        rig.mix(static_cast<unsigned int>(to) + 1 + 512 + 2 * kQuantum);
        EXPECT(!engine.isValidVoiceHandle(v), "after a seek to %g it never ends",
               to);
    }
}

// ---- What cannot play backwards --------------------------------------------

void testUnsupported() {
    std::puts("Test: a voice that cannot play backwards says so and is left as it is");
    Rig rig;
    Soloud& engine = rig.engine;
    Generated generated;
    SoLoud::Wav sound, empty;
    SoLoud::Bus bus;
    load(sound, ramp(5000));
    const SoLoud::result no = SoLoud::NOT_IMPLEMENTED;
    const auto expectRefused = [&](SoLoud::handle h, const char* what) {
        rig.mix(kQuantum);
        const float speed = engine.getRelativePlaySpeed(h);
        EXPECT(engine.setReverse(h, true) == no, "%s: setReverse", what);
        EXPECT(engine.startReversed(h) == no, "%s: startReversed", what);
        EXPECT(engine.setRelativePlaySpeed(h, -1) == no, "%s: speed", what);
        EXPECT(engine.fadeRelativePlaySpeed(h, -1, 1) == no, "%s: fade", what);
        EXPECT(engine.fadeRelativePlaySpeed(h, -1, 0) == no, "%s: fade in 0 s", what);
        EXPECT(engine.oscillateRelativePlaySpeed(h, 1, -1, 1) == no,
               "%s: oscillation", what);
        EXPECT(engine.oscillateRelativePlaySpeed(h, -1, 1, 1) == no,
               "%s: oscillation", what);
        rig.mix(kQuantum);
        EXPECT(engine.isValidVoiceHandle(h), "%s: stopped", what);
        EXPECT(!engine.getReverse(h) && engine.getRelativePlaySpeed(h) == speed,
               "%s: changed", what);
        // Forwards all is well.
        EXPECT(engine.setReverse(h, false) == SoLoud::SO_NO_ERROR, "%s: forwards",
               what);
        EXPECT(engine.setRelativePlaySpeed(h, 1.25f) == SoLoud::SO_NO_ERROR,
               "%s: forwards", what);
    };
    expectRefused(engine.play(generated), "a generated sound");
    expectRefused(engine.play(bus), "a bus");
    expectRefused(engine.playClocked(0, sound, 1, 0, 0, 1, false, 0, 0, -1, -1, 0.5),
                  "a repeating voice");
    {
        // It keeps its pitch, which needs 8 kHz: a sound of its own.
        SoLoud::Wav fast;
        load(fast, noise(20000, 1), 1, 16000);
        const SoLoud::handle h = engine.play(fast);
        EXPECT(engine.setPreservePitch(h, true) == SoLoud::SO_NO_ERROR, "refused");
        EXPECT(engine.setReverse(h, true) == no, "it keeps its pitch: setReverse");
        EXPECT(engine.fadeRelativePlaySpeed(h, -1, 1) == no,
               "it keeps its pitch: fade");
        rig.mix(50);
        // As soon as it does not any more it can, and then may not again.
        EXPECT(engine.setPreservePitch(h, false) == SoLoud::SO_NO_ERROR, "refused");
        const double before = engine.getStreamPosition(h);
        EXPECT(engine.setReverse(h, true) == SoLoud::SO_NO_ERROR,
               "refused with its pitch free");
        EXPECT(std::fabs(engine.getStreamPosition(h) - before) < 1e-3,
               "it jumps from %g to %g", before, engine.getStreamPosition(h));
        EXPECT(engine.setPreservePitch(h, true) == no, "backwards: preserve pitch");
        EXPECT(!engine.getPreservePitch(h), "backwards: it keeps its pitch");
        rig.mix(20);
        EXPECT(engine.getStreamPosition(h) < before, "it does not go back");
        // On its way there with a fade, neither.
        engine.setReverse(h, false);
        engine.fadeRelativePlaySpeed(h, -1, 1);
        EXPECT(engine.setPreservePitch(h, true) == no, "fading: preserve pitch");
        engine.stop(h);
    }
    // Plays that ask for it play nothing.
    const auto expectNoPlay = [&](SoLoud::handle h, const char* what) {
        EXPECT(h == 0, "%s plays backwards", what);
    };
    engine.stopAll();
    expectNoPlay(engine.playClocked(0, generated, 1, 0, 0, -1), "a generated sound");
    expectNoPlay(engine.playScheduled(0, generated, 1, 0, 0, -1), "a generated sound");
    expectNoPlay(engine.play3d(generated, 0, 0, 0, 0, 0, 0, 1, false, 0, -1),
                 "a generated sound");
    expectNoPlay(engine.play3dClocked(0, generated, 0, 0, 0, 0, 0, 0, 1, 0, -1),
                 "a generated sound");
    expectNoPlay(engine.play3dScheduled(0, generated, 0, 0, 0, 0, 0, 0, 1, 0, -1),
                 "a generated sound");
    expectNoPlay(engine.playClocked(0, empty, 1, 0, 0, -1), "a sound not loaded");
    expectNoPlay(
        engine.playClocked(0, sound, 1, 0, 0, -1, false, 0, 0, -1, -1, 0.5),
        "a repeating voice");
    expectNoPlay(
        engine.playScheduled(0, sound, 1, 0, 0, -1, false, 0, 0, -1, -1, 0.5),
        "a repeating voice");
    SoLoud::PreservePitchRequest keep{};
    expectNoPlay(engine.playClocked(0, sound, 1, 0, 0, -1, false, 0, 0, -1, -1, 0,
                                    &keep),
                 "a voice that keeps its pitch");
    EXPECT(engine.getVoiceCount() == 0, "%u voices are left", engine.getVoiceCount());
    EXPECT(engine.setReverse(0x1234, true) == SoLoud::SO_NO_ERROR,
           "a handle that is no voice: as any other setter");
}

void testTurnAfterTheTimeStretch() {
    std::puts("Test: a voice that kept its pitch a moment ago turns where it is heard");
    constexpr float kHigh = 16000;
    for (float speed : {0.6f, 1.0f, 2.0f}) {
        for (unsigned int more : {0u, 10u, 30u, 70u}) {
            Rig rig;
            SoLoud::Wav sound;
            load(sound, ramp(40000), 1, kHigh);
            Soloud& engine = rig.engine;
            const SoLoud::handle h = start(rig, sound, {speed});
            engine.setPreservePitch(h, true);
            rig.mix(300);
            engine.setPreservePitch(h, false);
            // The stretch gives what it holds, then the source is read.
            rig.mix(more);
            const double heard = frameOf(rig.mix(1)[0]);
            EXPECT(engine.setReverse(h, true) == SoLoud::SO_NO_ERROR, "refused");
            // While it holds something, what is heard is known to about 20 ms.
            const double from = engine.getStreamPosition(h) * kHigh;
            EXPECT(std::fabs(from - heard) < 0.025 * kHigh,
                   "speed %g, %u later: from %g to %g", speed, more, heard, from);
            const std::vector<float> out = rig.mix(100);
            const double step = speed * kHigh / kRate;
            for (unsigned int i = 0; i < 100; ++i) {
                const double expected = from - step * i;
                if (std::fabs(frameOf(out[i]) - expected) <= step + 1) continue;
                EXPECT(false, "speed %g, %u later: frame %g instead of %g", speed,
                       more, frameOf(out[i]), expected);
                break;
            }
        }
    }
}

void testGroup() {
    std::puts("Test: in a group, the voices that can turn do");
    Rig rig;
    Soloud& engine = rig.engine;
    Generated generated;
    SoLoud::Wav sound;
    load(sound, ramp(20000));
    const SoLoud::handle a = start(rig, sound, {1.0f});
    const SoLoud::handle b = engine.play(generated);
    const SoLoud::handle c = start(rig, sound, {0.5f});
    rig.mix(4000);
    const SoLoud::handle group = engine.createVoiceGroup();
    engine.addVoiceToGroup(group, a);
    engine.addVoiceToGroup(group, b);
    engine.addVoiceToGroup(group, c);
    EXPECT(engine.setReverse(group, true) == SoLoud::NOT_IMPLEMENTED,
           "the one that cannot is not reported");
    EXPECT(engine.getRelativePlaySpeed(a) == -1.0f &&
               engine.getRelativePlaySpeed(c) == -0.5f,
           "the others have not turned");
    EXPECT(engine.getRelativePlaySpeed(b) == 1.0f, "the one that cannot has");
    engine.destroyVoiceGroup(group);
}

// ---- Plays -----------------------------------------------------------------

void testPlays() {
    std::puts("Test: every play starts backwards with a negative scale, from the end of the loop region if it has one");
    constexpr unsigned int kFrames = 3000;
    using Play = std::function<SoLoud::handle(Soloud&, SoLoud::Bus&,
                                              SoLoud::AudioSource&, float, bool)>;
    const double from = 0.5, to = 2.0;  // the loop region, in seconds
    const struct {
        const char* name;
        Play play;
    } plays[] = {
        {"playClocked",
         [&](Soloud& e, SoLoud::Bus&, SoLoud::AudioSource& s, float scale, bool loop) {
             return e.playClocked(0.1, s, 1, 0, 0, scale, loop, from, to);
         }},
        {"playScheduled",
         [&](Soloud& e, SoLoud::Bus&, SoLoud::AudioSource& s, float scale, bool loop) {
             return e.playScheduled(e.getEngineTime() + 0.3, s, 1, 0, 0, scale, loop,
                                    from, to);
         }},
        {"playScheduled at once",
         [&](Soloud& e, SoLoud::Bus&, SoLoud::AudioSource& s, float scale, bool loop) {
             return e.playScheduled(0, s, 1, 0, 0, scale, loop, from, to);
         }},
        {"playScheduled with frames",
         [&](Soloud& e, SoLoud::Bus&, SoLoud::AudioSource& s, float scale, bool loop) {
             return e.playScheduled(0, s, 1, 0, 0, scale, loop, 0, 0, 500, 2000);
         }},
        {"play3d",
         [&](Soloud& e, SoLoud::Bus&, SoLoud::AudioSource& s, float scale, bool loop) {
             return e.play3d(s, 0, 0, 1, 0, 0, 0, 1, false, 0, scale, loop, from, to);
         }},
        {"play3dClocked",
         [&](Soloud& e, SoLoud::Bus&, SoLoud::AudioSource& s, float scale, bool loop) {
             return e.play3dClocked(0.1, s, 0, 0, 1, 0, 0, 0, 1, 0, scale, loop, from, to);
         }},
        {"play3dScheduled",
         [&](Soloud& e, SoLoud::Bus&, SoLoud::AudioSource& s, float scale, bool loop) {
             return e.play3dScheduled(0, s, 0, 0, 1, 0, 0, 0, 1, 0, scale, loop, from, to);
         }},
        {"Bus::playClocked",
         [&](Soloud&, SoLoud::Bus& b, SoLoud::AudioSource& s, float scale, bool loop) {
             return b.playClocked(0.1, s, 1, 0, scale, loop, from, to);
         }},
        {"Bus::playScheduled",
         [&](Soloud&, SoLoud::Bus& b, SoLoud::AudioSource& s, float scale, bool loop) {
             return b.playScheduled(0, s, 1, 0, scale, loop, from, to);
         }},
        {"Bus::play3dScheduled",
         [&](Soloud&, SoLoud::Bus& b, SoLoud::AudioSource& s, float scale, bool loop) {
             return b.play3dScheduled(0, s, 0, 0, 1, 0, 0, 0, 1, scale, loop, from, to);
         }},
    };
    for (unsigned int renderAhead : {0u, kRenderAhead}) {
        for (const auto& p : plays) {
            for (bool loop : {false, true}) {
                for (float scale : {-1.0f, -0.5f}) {
                    Rig rig(Soloud::RESAMPLER_POINT, 2, renderAhead);
                    SoLoud::Bus bus;
                    SoLoud::Wav sound;
                    load(sound, ramp(kFrames));
                    playBus(rig, bus, Soloud::RESAMPLER_POINT);
                    rig.mix(2 * kQuantum);
                    const SoLoud::handle h =
                        p.play(rig.engine, bus, sound, scale, loop);
                    EXPECT(h != 0, "%s refuses", p.name);
                    EXPECT(rig.engine.getRelativePlaySpeed(h) == scale,
                           "%s: speed %g", p.name,
                           rig.engine.getRelativePlaySpeed(h));
                    const std::vector<float> out = left(rig.mix(6000), 2);
                    size_t first = 0;
                    while (first < out.size() && out[first] == 0) ++first;
                    if (first + 2200 > out.size()) {
                        EXPECT(false, "%s, ahead %u: silence, %zu of %zu", p.name,
                               renderAhead, first, out.size());
                        continue;
                    }
                    // Whatever level the play gives the sound.
                    const unsigned int last = loop ? 2000 : kFrames;
                    const double level = out[first] / double(last);
                    const unsigned int stay = scale == -0.5f ? 2 : 1;
                    for (unsigned int i = 0; i < 2000; ++i) {
                        const double frame = out[first + i] / level - 1;
                        const unsigned int played = i / stay;
                        const double expected =
                            loop ? 1999.0 - played % 1500 : kFrames - 1.0 - played;
                        if (std::fabs(frame - expected) < 0.01) continue;
                        EXPECT(false, "%s, ahead %u, scale %g, loop %d: frame %g "
                               "instead of %g after %u",
                               p.name, renderAhead, scale, loop, frame, expected, i);
                        break;
                    }
                }
            }
        }
    }
}

// ---- Render-ahead ring -----------------------------------------------------

// A re-mix goes into the ring with a crossfade from what was there: with the
// same samples on both sides, only its rounding is left.
constexpr float kSpliced = 1e-7f;

void testRingTurnsAtThePlayhead() {
    std::puts("Test: with the render-ahead ring, a voice turns with the quantum after the one that is heard");
    const std::vector<float> data = noise(20000, 1);
    const std::vector<float> nothing(300, 0.0f);
    struct Change {
        const char* name;
        float speed;  // before it
        std::function<SoLoud::result(Soloud&, SoLoud::handle)> make;
        float after;  // the speed right after it
    };
    const Change changes[] = {
        {"turned", 1, [](Soloud& e, SoLoud::handle h) { return e.setReverse(h, true); }, -1},
        {"turned at 0.37", 0.37f,
         [](Soloud& e, SoLoud::handle h) { return e.setReverse(h, true); }, -0.37f},
        {"turned back at 1.9", -1.9f,
         [](Soloud& e, SoLoud::handle h) { return e.setReverse(h, false); }, 1.9f},
        {"a faster speed backwards", -0.8f,
         [](Soloud& e, SoLoud::handle h) { return e.setRelativePlaySpeed(h, -1.3f); }, -1.3f},
        {"a fade backwards", -1.6f,
         [](Soloud& e, SoLoud::handle h) { return e.fadeRelativePlaySpeed(h, -0.4f, 1); }, 0},
        {"a fade through zero", -1.6f,
         [](Soloud& e, SoLoud::handle h) { return e.fadeRelativePlaySpeed(h, 1.1f, 1); }, 0},
    };
    for (unsigned int resampler : kResamplers) {
        for (const Change& change : changes) {
            for (unsigned int heard : {64u, 512u, 576u, 1600u, 2048u, 2304u}) {
                // Without the ring, changed at the quantum it is to be heard
                // from.
                std::vector<float> expected;
                double at = 0;
                const Start s{change.speed, false, 0, 0, 0, 9000};
                const unsigned int turn =
                    (heard + kQuantum - 1) / kQuantum * kQuantum;
                {
                    Rig rig(resampler);
                    SoLoud::Wav sound;
                    load(sound, data);
                    const SoLoud::handle h = start(rig, sound, s);
                    expected = rig.mix(turn);
                    change.make(rig.engine, h);
                    const std::vector<float> rest = rig.mix(6 * kQuantum);
                    expected.insert(expected.end(), rest.begin(), rest.end());
                    at = rig.frame(h);
                }
                Rig rig(resampler, 1, kRenderAhead);
                SoLoud::Wav sound, silence;
                load(sound, data);
                load(silence, nothing);
                const SoLoud::handle h = start(rig, sound, s);
                std::vector<float> out = rig.mix(heard);
                EXPECT(change.make(rig.engine, h) == SoLoud::SO_NO_ERROR, "refused");
                if (change.after != 0) {
                    EXPECT(rig.engine.getRelativePlaySpeed(h) == change.after &&
                               rig.engine.getReverse(h) == (change.after < 0),
                           "%s: speed %g right after", change.name,
                           rig.engine.getRelativePlaySpeed(h));
                }
                // Other events roll the change back and replay it.
                for (unsigned int more : {64u, 128u, 320u, 512u}) {
                    const std::vector<float> next = rig.mix(more);
                    out.insert(out.end(), next.begin(), next.end());
                    EXPECT(rig.engine.playScheduled(0, silence) != 0, "no silence");
                }
                const unsigned int left =
                    static_cast<unsigned int>(expected.size() - out.size());
                const std::vector<float> rest = rig.mix(left);
                out.insert(out.end(), rest.begin(), rest.end());
                EXPECT_SAME(out, expected, kSpliced, "%s, resampler %u, at %u",
                            change.name, resampler, heard);
                // The position is the one of the mixer, which is ahead by what
                // the ring holds.
                Rig direct(resampler);
                SoLoud::Wav again;
                load(again, data);
                const SoLoud::handle v = start(direct, again, s);
                direct.mix(turn);
                change.make(direct.engine, v);
                direct.mix(static_cast<unsigned int>(
                    rig.engine.mRenderRing.getWritePosition() - turn));
                EXPECT(std::fabs(rig.frame(h) - direct.frame(v)) < 0.01,
                       "%s, resampler %u, at %u: the mixer is at %g, not %g (%g)",
                       change.name, resampler, heard, rig.frame(h), direct.frame(v),
                       at);
            }
        }
    }
}

void testRingEdges() {
    std::puts("Test: with the render-ahead ring, a speed that waits for the next quantum is the one that is read");
    Rig rig(Soloud::RESAMPLER_LINEAR, 1, kRenderAhead);
    SoLoud::Wav sound;
    load(sound, noise(20000, 1));
    const SoLoud::handle h = start(rig, sound, {1.5f, false, 0, 0, 0, 9000});
    rig.mix(64);
    // Up to the last quantum of the ring, without a new one.
    std::vector<float> gone(kRenderAhead);
    rig.engine.mRenderRing.read(gone.data(), rig.engine.mRenderRing.availableToRead() - 100);
    EXPECT(rig.engine.setReverse(h, true) == SoLoud::SO_NO_ERROR, "refused");
    EXPECT(rig.engine.getReverse(h) && rig.engine.getRelativePlaySpeed(h) == -1.5f,
           "speed %g", rig.engine.getRelativePlaySpeed(h));
    // The speed is the one set, not the one that is still mixed.
    EXPECT(rig.engine.setRelativePlaySpeed(h, 0.5f) == SoLoud::SO_NO_ERROR, "refused");
    EXPECT(rig.engine.setReverse(h, true) == SoLoud::SO_NO_ERROR, "refused");
    EXPECT(rig.engine.getRelativePlaySpeed(h) == -0.5f, "speed %g",
           rig.engine.getRelativePlaySpeed(h));
    EXPECT(rig.engine.setRelativePlaySpeed(h, 0) == SoLoud::SO_NO_ERROR, "refused");
    EXPECT(rig.engine.getRelativePlaySpeed(h) == -kMin, "speed %g",
           rig.engine.getRelativePlaySpeed(h));
}

void testRingStart() {
    std::puts("Test: with the render-ahead ring, a voice born backwards goes down from its end as its mirror image goes up");
    constexpr unsigned int kFrames = 9000;
    for (bool paused : {false, true}) {
        // At the playhead, in what the ring holds already, and after it.
        for (double wait : {0.0, 5.0}) {
            double at[2];
            for (int back = 0; back < 2; ++back) {
                Rig rig(Soloud::RESAMPLER_LINEAR, 1, kRenderAhead);
                SoLoud::Bus bus;
                SoLoud::Wav sound, silence;
                load(sound, noise(kFrames, 1));
                load(silence, std::vector<float>(300, 0.0f));
                const SoLoud::handle busHandle =
                    playBus(rig, bus, Soloud::RESAMPLER_LINEAR);
                rig.mix(700);
                if (paused) rig.engine.setPause(busHandle, true);
                rig.mix(700);
                const SoLoud::handle h = rig.engine.playScheduled(
                    wait, sound, 1, 0, busHandle, back ? -0.5f : 0.5f);
                at[back] = rig.frame(h);
                // Another start rolls this one back and places it again.
                rig.engine.playScheduled(0, silence);
                EXPECT(std::fabs(rig.frame(h) - at[back]) < 0.01,
                       "paused %d, start %g: at %g after a rollback, not %g",
                       paused, wait, rig.frame(h), at[back]);
            }
            EXPECT(std::fabs(at[0] + at[1] - kFrames) < 0.01,
                   "paused %d, start %g: at %g, its mirror image at %g", paused,
                   wait, at[1], at[0]);
            EXPECT((at[1] == kFrames) == (paused || wait > 0),
                   "paused %d, start %g: at %g", paused, wait, at[1]);
        }
    }
}

// Reads a reversed voice from the ring, `events` times rolled back by a silent
// voice that starts at the playhead.
std::vector<float> renderRing(unsigned int resampler, bool filter, bool events) {
    Rig rig(resampler, 1, kRenderAhead);
    Smoothing smoothing;
    SoLoud::Wav sound, silence;
    load(sound, noise(6000, 1));
    load(silence, std::vector<float>(300, 0.0f));
    if (filter) sound.setFilter(0, &smoothing);
    Soloud& engine = rig.engine;
    const SoLoud::handle h =
        engine.playScheduled(0, sound, 1, 0, 0, -0.9f, true, 1.0, 5.2);
    EXPECT(h != 0, "refused");
    engine.setLoopFadeTime(h, 0.03);
    std::vector<float> out;
    for (int i = 0; i < 120; ++i) {
        if (i == 20) engine.setRelativePlaySpeed(h, -1.7f);
        if (i == 40) engine.fadeRelativePlaySpeed(h, 1.3f, 1.5);
        if (i == 70) engine.setReverse(h, true);
        if (i == 90) engine.fadeRelativePlaySpeed(h, 0.8f, 0.7);
        if (events && i % 3 == 1)
            EXPECT(engine.playScheduled(0, silence) != 0, "no silence");
        const std::vector<float> read = rig.mix(192);
        out.insert(out.end(), read.begin(), read.end());
    }
    return out;
}

void testRollback() {
    std::puts("Test: a rollback of the render-ahead ring mixes a reversed voice, its turns included, to the same samples");
    for (unsigned int resampler : kResamplers) {
        // A filter without a snapshot makes the ring not roll back: only what
        // is heard counts.
        const std::vector<float> plain = renderRing(resampler, false, false);
        const std::vector<float> rolled = renderRing(resampler, false, true);
        EXPECT_SAME(rolled, plain, kSpliced, "resampler %u", resampler);
    }
}

// ---- Anything goes ---------------------------------------------------------

void testRandomUse() {
    std::puts("Test: whatever is done to it, a voice stays within its sound and ends");
    for (unsigned int seed = 0; seed < 150; ++seed) {
        std::mt19937 random(seed);
        const auto pick = [&](int n) {
            return static_cast<int>(random() % static_cast<unsigned int>(n));
        };
        const auto uniform = [&](double from, double to) {
            return std::uniform_real_distribution<double>(from, to)(random);
        };
        const unsigned int channels = 1 + pick(2);
        const unsigned int frames = 1 + pick(3000);
        Rig rig(kResamplers[pick(3)], channels, seed % 3 == 0 ? kRenderAhead : 0);
        Smoothing smoothing;
        SoLoud::Bus bus;
        SoLoud::Wav sound;
        load(sound, noise(frames, channels), channels);
        Soloud& engine = rig.engine;
        const SoLoud::handle busHandle =
            pick(2) ? playBus(rig, bus, kResamplers[pick(3)]) : 0;
        // Half of them with a loop region given in frames.
        const bool region = pick(2);
        const SoLoud::handle h = engine.playScheduled(
            0, sound, 1, 0, busHandle, float(uniform(-2, 2)), pick(2), 0, 0,
            region ? pick(int(frames)) : -1, region ? pick(int(frames) + 200) : -1);
        bool ok = true;
        for (int step = 0; ok && step < 80 && engine.isValidVoiceHandle(h); ++step) {
            const double at = uniform(-0.1, 1.2 * frames / kRate);
            switch (pick(14)) {
                case 0: engine.setReverse(h, true); break;
                case 1: engine.setReverse(h, false); break;
                case 2: engine.setRelativePlaySpeed(h, float(uniform(-3, 3))); break;
                case 3: engine.fadeRelativePlaySpeed(h, float(uniform(-3, 3)), uniform(0, 1)); break;
                case 4: engine.oscillateRelativePlaySpeed(h, float(uniform(-2, 2)), float(uniform(-2, 2)), uniform(0, 1)); break;
                case 5: engine.seek(h, at); break;
                case 6: engine.setLooping(h, pick(2)); break;
                case 7: engine.setLoopPoint(h, at); break;
                case 8: engine.setLoopEndPoint(h, at + uniform(0, 0.5)); break;
                case 9: engine.setLoopFadeTime(h, uniform(0, 0.1)); break;
                case 10: engine.setPauseWithFade(h, pick(2), 0.02); break;
                case 11: engine.addVoiceFilter(h, 0, &smoothing); break;
                case 12: engine.removeVoiceFilter(h, 0); break;
                default: engine.fadeIn(h, uniform(0, 0.1)); break;
            }
            for (float sample : rig.mix(1 + pick(700)))
                ok = ok && std::fabs(sample) <= 1.0f;
            const double position = engine.getStreamPosition(h);
            // Forwards, the position runs a pass past the end, or for as
            // long as a loop that has no region keeps the voice alive.
            const double most = double(frames + 6 * kQuantum) / kRate;
            ok = ok && position >= 0 &&
                 (position <= most || engine.getLooping(h));
            EXPECT(ok, "seed %u, step %d: at %g of %g", seed, step, position,
                   double(frames) / kRate);
        }
        if (!engine.isValidVoiceHandle(h)) continue;
        engine.setPause(h, false);
        engine.setLooping(h, false);
        engine.setRelativePlaySpeed(h, pick(2) ? 1.0f : -1.0f);
        rig.mix(frames + 1024 + 4 * kQuantum + (rig.ring ? kRenderAhead : 0));
        EXPECT(!engine.isValidVoiceHandle(h), "seed %u: the voice does not end, at "
               "%g of %g", seed, engine.getStreamPosition(h),
               double(frames) / kRate);
    }
}

}  // namespace

int main() {
    testEveryFrameOnce();
    testMirror();
    testScheduledStop();
    testRewind();
    testTurnsInARow();
    testRewindThroughLoops();
    testThePositionInALoop();
    testTurnInAFadeWithoutItsLoop();
    testTurnBeforeTheRegion();
    testTurnThroughFilter();
    testTurnAtTheEdges();
    testTurnWhileEnding();
    testSignedSpeeds();
    testFadeThroughZero();
    testFadeToZero();
    testOscillation();
    testSeekAndPause();
    testUnsupported();
    testTurnAfterTheTimeStretch();
    testGroup();
    testPlays();
    testRingTurnsAtThePlayhead();
    testRingEdges();
    testRingStart();
    testRollback();
    testRandomUse();
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
