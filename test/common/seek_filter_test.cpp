// A seek with a filter on the sound (issue #650): the audio from before the
// seek that the filter still holds must not be heard after it. A pitch shift
// plays its input 120 ms late, a parametric EQ and a bass boost up to their
// FFT window, a limiter its look-ahead, a flanger mixes in its delay line. On
// a pull stream, whose voice pauses until the data of the target arrives, that
// piece of old audio was heard on its own when the voice resumed.
//
// The sound has a 500 Hz tone up to 5 s and a 3 kHz tone from there on. It
// plays the first part, is moved to the second, and no 500 Hz may be heard
// from then on, while the 3 kHz must be. Each filter is set to hold as much
// audio as it can.
//
//   playing  A seek while the sound plays.
//   fade     A seek between a fade out and a fade in (seek(fade:) in Dart).
//   paused   A seek of a paused sound, which is then resumed.
//   pull     A seek of a pull stream, whose data comes 0.2 s later.
//   tails    The tail of an echo and of a reverb is not audio that a filter
//            holds back: it goes on after the seek.
//   others   The parameters of the filter, and its instance on another voice
//            of the sound, are left alone.
//
// Each scenario starts its own engine and mixes it by hand, with the device
// kept off and render-ahead off. Needs no audio device and no assets.
//
//   ./test/common/seek_filter_test.sh [--asan] [scenario]
#include "bindings.h"
#include "enums.h"
#include "filters/limiter.h"
#include "filters/parametric_eq_filter.h"
#include "filters/pitch_shift_filter.h"
#include "player.h"
#include "soloud_flangerfilter.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// The plugin's global player, from bindings.cpp.
extern "C" std::unique_ptr<Player> &player;

namespace {
constexpr int kAuto = 4; // setPullBufferStream() takes the format as an int.
constexpr unsigned int kRate = 44100;
constexpr unsigned int kBlock = 256;
constexpr double kBlockTime = static_cast<double>(kBlock) / kRate;
constexpr size_t kChunk = 64 * 1024;
// Blocks between a request of the pull stream and its answer: 0.2 s.
constexpr int kLatency = 35;

constexpr double kOldTone = 500, kNewTone = 3000;
constexpr double kChange = 5.0, kSeconds = 10.0;
constexpr float kTarget = 7.0f;

int gAssertions = 0;
int gFailures = 0;
#define EXPECT(cond, ...)                                                      \
    do {                                                                       \
        ++gAssertions;                                                         \
        if (!(cond)) {                                                         \
            ++gFailures;                                                       \
            std::printf("  FAIL: ");                                           \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
        }                                                                      \
    } while (0)

int64_t gEngineId = 4171;

void onVoiceEnded(unsigned int *h) { std::free(h); }
void onFileLoaded(enum PlayerErrors *e, char *n, unsigned int *h,
                  uint64_t *t) {
    (void)e; (void)n; (void)h; (void)t;
}
void onStateChanged(enum PlayerStateEvents *s) { std::free(s); }

struct Request {
    uint64_t offset;
    int due;
};
std::mutex gMutex;
std::deque<Request> gRequests;
int gNow = 0; // blocks mixed

void onMoreData(uint64_t offset) {
    std::lock_guard<std::mutex> lock(gMutex);
    gRequests.push_back({offset, gNow + kLatency});
}

/// A stereo 32-bit float WAV file with the two tones.
const std::vector<unsigned char> &wavFile() {
    static const std::vector<unsigned char> file = [] {
        const size_t frames = static_cast<size_t>(kSeconds * kRate);
        const uint32_t size = static_cast<uint32_t>(frames * 8);
        std::vector<unsigned char> data(44 + size);
        auto put = [&](size_t offset, uint32_t value, int count) {
            for (int i = 0; i < count; ++i)
                data[offset + i] = (value >> (8 * i)) & 255;
        };
        std::memcpy(data.data(), "RIFF", 4); put(4, size + 36, 4);
        std::memcpy(data.data() + 8, "WAVEfmt ", 8); put(16, 16, 4);
        put(20, 3, 2); put(22, 2, 2); put(24, kRate, 4); put(28, kRate * 8, 4);
        put(32, 8, 2); put(34, 32, 2);
        std::memcpy(data.data() + 36, "data", 4); put(40, size, 4);
        for (size_t i = 0; i < frames; ++i) {
            const double time = static_cast<double>(i) / kRate;
            const float sample = static_cast<float>(
                0.4 * std::sin(2 * M_PI * time *
                               (time < kChange ? kOldTone : kNewTone)));
            std::memcpy(data.data() + 44 + i * 8, &sample, 4);
            std::memcpy(data.data() + 48 + i * 8, &sample, 4);
        }
        return data;
    }();
    return file;
}

/// The amplitude of [tone] in the left channel of a block.
double levelOf(const float *block, double tone) {
    double re = 0, im = 0;
    for (unsigned int i = 0; i < kBlock; ++i) {
        const double window = 1 - std::cos(2 * M_PI * i / kBlock);
        const double angle = 2 * M_PI * tone * i / kRate;
        re += window * block[i * 2] * std::cos(angle);
        im += window * block[i * 2] * std::sin(angle);
    }
    return 2 * std::sqrt(re * re + im * im) / kBlock;
}

struct Case {
    const char *name;
    FilterType type;
    /// The parameters set before the sound plays, by id.
    std::vector<std::pair<int, float>> params;
};

/// The filters that play their input late, as late as they can.
const std::vector<Case> &delaying() {
    static const std::vector<Case> all = {
        {"pitchShift", PitchShiftFilter, {}},
        {"parametricEq", ParametricEQFilter, {}},
        {"parametricEq, window 4096", ParametricEQFilter, {{1, 4096}}},
        {"bassboost", BassboostFilter, {}},
        {"flanger", FlangerFilter, {}},
        // At its default 10 Hz, so deep a sweep bends the new tone down to
        // the old one by itself.
        {"flanger, delay 100 ms",
         FlangerFilter,
         {{SoLoud::FlangerFilter::DELAY, 0.1f},
          {SoLoud::FlangerFilter::FREQ, 0.1f}}},
        {"limiter", LimiterFilter, {}},
        {"limiter, look-ahead 200 ms",
         LimiterFilter,
         {{Limiter::ATTACK_TIME, 200}}},
    };
    return all;
}

/// What was heard of a tone.
struct Tone {
    double ms = 0;   ///< for how long, above 2% of full scale
    double peak = 0; ///< how loud at most
};
struct Heard {
    Tone before, after;
};

/// A play and an unpause start the device, also from a delivery: it would mix a
/// buffer of its own before the test stops it. It never starts here, and the
/// test is the only mixer.
void mixAlone() {
    stopAudioDevice(1);
    player->soloud.mBackendResumeFunc = [](SoLoud::Soloud *) {
        return static_cast<SoLoud::result>(SoLoud::SO_NO_ERROR);
    };
}

/// An engine mixed by hand, and the sound with the filter of [filter].
struct Session {
    unsigned int hash = 0;
    unsigned int voice = 0;

    Session(const Case &filter, bool pull) {
        prepareEngineInit(gEngineId);
        EXPECT(initEngine(-1, kRate, 2048, 2, 1, 0, 0) == PlayerErrors::noError,
               "engine init");
        mixAlone();
        setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged,
                             gEngineId++);
        {
            std::lock_guard<std::mutex> lock(gMutex);
            gRequests.clear();
            gNow = 0;
        }
        const std::vector<unsigned char> &file = wavFile();
        if (pull) {
            EXPECT(setPullBufferStream(&hash, 1u << 20, 0.75, kRate, 2, kAuto,
                                       file.size(), nullptr, nullptr,
                                       onMoreData, nullptr) ==
                       PlayerErrors::noError,
                   "pull stream setup");
        } else {
            char name[] = "two tones";
            EXPECT(loadMem(name, const_cast<unsigned char *>(file.data()),
                           static_cast<int>(file.size()), 1, &hash) ==
                       PlayerErrors::noError,
                   "loadMem");
        }
        EXPECT(addFilter(hash, 0, filter.type, -1) == PlayerErrors::noError,
               "%s: addFilter", filter.name);
        voice = play(filter);
    }
    ~Session() { dispose(); }

    /// Starts a voice of the sound with the parameters of [filter].
    unsigned int play(const Case &filter, float volume = 1.0f) {
        unsigned int handle = 0;
        EXPECT(::play(hash, 0, volume, 0, true, false, 0, 0, -1, -1, 1,
                      &handle) == PlayerErrors::noError,
               "play");
        for (const auto &param : filter.params)
            EXPECT(setFilterParams(handle, 0, filter.type, param.first,
                                   param.second) == PlayerErrors::noError,
                   "%s: parameter %d", filter.name, param.first);
        setPause(handle, false);
        return handle;
    }

    /// Answers the requests of the pull stream that are due.
    void feed() {
        const std::vector<unsigned char> &file = wavFile();
        for (;;) {
            Request request;
            {
                std::lock_guard<std::mutex> lock(gMutex);
                if (gRequests.empty() || gRequests.front().due > gNow) return;
                request = gRequests.front();
                gRequests.pop_front();
            }
            if (request.offset >= file.size()) continue;
            const size_t size = std::min<size_t>(
                kChunk, file.size() - static_cast<size_t>(request.offset));
            addPullBufferDataStream(hash, file.data() + request.offset,
                                    static_cast<unsigned int>(size),
                                    request.offset);
        }
    }

    /// Mixes [seconds] and measures both tones, [newTone] being the one to
    /// look for after the seek.
    Heard listen(double seconds, double newTone = kNewTone) {
        Heard heard;
        float block[kBlock * 2];
        const int blocks = static_cast<int>(std::ceil(seconds / kBlockTime));
        for (int i = 0; i < blocks; ++i) {
            feed();
            player->soloud.mix(block, kBlock);
            {
                std::lock_guard<std::mutex> lock(gMutex);
                ++gNow;
            }
            add(heard.before, levelOf(block, kOldTone));
            add(heard.after, levelOf(block, newTone));
        }
        return heard;
    }
    static void add(Tone &tone, double level) {
        if (level > 0.02) tone.ms += kBlockTime * 1000;
        tone.peak = std::max(tone.peak, level);
    }
};

/// Plays the sound of each filter that delays it, moves it with [seekIt], and
/// checks that nothing from before the seek is heard.
void nothingOld(const char *how, bool pull,
                const std::function<void(Session &)> &seekIt) {
    for (const Case &filter : delaying()) {
        Session session(filter, pull);
        const Heard start = session.listen(1.5);
        EXPECT(start.before.peak > 0.1, "%s: the sound should play, peak %.3f",
               filter.name, start.before.peak);
        seekIt(session);
        // The data of the pull stream takes about 0.6 s to come.
        const Heard heard = session.listen(pull ? 2.1 : 1.5);
        std::printf("  %-28s old tone %3.0f ms (peak %.3f), new tone %4.0f ms "
                    "(peak %.3f)\n",
                    filter.name, heard.before.ms, heard.before.peak,
                    heard.after.ms, heard.after.peak);
        EXPECT(heard.before.ms == 0,
               "%s, %s: %.0f ms from before the seek were heard, at %.3f",
               filter.name, how, heard.before.ms, heard.before.peak);
        // Late by the delay of the filter and the wait for the data.
        EXPECT(heard.after.ms > 900 && heard.after.peak > 0.1,
               "%s, %s: the sound should play on from the target: %.0f ms, "
               "peak %.3f",
               filter.name, how, heard.after.ms, heard.after.peak);
    }
}

void move(unsigned int voice) {
    EXPECT(seek(voice, kTarget) == PlayerErrors::noError, "seek");
}

void playing() {
    std::printf("playing: a seek while the sound plays\n");
    nothingOld("playing", false, [](Session &s) { move(s.voice); });
}

void faded() {
    std::printf("fade: a seek between two fades\n");
    nothingOld("fade", false, [](Session &s) {
        // As Player::seekFadeOut() and seekFadeIn() do with the device on.
        player->soloud.fadeOutAndHold(s.voice, 0.05);
        for (int i = 0; i < 100 && getFadeOutTimeLeft(s.voice) > 0; ++i)
            s.listen(kBlockTime);
        EXPECT(getFadeOutTimeLeft(s.voice) == 0, "the fade out should end");
        move(s.voice);
        player->soloud.fadeIn(s.voice, 0.05);
    });
}

void paused() {
    std::printf("paused: a seek of a paused sound, then resumed\n");
    nothingOld("paused", false, [](Session &s) {
        setPause(s.voice, true);
        s.listen(0.1);
        move(s.voice);
        s.listen(0.1);
        setPause(s.voice, false);
    });
}

void pull() {
    std::printf("pull: a seek of a pull stream, which waits for its data\n");
    nothingOld("pull", true, [](Session &s) { move(s.voice); });
}

void tails() {
    std::printf("tails: an echo and a reverb ring on after the seek\n");
    for (const Case &filter : {Case{"echo", EchoFilter, {}},
                               Case{"freeverb", FreeverbFilter, {}}}) {
        Session session(filter, false);
        session.listen(1.5);
        move(session.voice);
        const Heard heard = session.listen(1.5);
        std::printf("  %-28s old tone %4.0f ms\n", filter.name,
                    heard.before.ms);
        EXPECT(heard.before.ms > 100,
               "%s: its tail should go on after the seek, was heard for %.0f "
               "ms",
               filter.name, heard.before.ms);
        EXPECT(heard.after.peak > 0.1, "%s: the sound should play on",
               filter.name);
    }
}

void others() {
    std::printf("others: the parameters and the other voices stay\n");
    const Case octave = {"pitchShift",
                         PitchShiftFilter,
                         {{PitchShift::SHIFT, 2.0f}}};
    {
        Session session(octave, false);
        session.listen(1.0);
        move(session.voice);
        const Heard heard = session.listen(1.0, kNewTone * 2);
        float shift = 0;
        EXPECT(getFilterParams(session.voice, 0, PitchShiftFilter,
                               PitchShift::SHIFT, &shift) ==
                       PlayerErrors::noError &&
                   shift == 2.0f,
               "the shift should still be 2, is %.3f", shift);
        EXPECT(heard.after.ms > 700 && heard.after.peak > 0.1,
               "the sound should still be an octave higher: %.0f ms, peak "
               "%.3f",
               heard.after.ms, heard.after.peak);
    }
    {
        // The first voice is silent, the second is heard.
        const Case shift = {"pitchShift", PitchShiftFilter, {}};
        Session session(shift, false);
        setVolume(session.voice, 0.0f);
        session.play(shift);
        session.listen(1.0);
        move(session.voice);
        const Heard heard = session.listen(1.0);
        EXPECT(heard.before.ms > 990,
               "the other voice should play on without a gap, was heard for "
               "%.0f ms of 1000",
               heard.before.ms);
    }
}
} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&](const char *name) {
        return only.empty() || only == name;
    };

    if (want("playing")) playing();
    if (want("fade")) faded();
    if (want("paused")) paused();
    if (want("pull")) pull();
    if (want("tails")) tails();
    if (want("others")) others();

    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures ? 1 : 0;
}
