// Tests the voices that a finger moves as a record (Soloud::scratchBegin(),
// scratchTo(), scratchEnd(), and Disc) on a Wav, the source that keeps its
// sound decoded in memory.
//
// The sounds tell what is heard: their left channel is a ramp, whose value is
// the frame it is at, and the right one is constant. Whatever a voice does,
// each frame of the output gives its level, and the place in the sound it comes
// from (see hear()). So the tests can say that the sound goes where the finger
// goes, and never jumps: not when the finger lands, nor when the voice plays by
// itself again.
//
// The finger is one on a touch screen: it moves all the time, and says where it
// is 60 or 120 times a second (see Drag).
//
// Null backend, no audio hardware: the tests mix by hand.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/scratch_test.sh

#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"
#include "soloud_disc.h"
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

constexpr unsigned int kRate = 48000;
constexpr unsigned int kQuantum = 512;       // engine mix quantum (bufferSize)
constexpr unsigned int kPass = 256;          // what the tests mix at a time
constexpr unsigned int kRenderAhead = 2048;  // render-ahead depth in frames
constexpr unsigned int kFrames = 1 << 18;    // of the sounds: 5.46 seconds
// What a bus has mixed and not played yet, at the most: it runs at 44100 Hz.
constexpr double kBusBlock = 512.0 * kRate / 44100;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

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

// Two channels: the frame, and a constant.
std::vector<float> places(unsigned int frames = kFrames) {
    std::vector<float> data(2 * static_cast<size_t>(frames), 0.5f);
    for (unsigned int i = 0; i < frames; ++i)
        data[i] = (i + 1) / static_cast<float>(kFrames);
    return data;
}

// What an output frame of places() is made of.
struct Heard {
    double level = 0;
    double frame = -1;  // not known in silence
};

std::vector<Heard> hear(const std::vector<float>& out) {
    std::vector<Heard> result(out.size() / 2);
    for (size_t i = 0; i < result.size(); ++i) {
        result[i].level = out[2 * i + 1] / 0.5;
        if (result[i].level > 0.02)
            result[i].frame = out[2 * i] / result[i].level * kFrames - 1;
    }
    return result;
}

void load(SoLoud::Wav& wav, std::vector<float> data, unsigned int channels = 2,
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

// Leaves the sound as it is, or changes its level. The mixer gives it whole
// blocks before they are played, as to any filter.
class Gain final : public SoLoud::Filter {
    class Instance final : public SoLoud::FilterInstance {
    public:
        explicit Instance(float gain) : gain_(gain) {}
        void filterChannel(float* buffer, unsigned int samples, float, SoLoud::time,
                           unsigned int, unsigned int) override {
            for (unsigned int i = 0; i < samples; ++i) buffer[i] *= gain_;
        }

    private:
        float gain_;
    };

public:
    explicit Gain(float gain = 1) : gain_(gain) {}
    SoLoud::FilterInstance* createInstance() override {
        return new Instance(gain_);
    }

private:
    float gain_;
};

// ---- Engines ---------------------------------------------------------------

double gEndedAt = -1;
int gEnded = 0;
void onVoiceEnded(unsigned int* /*handle*/, double position) {
    gEndedAt = position;
    ++gEnded;
}

struct Rig {
    explicit Rig(unsigned int resampler = Soloud::RESAMPLER_LINEAR,
                 unsigned int renderAhead = 0, unsigned int rate = kRate,
                 unsigned int pass = kPass)
        : ring(renderAhead > 0), rate(rate), pass(pass) {
        if (ring) engine.setRenderAheadConfig(64, renderAhead);
        EXPECT(engine.init(0, Soloud::NULLDRIVER, rate, std::max(pass, kQuantum), 2) ==
                   SoLoud::SO_NO_ERROR,
               "init failed");
        engine.setMainResampler(resampler);
        engine.setPostClipScaler(1.0f);
        gEndedAt = -1;
        gEnded = 0;
        engine.setVoiceEndedCallback(onVoiceEnded);
    }
    ~Rig() { engine.deinit(); }

    // Mixes frames in passes of at most `most`, those of the rig if 0, or
    // reads them from the ring as the device does. Interleaved.
    std::vector<float> mix(unsigned int frames, unsigned int most = 0) {
        std::vector<float> out(static_cast<size_t>(frames) * 2, 0.0f);
        if (ring) most = 64;
        if (most == 0) most = pass;
        for (unsigned int done = 0; done < frames;) {
            const unsigned int n = std::min(most, frames - done);
            if (ring) {
                engine.renderRingTopUp_internal();
                engine.mRenderRing.read(out.data() + done * 2, n);
            } else {
                engine.mix(out.data() + done * 2, n);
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
    bool ring;
    unsigned int rate;
    unsigned int pass;
};

// How a voice starts. The loop region is in frames, an end of 0 is the end of
// the sound.
struct Start {
    float speed = 1;
    double from = -1;  // a seek before it starts
    bool looping = false;
    unsigned int loopStart = 0;
    unsigned int loopEnd = 0;
    unsigned int loopFade = 0;
};

// Starts a voice at full level on both channels.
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

// Plays a bus, and gives the handle its voices are played with.
SoLoud::handle playBus(Rig& rig, SoLoud::Bus& bus, unsigned int resampler) {
    bus.setResampler(resampler);
    const SoLoud::handle h = rig.engine.play(bus);
    rig.engine.setPanAbsolute(h, 1.0f, 1.0f);
    bus.findBusHandle();
    return h;
}

// ---- The finger ------------------------------------------------------------

struct Screen {
    double rate = 60;     // how many points it gives in a second
    double late = 0.003;  // how long they take to come
    bool timed = true;    // whether they tell when the finger was there
};

// A finger on a voice. It moves as `move` says: how far it is from where it
// landed, in seconds of the sound, at a time since then.
class Drag {
public:
    using Move = std::function<double(double)>;

    Drag(Rig& rig, SoLoud::handle h, Move move, Screen screen = Screen())
        : rig_(rig), handle_(h), move_(std::move(move)), screen_(screen) {
        EXPECT(rig.engine.scratchBegin(h, &start_) == SoLoud::SO_NO_ERROR,
               "the finger does not land");
    }

    // Mixes `seconds` seconds, with the points as they come. What is done to
    // the engine between two passes comes in `between`.
    std::vector<float> mix(double seconds,
                           const std::function<void()>& between = nullptr) {
        std::vector<float> out;
        const double end = time_ + seconds;
        while (time_ < end - 1e-9) {
            while (down_ && next_ + screen_.late <= time_) {
                const double at = move_(next_);
                // One that does not move sends nothing.
                if (at != last_)
                    EXPECT(rig_.engine.scratchTo(
                               handle_, start_ + at,
                               screen_.timed ? 1000 + next_ : kNaN) ==
                               SoLoud::SO_NO_ERROR,
                           "a point is refused");
                last_ = at;
                next_ += 1 / screen_.rate;
            }
            if (between) between();
            const std::vector<float> pass = rig_.mix(rig_.pass);
            out.insert(out.end(), pass.begin(), pass.end());
            time_ += static_cast<double>(rig_.pass) / rig_.rate;
        }
        return out;
    }

    void end(double inertia) {
        down_ = false;
        EXPECT(rig_.engine.scratchEnd(handle_, inertia) == SoLoud::SO_NO_ERROR,
               "the finger does not leave");
    }

    // Where it landed, in seconds of the sound.
    double start() const { return start_; }
    // Where it is.
    double at() const { return start_ + move_(time_); }
    double time() const { return time_; }

private:
    Rig& rig_;
    SoLoud::handle handle_;
    Move move_;
    Screen screen_;
    double start_ = -1;
    double time_ = 0;
    double next_ = 0;
    double last_ = 0;
    bool down_ = true;
};

Drag::Move still() {
    return [](double) { return 0.0; };
}

Drag::Move straight(double speed) {
    return [speed](double t) { return speed * t; };
}

// The largest change of the level, and of the place, from a sample to the
// next.
struct Steps {
    double level = 0;
    double place = 0;
};

Steps steps(const std::vector<Heard>& heard, size_t from = 1) {
    Steps result;
    for (size_t i = from; i < heard.size(); ++i) {
        result.level = std::max(result.level,
                                std::fabs(heard[i].level - heard[i - 1].level));
        if (heard[i].frame >= 0 && heard[i - 1].frame >= 0)
            result.place = std::max(result.place,
                                    std::fabs(heard[i].frame - heard[i - 1].frame));
    }
    return result;
}

// The level goes from full to silence in 10 ms at the soonest.
constexpr double kFade = 1.0 / (0.01 * kRate) * 1.05;

bool isSilent(const std::vector<float>& out) {
    return std::all_of(out.begin(), out.end(), [](float s) { return s == 0; });
}

// ---- The tests -------------------------------------------------------------

void testTouch() {
    std::puts("Test: a finger that lands stops the voice where it says, from the frame that is heard");
    for (unsigned int resampler : kResamplers) {
        for (float speed : {1.0f, 0.3f, 2.6f, -1.0f, -0.6f}) {
            for (bool filter : {false, true}) {
                for (unsigned int before : {512u, 5000u, 5120u}) {
                    Rig rig(resampler);
                    Gain nothing;
                    SoLoud::Wav sound;
                    load(sound, places());
                    if (filter) sound.setFilter(0, &nothing);
                    const SoLoud::handle h =
                        start(rig, sound, {speed, 100000});
                    std::vector<float> out = rig.mix(before);
                    const double played = rig.frame(h);
                    Drag drag(rig, h, still());
                    const std::vector<float> rest = drag.mix(0.25);
                    out.insert(out.end(), rest.begin(), rest.end());
                    const std::vector<Heard> heard = hear(out);
                    const char* const kind = filter ? "with a filter" : "without filters";

                    // Without a jump and without a step, and never faster nor
                    // the other way round. The point resampler gives whole
                    // frames.
                    const double whole = resampler == Soloud::RESAMPLER_POINT ? 1 : 0;
                    double most = -1, least = 1;
                    for (size_t i = before - 100; i < heard.size(); ++i) {
                        if (heard[i].frame < 0) break;
                        const double step =
                            (heard[i].frame - heard[i - 1].frame) * (speed < 0 ? -1 : 1);
                        most = std::max(most, step);
                        least = std::min(least, step);
                    }
                    EXPECT(most < std::fabs(speed) + whole + 0.1 && least > -0.1,
                           "resampler %u, speed %g, %s, after %u: steps from %g to %g",
                           resampler, speed, kind, before, least, most);
                    EXPECT(steps(heard, before - 100).level < kFade,
                           "resampler %u, speed %g, %s, after %u: the level steps by %g",
                           resampler, speed, kind, before, steps(heard, before - 100).level);

                    // It is still where scratchBegin() said, soon after.
                    const double way = (drag.start() * kRate - played) * (speed < 0 ? -1 : 1);
                    EXPECT(way > -4 && way < std::fabs(speed) * 0.017 * kRate + (filter ? 512 : 0),
                           "resampler %u, speed %g, %s, after %u: it stops %g frames later",
                           resampler, speed, kind, before, way);
                    EXPECT(std::fabs(rig.frame(h) - drag.start() * kRate) < 0.01,
                           "resampler %u, speed %g, %s, after %u: still at %g, not %g",
                           resampler, speed, kind, before, rig.frame(h),
                           drag.start() * kRate);
                    EXPECT(isSilent(rig.mix(1000)), "a disc that stands still is heard");
                    EXPECT(rig.engine.isScratched(h), "the finger is not on it");
                }
            }
        }
    }
}

void testFollow() {
    std::puts("Test: the sound goes as fast as the finger, a moment after it, and does not drift away");
    struct Setting {
        Screen screen;
        double lag;     // the most it is behind, in seconds
        double uneven;  // the most its speed is off, of 1
    };
    const Setting settings[] = {{{60, 0.003, true}, 0.034, 0.05},
                                {{120, 0.003, true}, 0.026, 0.05},
                                {{1000, 0.001, true}, 0.024, 0.05},
                                {{60, 0.003, false}, 0.040, 0.35}};
    for (const Setting& setting : settings) {
        for (double speed : {0.1, 0.5, 1.0, 3.0, 12.0, -0.1, -1.0, -5.0}) {
            Rig rig;
            SoLoud::Wav sound;
            load(sound, places());
            const SoLoud::handle h =
                start(rig, sound, {1, speed > 0 ? 10000.0 : kFrames - 10000.0});
            rig.mix(2048);
            Drag drag(rig, h, straight(speed), setting.screen);
            const double seconds = std::min(3.0, 4.9 / std::fabs(speed));
            const std::vector<Heard> heard = hear(drag.mix(seconds));
            const size_t settled = heard.size() / 2;
            // Over 5 ms.
            double slowest = 100, fastest = -100;
            for (size_t i = settled; i < heard.size(); ++i) {
                const double now =
                    (heard[i].frame - heard[i - 240].frame) / 240 / speed;
                slowest = std::min(slowest, now);
                fastest = std::max(fastest, now);
            }
            EXPECT(slowest > 1 - setting.uneven && fastest < 1 + setting.uneven,
                   "%g Hz, speed %g: it goes at %g to %g of it", setting.screen.rate,
                   speed, slowest, fastest);
            EXPECT(steps(heard, settled).level < 1e-4, "%g Hz, speed %g: the level "
                   "steps by %g", setting.screen.rate, speed, steps(heard, settled).level);
            // The disc follows a slow finger more softly.
            const double finger = drag.at() - speed / kRate;
            const double lag = (finger - heard.back().frame / kRate) / speed;
            EXPECT(lag > 0 && lag < setting.lag + (std::fabs(speed) < 0.7 ? 0.015 : 0),
                   "%g Hz, speed %g: %g ms late", setting.screen.rate, speed,
                   lag * 1000);
            // The position is what is heard.
            EXPECT(std::fabs(rig.frame(h) - heard.back().frame - speed) <
                       0.1 + 0.05 * std::fabs(speed),
                   "%g Hz, speed %g: the position is %g, the sound at %g",
                   setting.screen.rate, speed, rig.frame(h), heard.back().frame);
        }
    }
}

void testLongBlocks() {
    std::puts("Test: the sound goes evenly in the long blocks of some devices too");
    for (unsigned int pass : {1024u, 2048u, 4096u}) {
        for (double rate : {120.0, 1000.0}) {
            for (double speed : {1.0, -0.7}) {
                Rig rig(Soloud::RESAMPLER_LINEAR, 0, kRate, pass);
                SoLoud::Wav sound;
                load(sound, places());
                const SoLoud::handle h =
                    start(rig, sound, {1, speed > 0 ? 10000.0 : kFrames - 10000.0});
                rig.mix(pass);
                Drag drag(rig, h, straight(speed), {rate, 0.001, true});
                const std::vector<Heard> heard = hear(drag.mix(3));
                // Over 5 ms.
                double slowest = 100, fastest = -100;
                for (size_t i = heard.size() / 2; i < heard.size(); ++i) {
                    const double now =
                        (heard[i].frame - heard[i - 240].frame) / 240 / speed;
                    slowest = std::min(slowest, now);
                    fastest = std::max(fastest, now);
                }
                // The points of a mouse are nearer to the end of a block.
                const double uneven = rate > 500 ? 0.05 : 0.3;
                EXPECT(slowest > 1 - uneven && fastest < 1 + uneven,
                       "blocks of %u, %g Hz, speed %g: it goes at %g to %g of it", pass, rate,
                       speed, slowest, fastest);
                const double lag = (drag.at() - heard.back().frame / kRate) / speed;
                EXPECT(lag > 0 && lag < 0.035 + static_cast<double>(pass) / kRate,
                       "blocks of %u, %g Hz, speed %g: %g ms late", pass, rate, speed,
                       lag * 1000);
            }
        }
    }
}

void testBackAndForth() {
    std::puts("Test: the sound goes back and forth with the finger");
    static constexpr double kPi = 3.14159265358979;
    for (double rate : {60.0, 120.0}) {
        for (double turns : {1.0, 2.5, 5.0}) {
            Rig rig;
            SoLoud::Wav sound;
            load(sound, places());
            const SoLoud::handle h = start(rig, sound, {1, 100000});
            rig.mix(2048);
            // A quarter of a second of sound one way and the other.
            const auto move = [turns](double t) {
                return 0.125 * (1 - std::cos(2 * kPi * turns * t));
            };
            Drag drag(rig, h, move, {rate, 0.003, true});
            const std::vector<Heard> heard = hear(drag.mix(2));
            const Steps all = steps(heard);
            EXPECT(all.level < kFade, "%g Hz, %g turns: the level steps by %g",
                   rate, turns, all.level);
            EXPECT(all.place < 0.25 * kPi * turns * 1.3 + 0.1,
                   "%g Hz, %g turns: the place steps by %g", rate, turns, all.place);
            // The delay at which the two are the nearest.
            double best = 1, lag = 0;
            for (double late = 0; late < 0.05; late += 0.001) {
                double worst = 0;
                for (size_t i = kRate / 2; i < heard.size(); i += 16) {
                    if (heard[i].frame < 0) continue;
                    const double finger =
                        drag.start() + move(static_cast<double>(i) / kRate - late);
                    worst = std::max(worst, std::fabs(heard[i].frame / kRate - finger));
                }
                if (worst < best) {
                    best = worst;
                    lag = late;
                }
            }
            EXPECT(best < 0.25 * 0.08 && lag < 0.036,
                   "%g Hz, %g turns: %g ms away from it, %g ms after it", rate,
                   turns, best * 1000, lag * 1000);
        }
    }
}

void testStop() {
    std::puts("Test: a finger that stops makes silence, with the sound where it is");
    for (double speed : {2.0, -1.0, 0.3}) {
        for (bool timed : {true, false}) {
            Rig rig;
            SoLoud::Wav sound;
            load(sound, places());
            const SoLoud::handle h = start(rig, sound, {1, 100000});
            rig.mix(2048);
            // It moves for half a second, rests for as long, and moves again.
            const auto move = [speed](double t) {
                return speed * (t < 0.5 ? t : t < 1.0 ? 0.5 : t - 0.5);
            };
            Drag drag(rig, h, move, {60, 0.003, timed});
            std::vector<float> out = drag.mix(0.7);
            const std::vector<Heard> heard = hear(out);
            EXPECT(isSilent(drag.mix(0.2)), "speed %g: heard while it rests", speed);
            EXPECT(std::fabs(rig.frame(h) - drag.at() * kRate) < 0.01,
                   "speed %g: at %g, the finger is at %g", speed, rig.frame(h),
                   drag.at() * kRate);
            // Past the finger only by what nobody hears.
            double past = 0;
            for (const Heard& sample : heard) {
                if (sample.frame < 0) continue;
                past = std::max(past, (sample.frame / kRate - drag.at()) *
                                          (speed < 0 ? -1 : 1));
            }
            EXPECT(past < 0.002 * std::fabs(speed) + 0.0002,
                   "speed %g: %g ms past the finger", speed, past * 1000);
            const std::vector<Heard> again = hear(drag.mix(0.4));
            EXPECT(steps(again).level < kFade && again.back().level > 0.999,
                   "speed %g: it does not start again, level %g", speed,
                   again.back().level);
            const double lag = (drag.at() - again.back().frame / kRate) / speed;
            EXPECT(lag > 0 && lag < 0.045, "speed %g: %g ms late after a rest",
                   speed, lag * 1000);
        }
    }
}

void testEdges() {
    std::puts("Test: outside of the sound there is silence, and the voice does not end under the finger");
    for (float speed : {1.0f, -1.0f}) {
        for (bool atEnd : {false, true}) {
            const double edge = atEnd ? kFrames : 0;
            Rig rig;
            SoLoud::Wav sound;
            load(sound, places());
            const SoLoud::handle h =
                start(rig, sound, {speed, atEnd ? kFrames - 12000.0 : 12000.0});
            rig.mix(1024);
            // Half a second out, and back.
            const double way = atEnd ? 1 : -1;
            const auto move = [way](double t) {
                return way * (t < 0.7 ? t : t < 1.4 ? 0.7 : 2.1 - t);
            };
            Drag drag(rig, h, move);
            const std::vector<Heard> out = hear(drag.mix(0.65));
            EXPECT(rig.engine.isValidVoiceHandle(h) && gEnded == 0,
                   "speed %g, edge %g: the voice ends under the finger", speed, edge);
            EXPECT(rig.frame(h) == edge, "speed %g, edge %g: at %g", speed, edge,
                   rig.frame(h));
            double farthest = atEnd ? 0 : kFrames;
            for (const Heard& sample : out) {
                if (sample.frame < 0) continue;
                farthest = atEnd ? std::max(farthest, sample.frame)
                                 : std::min(farthest, sample.frame);
            }
            EXPECT(std::fabs(farthest - edge) < 3, "speed %g, edge %g: the sound "
                   "is heard up to %g", speed, edge, farthest);
            EXPECT(isSilent(drag.mix(0.6)), "speed %g, edge %g: heard outside",
                   speed, edge);
            const std::vector<Heard> back = hear(drag.mix(0.8));
            const double lag =
                (drag.at() - back.back().frame / kRate) * (atEnd ? -1 : 1);
            EXPECT(back.back().level > 0.999 && std::fabs(lag) < 0.036,
                   "speed %g, edge %g: back %g ms after the finger, level %g",
                   speed, edge, lag * 1000, back.back().level);
        }
    }
}

void testLeftOutside() {
    std::puts("Test: a voice left outside of its sound comes back in, or ends, as its direction says");
    for (float speed : {1.0f, -1.0f, 0.4f, -2.0f}) {
        for (bool atEnd : {false, true}) {
            for (double inertia : {0.0, 0.1}) {
                Rig rig;
                SoLoud::Wav sound;
                load(sound, places());
                const SoLoud::handle h =
                    start(rig, sound, {speed, atEnd ? kFrames - 12000.0 : 12000.0});
                rig.mix(1024);
                const double way = atEnd ? 1.0 : -1.0;
                Drag drag(rig, h, [way](double t) { return way * std::min(t, 0.6); });
                drag.mix(1);
                drag.end(inertia);
                const std::vector<Heard> heard = hear(drag.mix(0.5));
                const bool ends = (speed > 0) == atEnd;
                EXPECT(ends == !rig.engine.isValidVoiceHandle(h),
                       "speed %g, at the end %d, inertia %g: the voice %s", speed,
                       atEnd, inertia, ends ? "does not end" : "ends");
                if (ends) {
                    EXPECT(gEnded == 1 && std::fabs(gEndedAt * kRate - (atEnd ? kFrames : 0)) < 1,
                           "speed %g, inertia %g: ended %d times, at %g", speed,
                           inertia, gEnded, gEndedAt * kRate);
                    EXPECT(isSilent(rig.mix(1000)), "heard after its end");
                    continue;
                }
                EXPECT(gEnded == 0 && !rig.engine.isScratched(h), "speed %g, "
                       "inertia %g: still scratched", speed, inertia);
                // From the edge on: nothing of the sound is missing.
                size_t first = 0;
                while (first < heard.size() && heard[first].frame < 0) ++first;
                const double edge = atEnd ? kFrames - 1 : 0;
                EXPECT(first < heard.size() &&
                           std::fabs(heard[first].frame - edge) < 3 + std::fabs(speed),
                       "speed %g, inertia %g: it comes back in at %g", speed, inertia,
                       first < heard.size() ? heard[first].frame : -1);
                EXPECT(first < 0.06 * kRate + inertia * std::fabs(speed) * kRate,
                       "speed %g, inertia %g: it comes back after %zu samples", speed,
                       inertia, first);
                const Heard& last = heard.back();
                EXPECT(last.level > 0.999 &&
                           std::fabs(last.frame + speed - rig.frame(h)) < 2.5 * std::fabs(speed) + 1,
                       "speed %g, inertia %g: at %g, the position is %g", speed,
                       inertia, last.frame, rig.frame(h));
            }
        }
    }
}

void testLastBlock() {
    std::puts("Test: a voice that is about to end when the finger lands does not");
    for (float speed : {1.0f, -1.0f}) {
        for (bool in3d : {false, true}) {
            Rig rig;
            SoLoud::Wav sound;
            load(sound, places());
            Soloud& engine = rig.engine;
            const double edge = speed > 0 ? kFrames : 0;
            SoLoud::handle h;
            if (in3d) {
                h = engine.play3d(sound, 0, 0, 1);
                engine.update3dAudio();
                engine.setReverse(h, speed < 0);
                engine.seek(h, (edge - speed * 600) / kRate);
            } else {
                h = start(rig, sound, {speed, edge - speed * 600});
            }
            // Its source has nothing more to give.
            rig.mix(540);
            if (in3d) {
                engine.setVolume(h, 0);
                engine.update3dAudio();
            }
            Drag drag(rig, h, [speed](double t) { return t < 0.4 ? 0 : -speed * (t - 0.4); });
            drag.mix(0.9);
            EXPECT(engine.isValidVoiceHandle(h) && gEnded == 0,
                   "speed %g, too far %d: it ends", speed, in3d);
            EXPECT(std::fabs(rig.frame(h) - edge) > 10000, "speed %g, too far %d: at %g",
                   speed, in3d, rig.frame(h));
            engine.setVolume(h, 1);
            engine.update3dAudio();
            drag.end(0);
            drag.mix(0.2);
            EXPECT(engine.isValidVoiceHandle(h) && !engine.isScratched(h),
                   "speed %g, too far %d: it does not go on", speed, in3d);
            rig.mix(30000);
            EXPECT(!engine.isValidVoiceHandle(h) && gEnded == 1,
                   "speed %g, too far %d: left, it does not end", speed, in3d);
        }
    }
}

void testLoop() {
    std::puts("Test: a voice that loops goes round under the finger, both ways");
    static constexpr unsigned int kFrom = 60000, kTo = 90000;
    for (float speed : {1.0f, -1.0f}) {
        for (double finger : {3.0, -2.0}) {
            for (unsigned int fade : {0u, 480u}) {
                Rig rig;
                SoLoud::Wav sound;
                load(sound, places());
                const SoLoud::handle h =
                    start(rig, sound, {speed, 75000, true, kFrom, kTo, fade});
                rig.mix(1024);
                Drag drag(rig, h, straight(finger));
                const std::vector<Heard> heard = hear(drag.mix(1.5));
                // How often the finger went round.
                const double now = drag.start() * kRate + finger * (drag.time() - 0.031) * kRate;
                const int rounds = static_cast<int>(std::fabs(
                    std::floor((now - kFrom) / (kTo - kFrom))));
                EXPECT(rounds >= 3 && std::abs(static_cast<int>(rig.engine.getLoopCount(h)) - rounds) <= 1,
                       "speed %g, finger %g: %u loops, not %d", speed, finger,
                       rig.engine.getLoopCount(h), rounds);
                double lowest = kFrames, highest = 0;
                double quiet = 1;
                for (size_t i = 12000; i + 2 < heard.size(); ++i) {
                    quiet = std::min(quiet, heard[i].level);
                    // Not at the wrap: a sample goes over frames of both ends.
                    bool wrap = false;
                    for (size_t k = i - 1; k < i + 3; ++k)
                        wrap = wrap || heard[k].frame < 0 || heard[k - 1].frame < 0 ||
                               std::fabs(heard[k].frame - heard[k - 1].frame) > 100;
                    if (wrap) continue;
                    lowest = std::min(lowest, heard[i].frame);
                    highest = std::max(highest, heard[i].frame);
                }
                const double margin = 4 * std::fabs(finger) + (fade == 0 ? 0 : fade * 0.03);
                EXPECT(lowest >= kFrom && lowest < kFrom + margin &&
                           highest < kTo && highest >= kTo - margin,
                       "speed %g, finger %g: heard from %g to %g", speed, finger,
                       lowest, highest);
                if (fade == 0)
                    EXPECT(quiet > 0.999, "speed %g, finger %g: level %g in the loop",
                           speed, finger, quiet);
                else
                    EXPECT(quiet < 0.02, "speed %g, finger %g: the loop does not fade, "
                           "level %g", speed, finger, quiet);
                EXPECT(steps(heard, 12000).level < 1.35 * std::fabs(finger) / 480,
                       "speed %g, finger %g, fade %u: the level steps by %g", speed,
                       finger, fade, steps(heard, 12000).level);
                const double inside = kFrom + std::fmod(std::fmod(now - kFrom, kTo - kFrom) +
                                                            (kTo - kFrom), kTo - kFrom);
                EXPECT(std::fabs(rig.frame(h) - inside) < 0.006 * kRate * std::fabs(finger),
                       "speed %g, finger %g: at %g, not %g", speed, finger,
                       rig.frame(h), inside);

                // On its own again it loops as before.
                drag.end(0.1);
                drag.mix(0.6);
                EXPECT(!rig.engine.isScratched(h), "speed %g, finger %g: still "
                       "scratched", speed, finger);
                const unsigned int loops = rig.engine.getLoopCount(h);
                const std::vector<Heard> after = hear(rig.mix(3 * (kTo - kFrom)));
                EXPECT(rig.engine.getLoopCount(h) == loops + 3,
                       "speed %g, finger %g: %u loops after it", speed, finger,
                       rig.engine.getLoopCount(h) - loops);
                quiet = 1;
                for (size_t i = 0; i < after.size(); ++i) {
                    quiet = std::min(quiet, after[i].level);
                    if (after[i].frame < 0) continue;
                    if (after[i].frame > kFrom - 2 && after[i].frame < kTo + 1) continue;
                    EXPECT(false, "speed %g, finger %g: frame %g is heard after it",
                           speed, finger, after[i].frame);
                    break;
                }
                EXPECT(fade == 0 ? quiet > 0.999 : quiet < 0.02,
                       "speed %g, finger %g, fade %u: level %g in the loops after it",
                       speed, finger, fade, quiet);
            }
        }
    }
}

void testLoopFade() {
    std::puts("Test: in the fade of its loop, a voice has the level of its place, under the finger and once it is left");
    static constexpr unsigned int kFrom = 60000, kTo = 90000, kFadeFrames = 7000;
    for (float speed : {1.0f, -1.0f}) {
        // The voice goes round the loop by itself first, or the finger takes it
        // round.
        for (bool itself : {true, false}) {
            for (double inertia : {0.0, 0.1}) {
                for (unsigned int resampler : kResamplers) {
                    Rig rig(resampler);
                    SoLoud::Wav sound;
                    load(sound, places());
                    const double ahead = itself ? 1000 : 5000;
                    const SoLoud::handle h =
                        start(rig, sound, {speed, speed > 0 ? kTo - ahead : kFrom + ahead,
                                           true, kFrom, kTo, kFadeFrames});
                    rig.mix(3000);
                    EXPECT(rig.engine.getLoopCount(h) == (itself ? 1 : 0), "%u loops",
                           rig.engine.getLoopCount(h));
                    // Up to 2880 frames on, and back a little: never still.
                    Drag drag(rig, h, [speed](double t) {
                        return speed * (0.06 * std::min(1.0, 5 * t) + 0.02 * std::sin(20 * t));
                    });
                    std::vector<float> out = drag.mix(0.5);
                    drag.end(inertia);
                    const std::vector<float> rest = drag.mix(1);
                    out.insert(out.end(), rest.begin(), rest.end());
                    EXPECT(!rig.engine.isScratched(h), "still scratched");
                    EXPECT(rig.engine.getLoopCount(h) >= 1, "never round the loop");
                    const std::vector<Heard> heard = hear(out);
                    double wrong = 0;
                    size_t at = 0, compared = 0;
                    for (size_t i = 960; i + 480 < heard.size(); ++i) {
                        // Not near a turn, where the disc is too slow to be at
                        // its full level, nor at a wrap.
                        bool slow = false;
                        for (size_t k = i - 480; k < i + 480; k += 32)
                            slow = slow || heard[k].frame < 0 ||
                                   std::fabs(heard[k].frame - heard[k - 1].frame) < 0.06;
                        if ((slow && i < 28800) || heard[i].frame < 0 || heard[i - 1].frame < 0 ||
                            std::fabs(heard[i].frame - heard[i - 1].frame) > 100)
                            continue;
                        const double x = heard[i].frame;
                        const double toEdge = std::min(x - kFrom + 1, kTo - x);
                        const double gain = std::min(1.0, toEdge / (kFadeFrames + 1));
                        ++compared;
                        if (std::fabs(heard[i].level - gain) > wrong) {
                            wrong = std::fabs(heard[i].level - gain);
                            at = i;
                        }
                    }
                    EXPECT(compared > 40000 && wrong < 0.002,
                           "speed %g, itself %d, inertia %g, resampler %u: at %g the "
                           "level is %g (sample %zu of %zu)", speed, itself, inertia,
                           resampler, heard[at].frame, heard[at].level, at, compared);
                    EXPECT(steps(heard).level < kFade, "speed %g, itself %d, inertia %g, "
                           "resampler %u: the level steps by %g", speed, itself,
                           inertia, resampler, steps(heard).level);
                }
            }
        }
    }
}

void testLoopFadeOfTheFirstTime() {
    std::puts("Test: a voice that comes to its loop region for the first time does not fade in there under the finger");
    static constexpr unsigned int kFrom = 60000, kTo = 90000, kFadeFrames = 7000;
    for (float speed : {1.0f, -1.0f}) {
        Rig rig;
        SoLoud::Wav sound;
        load(sound, places());
        // From before the region, or from its end.
        const SoLoud::handle h = start(rig, sound, {speed, speed > 0 ? 58000.0 : kTo - 1.0,
                                                    true, kFrom, kTo, kFadeFrames});
        std::vector<float> out = rig.mix(3000);
        const auto side = [speed](double x) { return speed > 0 ? x - kFrom : kTo - x; };
        // A little on, then to the middle of the region, and back round.
        Drag drag(rig, h, [speed](double t) {
            return speed * (t < 0.3 ? 0.2 * t : t < 0.8 ? 0.06 + (t - 0.3) : 0.56 - (t - 0.8));
        });
        const std::vector<float> rest = drag.mix(1.8);
        out.insert(out.end(), rest.begin(), rest.end());
        const std::vector<Heard> heard = hear(out);
        EXPECT(rig.engine.getLoopCount(h) == 1, "speed %g: %u loops", speed,
               rig.engine.getLoopCount(h));
        EXPECT(steps(heard, 100).level < kFade, "speed %g: the level steps by %g", speed,
               steps(heard, 100).level);
        // On the way in it is at its full level, on the way back in the fade.
        double in = 1, back = 1;
        for (size_t i = 3000 + 9600; i < heard.size(); ++i) {
            const double x = side(heard[i].frame);
            if (heard[i].frame < 0 || x < 1500 || x > 3000) continue;
            double& least = i < 3000 + 0.8 * kRate ? in : back;
            least = std::min(least, heard[i].level);
        }
        EXPECT(in > 0.999 && back < 0.3, "speed %g: level %g on the way in, %g on the way "
               "back", speed, in, back);
    }
}

void testBeforeTheRegion() {
    std::puts("Test: before its loop region, a voice goes down to the start of the sound and on at the end of the region");
    static constexpr unsigned int kFrom = 60000, kTo = 90000;
    Rig rig;
    SoLoud::Wav sound;
    load(sound, places());
    const SoLoud::handle h = start(rig, sound, {1, 20000, true, kFrom, kTo});
    rig.mix(1024);
    Drag drag(rig, h, straight(-1));
    const std::vector<Heard> heard = hear(drag.mix(0.8));
    double lowest = kFrames;
    size_t at = 0;
    for (size_t i = 1; i < heard.size() && at == 0; ++i) {
        if (heard[i].frame < 0) continue;
        if (heard[i].frame > kFrom)
            at = i;
        else
            lowest = std::min(lowest, heard[i].frame);
    }
    EXPECT(lowest < 2 && at > 0, "down to %g", lowest);
    EXPECT(at == 0 || heard[at].frame > kTo - 4, "on at %g", heard[at].frame);
    EXPECT(rig.engine.getLoopCount(h) == 1, "%u loops", rig.engine.getLoopCount(h));
}

void testRelease() {
    std::puts("Test: left, the voice goes on from where it is, and has its speed again after the time of the inertia");
    for (unsigned int resampler : kResamplers) {
        for (float speed : {1.0f, 0.4f, 1.7f, -1.0f, -0.8f}) {
            for (double thrown : {3.0, 0.0, -2.0}) {
                for (double inertia : {0.0, 0.05, 0.3}) {
                    for (bool filter : {false, true}) {
                        Rig rig(resampler);
                        Gain nothing;
                        SoLoud::Wav sound;
                        load(sound, places());
                        if (filter) sound.setFilter(0, &nothing);
                        const SoLoud::handle h =
                            start(rig, sound, {speed, 120000});
                        rig.mix(1024);
                        Drag drag(rig, h, straight(thrown));
                        drag.mix(0.3);
                        drag.end(inertia);
                        std::vector<float> out;
                        double back = 0;
                        while (rig.engine.isScratched(h) && back < 3) {
                            const std::vector<float> pass = drag.mix(0.005);
                            out.insert(out.end(), pass.begin(), pass.end());
                            back = static_cast<double>(out.size() / 2) / kRate;
                        }
                        // Up to here it is the disc, from here the resampler.
                        const size_t left = out.size() / 2;
                        const std::vector<float> rest = rig.mix(4800);
                        out.insert(out.end(), rest.begin(), rest.end());
                        const std::vector<Heard> heard = hear(out);
                        const auto fail = [&](const char* what, double a, double b) {
                            EXPECT(false, "resampler %u, speed %g, thrown at %g, "
                                   "inertia %g, filter %d: %s (%g, %g)", resampler,
                                   speed, thrown, inertia, filter, what, a, b);
                        };

                        const double takes = std::fabs(speed - thrown) * inertia;
                        ++gAssertions;
                        if (back < takes || back > takes + 0.075)
                            fail("the time it takes, and should", back, takes);

                        // No jump, not even where it is let go.
                        const double fastest =
                            std::max(std::fabs(thrown) * 1.05, std::fabs(double(speed)));
                        ++gAssertions;
                        if (steps(heard).place > fastest + 0.1 +
                                (resampler == Soloud::RESAMPLER_POINT ? 1 : 0))
                            fail("the place steps", steps(heard).place, fastest);
                        ++gAssertions;
                        if (steps(heard).level > kFade)
                            fail("the level steps", steps(heard).level, kFade);
                        // From a sample of the disc to those of the resampler.
                        const double whole = resampler == Soloud::RESAMPLER_POINT ? 1 : 0;
                        for (size_t i = left - 8; i < left + 8; ++i) {
                            const double step = heard[i].frame - heard[i - 1].frame;
                            ++gAssertions;
                            if (std::fabs(step - speed) > whole + 0.06)
                                fail("a step where it is let go, and the sample",
                                     step, static_cast<double>(i) - left);
                        }
                        // The position is what is heard.
                        ++gAssertions;
                        if (std::fabs(rig.frame(h) - heard.back().frame) >
                            3 * std::fabs(speed) + 1)
                            fail("the position, and what is heard", rig.frame(h),
                                 heard.back().frame);
                        ++gAssertions;
                        if (rig.engine.getRelativePlaySpeed(h) != speed ||
                            rig.engine.getReverse(h) != (speed < 0))
                            fail("the speed", rig.engine.getRelativePlaySpeed(h), speed);
                    }
                }
            }
        }
    }
}

void testFilter() {
    std::puts("Test: the filters of a voice hear what the finger does");
    for (unsigned int resampler : kResamplers) {
        Rig rig(resampler);
        Gain half(0.5f);
        SoLoud::Wav sound;
        load(sound, places());
        sound.setFilter(0, &half);
        const SoLoud::handle h = start(rig, sound, {1, 100000});
        std::vector<float> out = rig.mix(2000);
        Drag drag(rig, h, straight(1.5));
        std::vector<float> more = drag.mix(0.4);
        out.insert(out.end(), more.begin(), more.end());
        drag.end(0.1);
        more = drag.mix(0.4);
        out.insert(out.end(), more.begin(), more.end());
        double least = 1, most = 0;
        const std::vector<Heard> heard = hear(out);
        for (size_t i = 0; i < heard.size(); ++i) {
            // The resampler starts from silence, and where the finger lands the
            // disc stops first.
            if (i < 4 || (i >= 2000 && i < 2000 + kRate / 10)) continue;
            least = std::min(least, heard[i].level);
            most = std::max(most, heard[i].level);
        }
        EXPECT(least > 0.499 && most < 0.501, "resampler %u: levels from %g to %g",
               resampler, least, most);
    }
}

void testChangedUnderTheFinger() {
    std::puts("Test: what is set under the finger is what the voice has once it is left");
    Rig rig;
    SoLoud::Wav sound;
    load(sound, places());
    Soloud& engine = rig.engine;
    const SoLoud::handle h = start(rig, sound, {1, 120000});
    rig.mix(1024);
    {
        Drag drag(rig, h, straight(0.5));
        drag.mix(0.2);
        const double before = rig.frame(h);
        EXPECT(engine.setReverse(h, true) == SoLoud::SO_NO_ERROR, "refused");
        EXPECT(engine.getReverse(h) && engine.getRelativePlaySpeed(h) == -1, "speed %g",
               engine.getRelativePlaySpeed(h));
        EXPECT(rig.frame(h) == before, "turned at %g, it is at %g", before, rig.frame(h));
        const std::vector<Heard> heard = hear(drag.mix(0.2));
        EXPECT(rig.frame(h) > before && steps(heard).place < 0.7,
               "the finger does not move it any more");
        drag.end(0.05);
        drag.mix(0.3);
        const double from = rig.frame(h);
        rig.mix(4800);
        EXPECT(!engine.isScratched(h) && std::fabs(rig.frame(h) - from + 4800) < 1,
               "left, it went by %g", rig.frame(h) - from);
    }
    {
        Drag drag(rig, h, straight(0.5));
        drag.mix(0.2);
        EXPECT(engine.setRelativePlaySpeed(h, 1.5f) == SoLoud::SO_NO_ERROR, "refused");
        EXPECT(engine.getRelativePlaySpeed(h) == 1.5f, "speed %g",
               engine.getRelativePlaySpeed(h));
        drag.end(0);
        drag.mix(0.1);
        const double from = rig.frame(h);
        rig.mix(4800);
        EXPECT(!engine.isScratched(h) && std::fabs(rig.frame(h) - from - 7200) < 1.5,
               "left, it went by %g", rig.frame(h) - from);
    }
    // The finger comes back while the disc still slows down: it goes on from
    // where it is.
    {
        Drag drag(rig, h, straight(-3));
        drag.mix(0.3);
        drag.end(0.5);
        std::vector<float> out = drag.mix(0.3);
        EXPECT(engine.isScratched(h), "it is left too soon");
        const double from = rig.frame(h);
        Drag again(rig, h, still());
        EXPECT(std::fabs(again.start() * kRate - from) < 3 * 0.017 * kRate,
               "it stops at %g, from %g", again.start() * kRate, from);
        const std::vector<float> rest = again.mix(0.3);
        out.insert(out.end(), rest.begin(), rest.end());
        const Steps all = steps(hear(out));
        EXPECT(all.place < 3.2 && all.level < kFade, "steps of %g frames, and of %g "
               "in the level", all.place, all.level);
        EXPECT(std::fabs(rig.frame(h) - again.start() * kRate) < 0.01,
               "still at %g, not %g", rig.frame(h), again.start() * kRate);
    }
}

void testSeek() {
    std::puts("Test: a seek moves the sound under the finger");
    for (bool looping : {false, true}) {
        Rig rig;
        SoLoud::Wav sound;
        load(sound, places());
        const SoLoud::handle h =
            start(rig, sound, {1, 120000, looping, 100000, 150000});
        rig.mix(1024);
        Drag drag(rig, h, straight(1));
        drag.mix(0.3);
        const double before = rig.frame(h);
        EXPECT(rig.engine.seek(h, 130000.0 / kRate) == SoLoud::SO_NO_ERROR, "refused");
        EXPECT(std::fabs(rig.frame(h) - 130000) < 0.01, "at %g", rig.frame(h));
        const std::vector<Heard> heard = hear(drag.mix(0.2));
        // With the finger, which has not moved by the seek.
        const double went = 0.2 * kRate;
        EXPECT(std::fabs(heard.back().frame - 130000 - went) < 600,
               "looping %d: from %g to %g after the seek", looping, before,
               heard.back().frame);
        EXPECT(steps(heard).place < 1.2, "looping %d: steps of %g", looping,
               steps(heard).place);
        // Outside of the sound: at its edge.
        EXPECT(rig.engine.seek(h, 1e6) == SoLoud::SO_NO_ERROR, "refused");
        EXPECT(looping || rig.frame(h) == kFrames, "at %g", rig.frame(h));
        EXPECT(rig.engine.seek(h, -5) == SoLoud::SO_NO_ERROR && rig.frame(h) == 0,
               "at %g", rig.frame(h));
    }
}

void testUnheard() {
    std::puts("Test: a voice that is not heard goes with the finger too, in silence");
    enum Kind { kPaused, kInaudible, kTicking, kPausedBus };
    const char* const names[] = {"paused", "too far", "too far, ticking", "in a paused bus"};
    for (Kind kind : {kPaused, kInaudible, kTicking, kPausedBus}) {
        const char* const name = names[kind];
        Rig rig;
        SoLoud::Bus bus;
        SoLoud::Wav sound;
        load(sound, places());
        const SoLoud::handle busHandle =
            kind == kPausedBus ? playBus(rig, bus, Soloud::RESAMPLER_LINEAR) : 0;
        Soloud& engine = rig.engine;
        const bool in3d = kind == kInaudible || kind == kTicking;
        SoLoud::handle h;
        if (in3d) {
            h = engine.play3d(sound, 0, 0, 1);
            engine.setInaudibleBehavior(h, kind == kTicking, false);
            engine.update3dAudio();
            engine.seek(h, 100000.0 / kRate);
        } else {
            h = start(rig, sound, {1, 100000}, busHandle);
        }
        const double full = hear(rig.mix(4096)).back().level;
        const auto quiet = [&](bool on) {
            if (kind == kPaused) engine.setPause(h, on);
            if (kind == kPausedBus) engine.setPause(busHandle, on);
            if (!in3d) return;
            engine.setVolume(h, on ? 0.0f : 1.0f);
            engine.update3dAudio();
        };
        // A bus holds a block of its voices that it has not played.
        const double held = kind == kPausedBus ? kBusBlock : 0;
        quiet(true);
        rig.mix(8192);
        const double before = rig.frame(h);
        EXPECT((before > 110000) == (kind == kTicking), "%s: at %g", name, before);
        Drag drag(rig, h, straight(1.5));
        const double landed = drag.start() * kRate - before;
        EXPECT(landed > -4 && landed < 4 + (kind == kTicking ? 0.017 * kRate : held),
               "%s: it lands at %g, the voice is at %g", name, drag.start() * kRate,
               before);
        EXPECT(isSilent(drag.mix(0.5)), "%s: it is heard", name);
        // A voice out of the mix is where the last point is.
        const double late = drag.at() * kRate - rig.frame(h);
        EXPECT(late > 0 && late < 1.5 * (kind == kTicking ? 0.04 : 0.025) * kRate,
               "%s: %g frames late", name, late);
        quiet(false);
        const std::vector<Heard> heard = hear(drag.mix(0.3));
        const double lag = (drag.at() - heard.back().frame / kRate) / 1.5;
        EXPECT(std::fabs(heard.back().level - full) < 0.001 && lag > 0 &&
                   lag < 0.04 + held / kRate,
               "%s: heard again %g ms late, at the level %g", name, lag * 1000,
               heard.back().level);
        // The volume of a voice changes over a pass.
        EXPECT(kind == kPausedBus || steps(heard).level < (in3d ? 1.1 / kPass : kFade),
               "%s: the level steps by %g", name, steps(heard).level);

        // Left while it is out of the mix, it has its own speed at once.
        quiet(true);
        rig.mix(8192);
        const double at = rig.frame(h);
        drag.end(1);
        rig.mix(kind == kTicking ? 60000 : 8192);
        EXPECT(!engine.isScratched(h), "%s: it is still scratched", name);
        EXPECT(engine.isValidVoiceHandle(h), "%s: it is over", name);
        EXPECT(kind == kTicking || std::fabs(rig.frame(h) - at) < 0.2 * kRate,
               "%s: from %g to %g", name, at, rig.frame(h));
        quiet(false);
        const std::vector<Heard> after = hear(rig.mix(8192));
        EXPECT(std::fabs(after.back().level - full) < 0.001 &&
                   std::fabs(after.back().frame - after[after.size() - 2].frame - 1) < 0.05,
               "%s: it does not play again", name);
        EXPECT(std::fabs(after.back().frame + 1 - rig.frame(h)) < 3 + held,
               "%s: heard at %g, the position is %g", name, after.back().frame,
               rig.frame(h));
    }
}

void testDeviceStopped() {
    std::puts("Test: with nothing to play the device stops, and a paused voice goes "
              "with the finger all the same");
    for (unsigned int renderAhead : {0u, 2048u}) {
        for (bool inBus : {false, true}) {
            Rig rig(Soloud::RESAMPLER_LINEAR, renderAhead);
            Soloud& engine = rig.engine;
            SoLoud::Bus bus;
            SoLoud::Wav sound, silence;
            load(sound, places());
            load(silence, std::vector<float>(600, 0.0f));
            const SoLoud::handle busHandle =
                inBus ? playBus(rig, bus, Soloud::RESAMPLER_LINEAR) : 0;
            const SoLoud::handle h = start(rig, sound, {1, 100000}, busHandle);
            const SoLoud::handle paused = inBus ? busHandle : h;
            rig.mix(8192);
            // It is paused while the finger moves it, and is heard until then.
            Drag drag(rig, h, straight(1));
            drag.mix(0.3);
            engine.setPause(paused, true);
            rig.mix(1024);
            // Then nothing is mixed, and the finger goes on.
            double when = 1000 + drag.time();
            const auto moveTo = [&](double at) {
                EXPECT(engine.scratchTo(h, at, when += 0.016) == SoLoud::SO_NO_ERROR,
                       "refused");
                return std::fabs(rig.frame(h) - at * kRate);
            };
            for (double away : {0.35, 0.5, -0.3, 1.0, 0.95, 0.9}) {
                const double off = moveTo(drag.start() + away);
                EXPECT(off < 0.01, "ring %u, bus %d: %g frames from the finger",
                       renderAhead, inBus, off);
            }
            const double at = rig.frame(h);
            // A rollback of the ring leaves it there.
            if (rig.ring)
                EXPECT(engine.playScheduled(0, silence) != 0 && rig.frame(h) == at,
                       "bus %d: from %g to %g by a rollback", inBus, at, rig.frame(h));
            // Heard again, it is there already: it makes no sound on the way.
            engine.setPause(paused, false);
            const std::vector<float> out = rig.mix(8192);
            // The bus still had a block of its voices to play, after what the
            // ring has mixed already.
            const unsigned int before = renderAhead + (inBus ? 1024 : 0);
            const std::vector<float> rest(out.begin() + 2 * before, out.end());
            EXPECT(isSilent(rest), "ring %u, bus %d: it is heard on its way", renderAhead,
                   inBus);
            EXPECT(std::fabs(rig.frame(h) - at) < 0.01, "ring %u, bus %d: from %g to %g",
                   renderAhead, inBus, at, rig.frame(h));
            // And goes on with the finger, as any other. What is heard comes
            // out of the ring later.
            const double later = renderAhead > 0 ? renderAhead + kQuantum : 0;
            const std::vector<Heard> heard = hear(Drag(rig, h, straight(1)).mix(0.4));
            EXPECT(heard.back().level > 0.99 &&
                       std::fabs(heard.back().frame - at - 0.4 * kRate + later) < 3000,
                   "ring %u, bus %d: %g frames from %g, at the level %g", renderAhead, inBus,
                   heard.back().frame - at, at, heard.back().level);

            // Left there, it has its own speed.
            engine.setPause(paused, true);
            rig.mix(8192);
            double from = 0;
            EXPECT(engine.scratchBegin(h, &from) == SoLoud::SO_NO_ERROR, "refused");
            moveTo(from - 0.5);
            const double left = rig.frame(h);
            EXPECT(engine.scratchEnd(h, 1) == SoLoud::SO_NO_ERROR, "refused");
            EXPECT(!engine.isScratched(h) && std::fabs(rig.frame(h) - left) < 0.01,
                   "ring %u, bus %d: left at %g, and at %g then", renderAhead, inBus, left,
                   rig.frame(h));
            engine.setPause(paused, false);
            const std::vector<Heard> after = hear(rig.mix(8192));
            EXPECT(std::fabs(after.back().level - 1) < 0.001 &&
                       std::fabs(after.back().frame + 1 - rig.frame(h)) <
                           3 + (inBus ? kBusBlock : 0) + later &&
                       rig.frame(h) - left > 4096,
                   "ring %u, bus %d: heard at %g, the position is %g, it was left at %g",
                   renderAhead, inBus, after.back().frame, rig.frame(h), left);
        }
    }

    // Past its end, a voice ends once it plays again.
    Rig rig;
    SoLoud::Wav sound;
    load(sound, places());
    const SoLoud::handle h = start(rig, sound, {1, 100000});
    rig.mix(1024);
    rig.engine.setPause(h, true);
    double from = 0;
    rig.engine.scratchBegin(h, &from);
    rig.engine.scratchTo(h, from + 100, 0);
    EXPECT(rig.frame(h) == kFrames, "at %g", rig.frame(h));
    rig.engine.scratchEnd(h, 0);
    EXPECT(rig.engine.isValidVoiceHandle(h) && rig.frame(h) == kFrames, "at %g",
           rig.frame(h));
    rig.engine.setPause(h, false);
    rig.mix(4096);
    EXPECT(!rig.engine.isValidVoiceHandle(h) && gEnded == 1, "it has not ended");
}

void testNothingMixed() {
    std::puts("Test: a finger that moves for long while nothing is mixed is not lost");
    // The device has stopped by itself, or the browser has not let the page
    // play yet. The voice was heard when the finger landed, as it played or as
    // the disc went on after another touch, or was paused for a while since
    // then, or has never been heard.
    enum Before { HEARD, SPINNING, PAUSED, NEW };
    for (Before before : {HEARD, SPINNING, PAUSED, NEW}) {
        for (int touches : {1, 3, 100}) {
            for (int points : {10, 127, 128, 129, 1000}) {
                Rig rig;
                Soloud& engine = rig.engine;
                SoLoud::Wav sound;
                load(sound, places());
                const SoLoud::handle h = start(rig, sound, {1, 100000});
                if (before != NEW) rig.mix(4096);
                double when = 0;
                double at = 0;
                if (before == SPINNING) {
                    engine.scratchBegin(h, &at);
                    engine.scratchEnd(h, 10);
                    rig.mix(4096);
                }
                for (int touch = 0; touch < touches; ++touch) {
                    EXPECT(engine.scratchBegin(h, &at) == SoLoud::SO_NO_ERROR, "refused");
                    if (before == PAUSED && touch == 0) {
                        engine.setPause(h, true);
                        rig.mix(4096);
                        engine.scratchTo(h, at, when += 0.016);
                        engine.setPause(h, false);
                    }
                    for (int i = 0; i < points; ++i)
                        engine.scratchTo(h, at -= 0.5 / points, when += 0.016);
                    if (touch + 1 < touches) engine.scratchEnd(h, 0.1);
                }
                const std::vector<float> out = rig.mix(48000);
                EXPECT(std::fabs(rig.frame(h) - at * kRate) < 0.01,
                       "%d, %d touches of %d points: at %g, not %g", before, touches, points,
                       rig.frame(h), at * kRate);
                EXPECT(hear(out).back().level == 0, "%d, %d touches of %d points: it is heard",
                       before, touches, points);
                // It makes no sound on its way there, but to go on from one.
                EXPECT(before == HEARD || before == SPINNING || isSilent(out),
                       "%d, %d touches of %d points: it is heard on its way", before, touches,
                       points);
                // Left there, before anything is mixed.
                for (int i = 0; i < points; ++i)
                    engine.scratchTo(h, at += 0.5 / points, when += 0.016);
                engine.scratchEnd(h, 0);
                rig.mix(24000);
                const double went = rig.frame(h) - at * kRate;
                EXPECT(went > 12000 && went < 24001,
                       "%d, %d touches of %d points: %g frames from there", before, touches,
                       points, went);
            }
        }
    }
}

void testAppStopped() {
    std::puts("Test: a finger that leaves while the app is busy leaves the disc where it was, "
              "at the speed it had");
    for (double rate : {60.0, 120.0, 1000.0}) {
        for (double busy : {0.0, 0.03, 0.1, 0.25, 1.0}) {
            for (double speed : {1.0, 2.0, -1.5}) {
                for (double inertia : {0.0, 0.2}) {
                    Rig rig;
                    SoLoud::Wav sound;
                    load(sound, places());
                    const SoLoud::handle h =
                        start(rig, sound, {1, speed > 0 ? 40000.0 : 120000.0});
                    rig.mix(1024);
                    Drag drag(rig, h, straight(speed), {rate, 0.001, true});
                    drag.mix(0.3);
                    // The points of the meantime come in one go, with the end.
                    const double from = drag.time();
                    rig.mix(static_cast<unsigned int>(busy * kRate));
                    double at = drag.start() + speed * from;
                    for (double t = from; t < from + busy; t += 1 / rate) {
                        at = drag.start() + speed * t;
                        EXPECT(rig.engine.scratchTo(h, at, 1000 + t) == SoLoud::SO_NO_ERROR,
                               "a point is refused");
                    }
                    drag.end(inertia);
                    rig.mix(kRate);
                    // From there it goes on at the speed of the finger, which
                    // becomes the one of the voice. It has lost no more than
                    // the time it needs to go there.
                    const double takes = std::fabs(speed - 1) * inertia;
                    const double way = 1 + (speed - 1) * takes / 2;
                    const double off = rig.frame(h) / kRate - at - way;
                    EXPECT(off < 0.05 * std::fabs(speed) && off > -0.05 * std::fabs(speed) - 0.12,
                           "%g Hz, speed %g, inertia %g: busy for %g s, it is %g s off", rate,
                           speed, inertia, busy, off);
                }
            }
        }
    }
}

void testBus() {
    std::puts("Test: a voice of a bus goes with the finger as any other");
    for (unsigned int resampler : kResamplers) {
        Rig rig;
        SoLoud::Bus bus;
        SoLoud::Wav sound;
        load(sound, places());
        const SoLoud::handle busHandle = playBus(rig, bus, resampler);
        const SoLoud::handle h = start(rig, sound, {1, 100000}, busHandle);
        rig.mix(5000);
        Drag drag(rig, h, straight(2));
        std::vector<float> out = drag.mix(0.5);
        // A bus reads its voices a block at a time.
        const double lag = (drag.at() - hear(out).back().frame / kRate) / 2;
        EXPECT(lag > 0 && lag < 0.036 + 2.0 * 512 / kRate, "resampler %u: %g ms late",
               resampler, lag * 1000);
        drag.end(0.1);
        const std::vector<float> rest = drag.mix(0.5);
        out.insert(out.end(), rest.begin(), rest.end());
        const Steps all = steps(hear(out));
        EXPECT(all.place < 2.2 + (resampler == Soloud::RESAMPLER_POINT ? 1 : 0) &&
                   all.level < kFade,
               "resampler %u: steps of %g frames, and of %g in the level", resampler,
               all.place, all.level);
        EXPECT(!rig.engine.isScratched(h), "still scratched");
        // It does not go on by itself between two blocks of the bus.
        Drag again(rig, h, still());
        again.mix(0.2);
        const double at = rig.frame(h);
        for (int i = 0; i < 20; ++i) {
            rig.mix(100, 100);
            EXPECT(rig.frame(h) == at, "resampler %u: still at %g, not %g", resampler,
                   rig.frame(h), at);
        }
    }
}

// The largest sample of a tone between `from` and `to` seconds of the source,
// played by a finger that goes at `speed`.
double toneHeard(double tone, double speed, float sourceRate, unsigned int rate) {
    Rig rig(Soloud::RESAMPLER_LINEAR, 0, rate);
    std::vector<float> data(2 * static_cast<size_t>(sourceRate * 6));
    for (size_t i = 0; i < data.size(); ++i)
        data[i] = 0.5f * std::sin(static_cast<float>(
                             std::fmod(tone * double(i % (data.size() / 2)) / sourceRate, 1.0) *
                             2 * 3.14159265358979));
    SoLoud::Wav sound;
    load(sound, data, 2, sourceRate);
    const SoLoud::handle h = start(rig, sound, {1, -1});
    rig.mix(512);
    Drag drag(rig, h, straight(speed));
    drag.mix(0.25);
    const std::vector<float> out = drag.mix(0.1);
    double sum = 0;
    for (float sample : out) sum += double(sample) * sample;
    return std::sqrt(2 * sum / out.size()) / 0.5;
}

void testRates() {
    std::puts("Test: the speed is the pitch, at any rate of the sound and of the output, and what is too high for it does not come back lower");
    for (float sourceRate : {8000.0f, 44100.0f, 96000.0f}) {
        for (unsigned int rate : {22050u, 48000u}) {
            // As loud as it is, at any speed the output can play it.
            for (double speed : {0.3, 1.0, 2.0, 6.0}) {
                const double level = toneHeard(300, speed, sourceRate, rate);
                EXPECT(level > 0.9 && level < 1.02, "%g Hz in %u Hz at %g: level %g",
                       sourceRate, rate, speed, level);
            }
        }
    }
    // 9 kHz at 8 times the speed are 72 kHz.
    const double folded = toneHeard(9000, 8, 44100, 48000);
    EXPECT(folded < 0.2, "a tone out of range is heard at the level %g", folded);
}

void testFastest() {
    std::puts("Test: nothing goes faster than 16 times the speed, whatever the finger does");
    for (double speed : {40.0, -300.0, 1e7}) {
        Rig rig;
        SoLoud::Wav sound;
        load(sound, places());
        const SoLoud::handle h = start(rig, sound, {1, 130000, true, 1000, 250000});
        rig.mix(1024);
        Drag drag(rig, h, straight(speed));
        double before = -1;
        double most = 0;
        for (const Heard& sample : hear(drag.mix(0.5))) {
            // Without the wraps.
            const double step = std::fabs(sample.frame - before);
            if (sample.frame >= 0 && before >= 0 && step < 1000)
                most = std::max(most, step);
            before = sample.frame;
        }
        EXPECT(most > 15 && most < 16.5, "finger %g: %g frames a sample", speed, most);
        // The finger is far away: the disc goes on for a quarter of a second at
        // the most, and has its speed again after the time of the inertia.
        drag.end(0.01);
        drag.mix(0.6);
        EXPECT(!rig.engine.isScratched(h), "finger %g: still scratched", speed);
    }
}

void testRefused() {
    std::puts("Test: what cannot be scratched is refused, and so is what a scratched voice cannot do");
    Rig rig;
    Soloud& engine = rig.engine;
    SoLoud::Wav sound;
    load(sound, places());
    double at = -7;

    Generated generated;
    const SoLoud::handle made = engine.play(generated);
    rig.mix(512);
    EXPECT(engine.scratchBegin(made, &at) == SoLoud::NOT_IMPLEMENTED && at == -7,
           "a source without its sound in memory");
    EXPECT(!engine.isScratched(made), "a refused voice is scratched");

    const SoLoud::handle stretched = start(rig, sound, {1, -1});
    engine.setPreservePitch(stretched, true);
    rig.mix(512);
    EXPECT(engine.scratchBegin(stretched, &at) == SoLoud::NOT_IMPLEMENTED,
           "a voice that keeps its pitch");
    engine.setPreservePitch(stretched, false);
    EXPECT(engine.scratchBegin(stretched, &at) == SoLoud::SO_NO_ERROR,
           "a voice that does not keep its pitch any more");
    EXPECT(engine.setPreservePitch(stretched, true) != SoLoud::SO_NO_ERROR,
           "a scratched voice keeps its pitch");

    const SoLoud::handle repeated =
        engine.playScheduled(0, sound, 1, 0, 0, 1, false, 0, 0, -1, -1, 1.0);
    rig.mix(512);
    EXPECT(repeated != 0 &&
               engine.scratchBegin(repeated, &at) == SoLoud::NOT_IMPLEMENTED,
           "a voice that repeats");

    EXPECT(engine.scratchBegin(12345, &at) == SoLoud::INVALID_PARAMETER, "no voice");
    const SoLoud::handle h = start(rig, sound, {1, -1});
    engine.stop(h);
    rig.mix(2048);
    EXPECT(engine.scratchBegin(h) == SoLoud::INVALID_PARAMETER, "a stopped voice");
    EXPECT(engine.scratchTo(h, 1, 1) == SoLoud::SO_NO_ERROR &&
               engine.scratchEnd(h, 1) == SoLoud::SO_NO_ERROR && !engine.isScratched(h),
           "a voice that is over is an error");

    const SoLoud::handle v = start(rig, sound, {1, 100000});
    rig.mix(512);
    // Without a finger, nothing.
    EXPECT(engine.scratchTo(v, 0, 0) == SoLoud::SO_NO_ERROR &&
               engine.scratchEnd(v, 0) == SoLoud::SO_NO_ERROR, "refused");
    rig.mix(512);
    EXPECT(std::fabs(rig.frame(v) - 101024) < 0.01 && !engine.isScratched(v),
           "at %g", rig.frame(v));

    Drag drag(rig, v, still());
    const double inf = std::numeric_limits<double>::infinity();
    for (double bad : {kNaN, inf, -inf})
        EXPECT(engine.scratchTo(v, bad, 0) == SoLoud::INVALID_PARAMETER, "to %g", bad);
    for (double bad : {inf, -inf})
        EXPECT(engine.scratchTo(v, 1, bad) == SoLoud::INVALID_PARAMETER, "at %g", bad);
    for (double bad : {kNaN, inf, -1.0})
        EXPECT(engine.scratchEnd(v, bad) == SoLoud::INVALID_PARAMETER, "inertia %g", bad);
    drag.mix(0.2);
    EXPECT(engine.isScratched(v) && std::fabs(rig.frame(v) - drag.start() * kRate) < 0.01,
           "what is refused moves it");
    // The second time there is no finger to take off.
    engine.scratchEnd(v, 0);
    engine.scratchEnd(v, 100);
    engine.scratchTo(v, 0, 0);
    rig.mix(4800);
    EXPECT(!engine.isScratched(v), "still scratched");
}

void testGroup() {
    std::puts("Test: the voices of a group go as far as each other, each from where it is");
    Rig rig;
    Soloud& engine = rig.engine;
    SoLoud::Wav sound;
    Generated generated;
    load(sound, places());
    const SoLoud::handle a = start(rig, sound, {1, 100000});
    const SoLoud::handle b = start(rig, sound, {1, 200000});
    const SoLoud::handle over = start(rig, sound, {1, 100000});
    const SoLoud::handle other = engine.play(generated);
    const SoLoud::handle group = engine.createVoiceGroup();
    engine.addVoiceToGroup(group, a);
    engine.addVoiceToGroup(group, b);
    engine.addVoiceToGroup(group, over);
    engine.stop(over);
    rig.mix(1024);
    Drag drag(rig, group, straight(-1));
    EXPECT(std::fabs(drag.start() * kRate - 101024) < 0.017 * kRate, "it lands at %g",
           drag.start() * kRate);
    drag.mix(0.5);
    EXPECT(rig.frame(a) < 90000 && std::fabs(rig.frame(b) - rig.frame(a) - 100000) < 0.1,
           "at %g and %g", rig.frame(a), rig.frame(b));
    engine.addVoiceToGroup(group, other);
    double at = 0;
    EXPECT(engine.scratchBegin(group, &at) == SoLoud::NOT_IMPLEMENTED,
           "one that cannot is no error");
    EXPECT(engine.isScratched(a) && engine.isScratched(b), "those that can are left");
    drag.end(0);
    rig.mix(4800);
    EXPECT(!engine.isScratched(a) && !engine.isScratched(b), "still scratched");
    const SoLoud::handle nobody = engine.createVoiceGroup();
    at = -7;
    EXPECT(engine.scratchBegin(nobody, &at) == SoLoud::SO_NO_ERROR && at == -7,
           "a group without voices");
}

// ---- Render-ahead ring -----------------------------------------------------

// A scratch read from the ring, a third of its passes rolled back by a silent
// voice that starts at the playhead.
std::vector<float> renderRing(unsigned int resampler, bool looping, bool events) {
    Rig rig(resampler, kRenderAhead);
    SoLoud::Wav sound, silence;
    load(sound, places());
    load(silence, std::vector<float>(600, 0.0f));
    Start s{0.9f, 100000};
    if (looping) s = {0.9f, 100000, true, 90000, 110000, 300};
    const SoLoud::handle h = start(rig, sound, s);
    std::vector<float> out = rig.mix(4096);
    int step = 0;
    const auto between = [&] {
        if (events && ++step % 3 == 1)
            EXPECT(rig.engine.playScheduled(0, silence) != 0, "no silence");
    };
    const auto add = [&](const std::vector<float>& more) {
        out.insert(out.end(), more.begin(), more.end());
    };
    Drag drag(rig, h, [](double t) {
        return t < 0.6 ? 0.2 * std::sin(12 * t) : 0.2 * std::sin(7.2) + (t - 0.6) * 1.5;
    });
    add(drag.mix(0.5, between));
    rig.engine.setRelativePlaySpeed(h, -1.4f);
    add(drag.mix(0.5, between));
    drag.end(0.1);
    add(drag.mix(0.8, between));
    Drag again(rig, h, straight(2));
    add(again.mix(0.2, between));
    rig.engine.seek(h, 101000.0 / kRate);
    add(again.mix(0.2, between));
    again.end(0);
    add(again.mix(0.4, between));
    EXPECT(!rig.engine.isScratched(h), "still scratched");
    return out;
}

void testRollback() {
    std::puts("Test: a rollback of the render-ahead ring mixes a scratched voice to the same samples");
    for (unsigned int resampler : kResamplers) {
        for (bool looping : {false, true}) {
            const std::vector<float> plain = renderRing(resampler, looping, false);
            const std::vector<float> rolled = renderRing(resampler, looping, true);
            // A re-mix goes into the ring with a crossfade from what was
            // there: with the same samples, only its rounding is left.
            size_t at = 0;
            while (at < plain.size() && std::fabs(plain[at] - rolled[at]) <= 1e-7f) ++at;
            EXPECT(at == plain.size(), "resampler %u, looping %d: sample %zu, %g "
                   "instead of %g", resampler, looping, at / 2, rolled[at], plain[at]);
            // A seek changes the level in the fade of a loop.
            const Steps all = steps(hear(plain), 4096);
            EXPECT(looping || all.level < kFade, "resampler %u: the level steps by %g",
                   resampler, all.level);
        }
    }
}

void testPointsAfterARollback() {
    std::puts("Test: with the render-ahead ring, points that come after a rollback make no jump");
    Rig rig(Soloud::RESAMPLER_LINEAR, kRenderAhead);
    SoLoud::Wav sound, silence;
    load(sound, places());
    load(silence, std::vector<float>(600, 0.0f));
    const SoLoud::handle h = start(rig, sound, {1, 100000});
    rig.mix(4096);
    double at = 0;
    EXPECT(rig.engine.scratchBegin(h, &at) == SoLoud::SO_NO_ERROR, "refused");
    std::vector<float> out;
    double next = 0;
    for (int pass = 0; pass < 300; ++pass) {
        const double now = pass * double(kPass) / kRate;
        if (pass % 5 == 2)
            EXPECT(rig.engine.playScheduled(0, silence) != 0, "no silence");
        for (; next <= now; next += 1.0 / 60)
            rig.engine.scratchTo(h, at + next, next);
        const std::vector<float> read = rig.mix(kPass);
        out.insert(out.end(), read.begin(), read.end());
    }
    const std::vector<Heard> heard = hear(out);
    double least = 2, most = 0;
    for (size_t i = 24000; i < heard.size(); ++i) {
        const double step = heard[i].frame - heard[i - 1].frame;
        least = std::min(least, step);
        most = std::max(most, step);
    }
    EXPECT(least > 0.6 && most < 1.4, "the finger goes at 1, the sound at %g to %g",
           least, most);
    EXPECT(steps(heard, 24000).level < 1e-3, "the level steps by %g",
           steps(heard, 24000).level);
}

// ---- Anything goes ---------------------------------------------------------

void testRandomUse() {
    std::puts("Test: whatever is done to it, a scratched voice stays within its sound, and ends once it is left");
    for (unsigned int seed = 0; seed < 250; ++seed) {
        std::mt19937 random(seed);
        const auto pick = [&](int n) {
            return static_cast<int>(random() % static_cast<unsigned int>(n));
        };
        const auto uniform = [&](double from, double to) {
            return std::uniform_real_distribution<double>(from, to)(random);
        };
        const unsigned int channels = 1 + pick(6);
        const unsigned int frames = 1 + pick(pick(2) ? 200 : 30000);
        const float rate = pick(2) ? kRate : float(pick(2) ? 8000 : 176400);
        Rig rig(kResamplers[pick(3)], seed % 3 == 0 ? kRenderAhead : 0);
        Gain nothing;
        SoLoud::Bus bus;
        SoLoud::Wav sound;
        std::vector<float> data(static_cast<size_t>(frames) * channels);
        for (float& sample : data) sample = float(uniform(-0.1, 0.1));
        load(sound, data, channels, rate);
        const double length = frames / rate;
        Soloud& engine = rig.engine;
        const SoLoud::handle busHandle =
            pick(2) ? playBus(rig, bus, kResamplers[pick(3)]) : 0;
        const bool region = pick(2);
        const SoLoud::handle h = engine.playScheduled(
            0, sound, 1, 0, busHandle, float(uniform(-2, 2)), pick(2), 0, 0,
            region ? pick(int(frames)) : -1, region ? pick(int(frames) + 200) : -1);
        bool ok = true;
        double finger = 0, clock = 0;
        for (int step = 0; ok && step < 100 && engine.isValidVoiceHandle(h); ++step) {
            const double at = uniform(-0.1, 1.2 * length);
            switch (pick(24)) {
                case 0: engine.setReverse(h, pick(2)); break;
                case 1: engine.setRelativePlaySpeed(h, float(uniform(-3, 3))); break;
                case 2: engine.fadeRelativePlaySpeed(h, float(uniform(-3, 3)), uniform(0, 0.1)); break;
                case 3: engine.oscillateRelativePlaySpeed(h, float(uniform(-2, 2)), float(uniform(-2, 2)), uniform(0, 0.1)); break;
                case 4: engine.seek(h, at); break;
                case 5: engine.setLooping(h, pick(2)); break;
                case 6: engine.setLoopPoint(h, at); break;
                case 7: engine.setLoopEndPoint(h, at + uniform(0, 0.5)); break;
                case 8: engine.setLoopFadeTime(h, uniform(0, 0.1)); break;
                case 9: engine.setPauseWithFade(h, pick(2), 0.02); break;
                case 10: engine.addVoiceFilter(h, 0, &nothing); break;
                case 11: engine.removeVoiceFilter(h, 0); break;
                case 12: engine.setVolume(h, float(pick(2))); break;
                case 13: engine.setPreservePitch(h, pick(2)); break;
                case 14: case 15: engine.scratchBegin(h, &finger); break;
                case 16: engine.scratchEnd(h, pick(3) ? uniform(0, 0.2) : 0); break;
                case 17: engine.scratchTo(h, uniform(-1e8, 1e8), uniform(-1e3, 1e3)); break;
                default:
                    finger += uniform(-1, 1) * (pick(4) ? 0.05 : 5);
                    engine.scratchTo(h, finger, pick(4) ? clock : kNaN);
                    break;
            }
            const unsigned int mixed = 1 + pick(1500);
            clock += double(mixed) / kRate;
            for (float sample : rig.mix(mixed, 1 + pick(512)))
                ok = ok && std::fabs(sample) <= 1.0f;
            const double position = engine.getStreamPosition(h);
            const double most = length + 6.0 * 3 * kQuantum / kRate;
            ok = ok && position >= 0 && (position <= most || engine.getLooping(h));
            EXPECT(ok, "seed %u, step %d: at %g of %g", seed, step, position, length);
        }
        if (!engine.isValidVoiceHandle(h)) continue;
        engine.scratchEnd(h, 0.01);
        engine.setPause(h, false);
        engine.setLooping(h, false);
        engine.setRelativePlaySpeed(h, pick(2) ? 1.0f : -1.0f);
        engine.setVolume(h, 1);
        // Thrown out of its sound at 16 times the speed, with the most inertia,
        // it takes 3.4 seconds to come back.
        rig.mix(static_cast<unsigned int>((length + 4) * kRate));
        EXPECT(!engine.isValidVoiceHandle(h), "seed %u: the voice does not end, at "
               "%g of %g, scratched %d, speed %g", seed, engine.getStreamPosition(h),
               length, engine.isScratched(h), engine.getRelativePlaySpeed(h));
    }
}

}  // namespace

int main() {
    testTouch();
    testFollow();
    testLongBlocks();
    testBackAndForth();
    testStop();
    testEdges();
    testLeftOutside();
    testLastBlock();
    testLoop();
    testLoopFade();
    testLoopFadeOfTheFirstTime();
    testBeforeTheRegion();
    testRelease();
    testFilter();
    testChangedUnderTheFinger();
    testSeek();
    testUnheard();
    testDeviceStopped();
    testNothingMixed();
    testAppStopped();
    testBus();
    testRates();
    testFastest();
    testRefused();
    testGroup();
    testRollback();
    testPointsAfterARollback();
    testRandomUse();
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
