// A stream that runs out of data with a filter on the sound (issue #650). The
// voice waits for the data, paused, and the source fades to the gap; but a
// filter may still hold that fade, and the audio before it: a pitch shift
// plays its input 120 ms late, a limiter its look-ahead, a parametric EQ its
// FFT window. Paused at once, the voice was cut with a click, and what the
// filter held was heard on its own when the data came back. The tail of an
// echo was cut the same way. The voice must play what its filters hold, then
// fade, and only then leave the mix, while for its listener it is paused, at
// the end of its data, from the start.
//
// The streams have a 500 Hz tone in the first second, which is all they get,
// and a 1500 Hz tone from there on.
//
//   gap       The data runs out and comes back much later, for a pull stream
//             and for a buffer stream (preserved and released), with each
//             filter, with blocks shorter and longer than the source's, and at
//             half the speed. No step in the output may be larger than those of
//             the tones, nothing of the first tone may be heard once the data
//             is back, the position holds at the end of the data, and
//             buffering starts and ends once.
//   comeback  The data comes back while the voice still plays what the filter
//             holds: it just plays on.
//   little    Too little data to resume comes meanwhile: the voice must not
//             play it yet.
//   pause     A pause by the user meanwhile, with a fade and without, holds
//             when the data comes back.
//   seek      A seek back meanwhile does as without a filter.
//   stop      A stop meanwhile, with a fade and without, and the end of the
//             data, end the voice.
//   end       A sound that ends, not only a stream: it must play what the
//             filter still holds, with no click, and end right after that. Its
//             position must not run past its end, and a pause and a seek must
//             work until then.
//   last_fade A seek during the fade of 5 ms that ends such a sound: it fails,
//             as once the sound has ended, and the fade goes on uncut. A seek
//             of a group still moves the other sounds.
//
// Each scenario starts its own engine and mixes it by hand, with the device
// kept off and render-ahead off. Needs no audio device and no assets.
//
//   ./test/common/starved_filter_test.sh [--asan] [scenario]
#include "bindings.h"
#include "enums.h"
#include "filters/limiter.h"
#include "player.h"
#include "soloud_flangerfilter.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// The plugin's global player, from bindings.cpp.
extern "C" std::unique_ptr<Player> &player;

namespace {
// The exports take these as plain ints.
constexpr int kPreserved = 0, kReleased = 1, kPcmF32 = 0;
constexpr unsigned int kRate = 44100;
constexpr double kOldTone = 500, kNewTone = 1500;
// The data delivered at first, and the length of the streams, in seconds.
constexpr double kGap = 1.0, kSeconds = 4.0;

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

int64_t gEngineId = 4271;

void onVoiceEnded(unsigned int, double) {}
void onFileLoaded(enum PlayerErrors *e, char *n, unsigned int *h,
                  uint64_t *t) {
    (void)e; (void)n; (void)h; (void)t;
}
void onStateChanged(enum PlayerStateEvents *s) { std::free(s); }

std::mutex gMutex;
/// The last offset the pull stream asked for, -1 once answered.
int64_t gRequest = -1;
int gStarts = 0, gEnds = 0;

void onMoreData(uint64_t offset) {
    std::lock_guard<std::mutex> lock(gMutex);
    gRequest = static_cast<int64_t>(offset);
}
void onBuffering(bool isBuffering, unsigned int handle, double time) {
    (void)handle; (void)time;
    std::lock_guard<std::mutex> lock(gMutex);
    ++(isBuffering ? gStarts : gEnds);
}

/// The mono PCM of the streams.
const std::vector<float> &samples() {
    static const std::vector<float> all = [] {
        std::vector<float> pcm(static_cast<size_t>(kSeconds * kRate));
        for (size_t i = 0; i < pcm.size(); ++i) {
            const double time = static_cast<double>(i) / kRate;
            pcm[i] = static_cast<float>(
                0.5 * std::sin(2 * M_PI * time *
                               (time < kGap ? kOldTone : kNewTone)));
        }
        return pcm;
    }();
    return all;
}

struct Case {
    const char *name;
    /// The filter of the sound, or -1 for none.
    int type;
    /// The parameters set before the sound plays, by id.
    std::vector<std::pair<int, float>> params;
    /// It adds a tail, which may go on after the gap.
    bool tail = false;
};

const Case kNone = {"no filter", -1, {}};
const Case kPitchShift = {"pitchShift", PitchShiftFilter, {}};

const std::vector<Case> &cases() {
    static const std::vector<Case> all = {
        kNone,
        kPitchShift,
        {"parametricEq", ParametricEQFilter, {}},
        {"parametricEq, window 4096", ParametricEQFilter, {{1, 4096}}},
        {"bassboost", BassboostFilter, {}},
        {"flanger, delay 100 ms",
         FlangerFilter,
         {{SoLoud::FlangerFilter::DELAY, 0.1f},
          {SoLoud::FlangerFilter::FREQ, 0.1f}}},
        {"limiter, look-ahead 200 ms",
         LimiterFilter,
         {{Limiter::ATTACK_TIME, 200}}},
        {"echo", EchoFilter, {}, true},
        {"freeverb", FreeverbFilter, {}, true},
    };
    return all;
}

enum class Kind { Pull, Preserved, Released };
const char *nameOf(Kind kind) {
    return kind == Kind::Pull        ? "pull"
           : kind == Kind::Preserved ? "preserved"
                                     : "released";
}

/// A play and an unpause start the device, also from a delivery: it would mix a
/// buffer of its own before the test stops it. It never starts here, and the
/// test is the only mixer.
void mixAlone() {
    stopAudioDevice(1);
    player->soloud.mBackendResumeFunc = [](SoLoud::Soloud *) {
        return static_cast<SoLoud::result>(SoLoud::SO_NO_ERROR);
    };
}

/// What was mixed.
struct Heard {
    double step = 0;             ///< the largest one between two frames
    double before = 0, after = 0; ///< the loudest each tone was
};

/// An engine mixed by hand, and a stream that has had the first second of its
/// data, with a filter.
struct Session {
    unsigned int hash = 0;
    unsigned int voice = 0;
    const Kind kind;
    const unsigned int block;
    const float speed;
    float last = 0;

    Session(const Case &filter, Kind aKind, unsigned int aBlock = 512,
            float aSpeed = 1)
        : kind(aKind), block(aBlock), speed(aSpeed) {
        prepareEngineInit(gEngineId);
        EXPECT(initEngine(-1, kRate, 2048, 2, 1, 0, 0) == PlayerErrors::noError,
               "engine init");
        mixAlone();
        setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged,
                             gEngineId++);
        {
            std::lock_guard<std::mutex> lock(gMutex);
            gRequest = -1;
            gStarts = gEnds = 0;
        }
        const size_t bytes = samples().size() * sizeof(float);
        EXPECT((kind == Kind::Pull
                    ? setPullBufferStream(&hash, 2u << 20, 0.75, kRate, 1,
                                          kPcmF32, bytes, onBuffering, nullptr,
                                          onMoreData, nullptr)
                    : setBufferStream(
                          &hash, bytes,
                          kind == Kind::Preserved ? kPreserved : kReleased, 0.3,
                          kRate, 1, kPcmF32, onBuffering, nullptr)) ==
                   PlayerErrors::noError,
               "stream setup");
        if (filter.type >= 0)
            EXPECT(addFilter(hash, 0, static_cast<FilterType>(filter.type),
                             -1) == PlayerErrors::noError,
                   "%s: addFilter", filter.name);
        EXPECT(::play(hash, 0, 1.0f, 0, true, false, 0, 0, -1, -1, 1, &voice) ==
                   PlayerErrors::noError,
               "play");
        for (const auto &param : filter.params)
            EXPECT(setFilterParams(voice, 0,
                                   static_cast<FilterType>(filter.type),
                                   param.first,
                                   param.second) == PlayerErrors::noError,
                   "%s: parameter %d", filter.name, param.first);
        setRelativePlaySpeed(voice, speed);
        give(0, kGap);
        setPause(voice, false);
    }
    ~Session() { dispose(); }

    /// Delivers the audio from [from] to [to], in seconds.
    void give(double from, double to) {
        const size_t first = static_cast<size_t>(std::lround(from * kRate));
        const size_t end = static_cast<size_t>(std::lround(to * kRate));
        const unsigned char *data =
            reinterpret_cast<const unsigned char *>(samples().data() + first);
        const unsigned int size =
            static_cast<unsigned int>((end - first) * sizeof(float));
        if (kind == Kind::Pull)
            addPullBufferDataStream(hash, data, size, first * sizeof(float));
        else
            addAudioDataStream(hash, data, size);
    }

    /// The engine's voice, or null once it has ended. The test is the only
    /// mixer, so it needs no lock.
    SoLoud::AudioSourceInstance *instance() const {
        const int slot = player->soloud.getVoiceFromHandle_internal(voice);
        return slot < 0 ? nullptr : player->soloud.mVoice[slot];
    }
    /// Whether the voice has left the mix.
    bool outOfMix() const {
        const SoLoud::AudioSourceInstance *inst = instance();
        return inst == nullptr ||
               (inst->mFlags & SoLoud::AudioSourceInstance::PAUSED);
    }

    void mix(Heard &heard) {
        std::vector<float> out(block * 2);
        player->soloud.mix(out.data(), block);
        for (unsigned int i = 0; i < block; ++i) {
            heard.step = std::max<double>(heard.step,
                                          std::fabs(out[i * 2] - last));
            last = out[i * 2];
        }
        tone.insert(tone.end(), out.begin(), out.end());
        while (tone.size() >= kWindow * 2) {
            heard.before = std::max(heard.before, levelOf(kOldTone * speed));
            heard.after = std::max(heard.after, levelOf(kNewTone * speed));
            tone.erase(tone.begin(), tone.begin() + kWindow * 2);
        }
    }
    Heard mixFor(double seconds) {
        Heard heard;
        tone.clear();
        for (double time = 0; time < seconds;
             time += static_cast<double>(block) / kRate)
            mix(heard);
        return heard;
    }
    /// Mixes until the voice says that it is paused: the data ran out.
    Heard mixToTheGap() {
        Heard heard;
        tone.clear();
        for (int i = 0; i < 2000 && getPause(voice) == 0; ++i) mix(heard);
        EXPECT(getPause(voice) == 1, "the voice should wait for data, paused");
        return heard;
    }

  private:
    static constexpr unsigned int kWindow = 512;
    std::vector<float> tone;

    /// The amplitude of a tone in the first kWindow frames of [tone].
    double levelOf(double frequency) const {
        double re = 0, im = 0;
        for (unsigned int i = 0; i < kWindow; ++i) {
            const double window = 1 - std::cos(2 * M_PI * i / kWindow);
            const double angle = 2 * M_PI * frequency * i / kRate;
            re += window * tone[i * 2] * std::cos(angle);
            im += window * tone[i * 2] * std::sin(angle);
        }
        return 2 * std::sqrt(re * re + im * im) / kWindow;
    }
};

int starts() { std::lock_guard<std::mutex> lock(gMutex); return gStarts; }
int ends() { std::lock_guard<std::mutex> lock(gMutex); return gEnds; }

void holds(const Session &s, const char *name, double at = kGap) {
    // A released stream forgets its audio: its position is always 0.
    if (s.kind == Kind::Released) at = 0;
    const double position = getPosition(s.voice);
    EXPECT(std::fabs(position - at) < 1.0 / kRate,
           "%s, %s: the position should be %.6f s, is %.6f s", nameOf(s.kind),
           name, at, position);
}

void gapOf(const Case &filter, Kind kind, unsigned int block, float speed) {
    Session s(filter, kind, block, speed);
    s.mixFor(0.4 / speed);
    const Heard steady = s.mixFor(0.4 / speed);
    EXPECT(steady.before > 0.02, "%s: the sound should play, peak %.3f",
           filter.name, steady.before);
    const int startsBefore = starts(), endsBefore = ends();

    Heard into = s.mixToTheGap();
    holds(s, filter.name);
    EXPECT(starts() == startsBefore + 1, "%s, %s: buffering started %d times",
           nameOf(kind), filter.name, starts() - startsBefore);
    const Heard rest = s.mixFor(1.5);
    into.step = std::max(into.step, rest.step);
    holds(s, filter.name);
    EXPECT(getPause(s.voice) == 1 && s.outOfMix(),
           "%s, %s: the voice should be out of the mix", nameOf(kind),
           filter.name);
    EXPECT(starts() == startsBefore + 1 && ends() == endsBefore,
           "%s, %s: buffering should go on: %d starts, %d ends", nameOf(kind),
           filter.name, starts() - startsBefore, ends() - endsBefore);

    s.give(kGap, kSeconds);
    EXPECT(getPause(s.voice) == 0, "%s, %s: the data should resume the voice",
           nameOf(kind), filter.name);
    EXPECT(ends() == endsBefore + 1, "%s, %s: buffering ended %d times",
           nameOf(kind), filter.name, ends() - endsBefore);
    const Heard back = s.mixFor(0.6 / speed);
    const Heard later = s.mixFor(0.4 / speed);
    std::printf("  %-9s %4u x%.1f %-27s steps: %.4f steady, %.4f into the gap; "
                "%.4f out of it, %.4f steady; first tone after it %.3f\n",
                nameOf(kind), block, speed, filter.name, steady.step, into.step,
                back.step, later.step, back.before);
    EXPECT(into.step < steady.step * 1.5,
           "%s, %s: the sound is cut into the gap, by %.4f", nameOf(kind),
           filter.name, into.step);
    EXPECT(back.step < std::max(steady.step, later.step) * 1.5,
           "%s, %s: the sound is cut out of the gap, by %.4f", nameOf(kind),
           filter.name, back.step);
    if (!filter.tail)
        EXPECT(back.before < 0.02,
               "%s, %s: audio from before the gap is heard after it, at %.3f",
               nameOf(kind), filter.name, back.before);
    EXPECT(later.after > 0.02, "%s, %s: the sound should play on, peak %.3f",
           nameOf(kind), filter.name, later.after);
}

void gap() {
    std::printf("gap: the data runs out, and comes back later\n");
    for (const Kind kind : {Kind::Pull, Kind::Preserved, Kind::Released})
        for (const Case &filter : cases()) gapOf(filter, kind, 512, 1);
    for (const Kind kind : {Kind::Pull, Kind::Preserved}) {
        for (const unsigned int block : {147u, 2048u})
            gapOf(kPitchShift, kind, block, 1);
        gapOf(kPitchShift, kind, 512, 0.5f);
    }
}

void comeback() {
    std::printf("comeback: the data comes back while the filter still plays\n");
    for (const Kind kind : {Kind::Pull, Kind::Preserved, Kind::Released}) {
        Session s(kPitchShift, kind);
        s.mixFor(0.4);
        const Heard steady = s.mixFor(0.4);
        Heard heard = s.mixToTheGap();
        const int startsBefore = starts(), endsBefore = ends();
        s.mix(heard);
        s.mix(heard);
        EXPECT(!s.outOfMix(), "%s: the voice should still be in the mix",
               nameOf(kind));
        s.give(kGap, kSeconds);
        EXPECT(getPause(s.voice) == 0 && ends() == endsBefore + 1,
               "%s: the data should resume the voice", nameOf(kind));
        const Heard back = s.mixFor(0.6);
        const Heard later = s.mixFor(0.4);
        EXPECT(std::max(heard.step, back.step) <
                   std::max(steady.step, later.step) * 1.5,
               "%s: the sound is cut, by %.4f", nameOf(kind),
               std::max(heard.step, back.step));
        // Nothing of the first second is lost.
        EXPECT(back.before > 0.1 && later.after > 0.1,
               "%s: the sound should play on: %.3f, then %.3f", nameOf(kind),
               back.before, later.after);
        EXPECT(starts() == startsBefore && ends() == endsBefore + 1,
               "%s: buffering should have ended once", nameOf(kind));
        if (kind != Kind::Released) {
            const double position = getPosition(s.voice);
            EXPECT(position > kGap + 0.95 && position < kGap + 1.05,
                   "%s: the position should go on from the gap, is %.3f s",
                   nameOf(kind), position);
        }
    }
}

void little() {
    std::printf("little: too little data to resume comes meanwhile\n");
    for (const Kind kind : {Kind::Pull, Kind::Preserved, Kind::Released}) {
        Session s(kPitchShift, kind);
        Heard heard = s.mixToTheGap();
        const int endsBefore = ends();
        s.mix(heard);
        s.give(kGap, kGap + 0.1);
        EXPECT(getPause(s.voice) == 1, "%s: the voice should still wait",
               nameOf(kind));
        const Heard rest = s.mixFor(0.5);
        holds(s, "little");
        EXPECT(rest.after < 0.02 && s.outOfMix() && ends() == endsBefore,
               "%s: the new data should wait, was heard at %.3f", nameOf(kind),
               rest.after);
        s.give(kGap + 0.1, kSeconds);
        EXPECT(getPause(s.voice) == 0, "%s: the data should resume the voice",
               nameOf(kind));
        EXPECT(s.mixFor(0.5).after > 0.1, "%s: the sound should play on",
               nameOf(kind));
    }
}

void pause() {
    std::printf("pause: the user pauses the voice meanwhile\n");
    for (const Kind kind : {Kind::Pull, Kind::Preserved, Kind::Released}) {
        for (const bool faded : {false, true}) {
            Session s(kPitchShift, kind);
            s.mixFor(0.4);
            const Heard steady = s.mixFor(0.4);
            Heard heard = s.mixToTheGap();
            s.mix(heard);
            // The export fades only with the device on: the engine's part of
            // it, then, with the flags of the user's pause.
            if (faded) {
                player->soloud.setPauseWithFade(s.voice, true, 0.01);
                const Heard fade = s.mixFor(0.04);
                EXPECT(fade.step < steady.step * 1.5,
                       "%s: the fade cuts the sound, by %.4f", nameOf(kind),
                       fade.step);
                EXPECT(s.outOfMix(), "%s: the fade should end in 10 ms",
                       nameOf(kind));
            }
            setPause(s.voice, true);
            holds(s, "pause");
            s.give(kGap, kSeconds);
            s.mixFor(0.3);
            holds(s, "pause");
            EXPECT(getPause(s.voice) == 1 && s.outOfMix(),
                   "%s: the pause of the user should hold", nameOf(kind));
            setPause(s.voice, false);
            EXPECT(getPause(s.voice) == 0, "%s: the user resumes the voice",
                   nameOf(kind));
            EXPECT(s.mixFor(0.5).after > 0.1, "%s: the sound should play on",
                   nameOf(kind));
        }
        // Resumed by the user with no data yet, the voice goes on waiting.
        Session s(kPitchShift, kind);
        Heard heard = s.mixToTheGap();
        const int startsBefore = starts();
        setPause(s.voice, true);
        setPause(s.voice, false);
        s.mixFor(0.5);
        holds(s, "resumed");
        EXPECT(getPause(s.voice) == 1 && s.outOfMix(),
               "%s: the voice should wait again", nameOf(kind));
        if (kind == Kind::Pull)
            EXPECT(starts() == startsBefore, "it is the same wait");
        s.give(kGap, kSeconds);
        EXPECT(getPause(s.voice) == 0, "%s: the data should resume the voice",
               nameOf(kind));
    }
}

void seeks() {
    std::printf("seek: the voice is moved back meanwhile\n");
    for (const Kind kind : {Kind::Pull, Kind::Preserved}) {
        int paused[2] = {};
        double position[2] = {};
        for (const bool filtered : {false, true}) {
            Session s(filtered ? kPitchShift : kNone, kind);
            Heard heard = s.mixToTheGap();
            s.mix(heard);
            EXPECT(getFadeOutTimeLeft(s.voice) == 0,
                   "%s: nothing fades yet, so a seek need not wait",
                   nameOf(kind));
            EXPECT(seek(s.voice, 0.3f) == PlayerErrors::noError, "seek");
            s.mixFor(0.3);
            paused[filtered] = getPause(s.voice);
            position[filtered] = getPosition(s.voice);
        }
        std::printf("  %-9s without a filter: paused %d at %.3f s; with: "
                    "paused %d at %.3f s\n",
                    nameOf(kind), paused[0], position[0], paused[1],
                    position[1]);
        EXPECT(paused[0] == paused[1] &&
                   std::fabs(position[0] - position[1]) < 0.001,
               "%s: the filter should make no difference", nameOf(kind));
    }
}

void stops() {
    std::printf("stop: the voice ends meanwhile\n");
    for (const Kind kind : {Kind::Pull, Kind::Preserved, Kind::Released}) {
        for (const int how : {0, 1, 2}) {
            // A pull stream ends with the data its size declares.
            if (how == 2 && kind == Kind::Pull) continue;
            Session s(kPitchShift, kind);
            s.mixFor(0.4);
            const Heard steady = s.mixFor(0.4);
            Heard heard = s.mixToTheGap();
            s.mix(heard);
            if (how == 0) stop(s.voice);
            if (how == 1) player->soloud.stopWithFade(s.voice, 0.01);
            if (how == 2) setDataIsEnded(s.hash);
            // With the end of the data, the filter still plays what it holds.
            const Heard rest = s.mixFor(how == 2 ? 0.2 : 0.1);
            EXPECT(s.instance() == nullptr, "%s, %d: the voice should end",
                   nameOf(kind), how);
            if (how > 0)
                EXPECT(rest.step < steady.step * 1.5,
                       "%s, %d: the sound is cut, by %.4f", nameOf(kind), how,
                       rest.step);
        }
    }
}

/// A 1 s mono WAV of the first tone, which fades out over its last 50 ms.
std::vector<unsigned char> fadedWav() {
    const uint32_t size = kRate * 4;
    std::vector<unsigned char> data(44 + size);
    auto put = [&](size_t offset, uint32_t value, int count) {
        for (int i = 0; i < count; ++i)
            data[offset + i] = (value >> (8 * i)) & 255;
    };
    std::memcpy(data.data(), "RIFF", 4); put(4, size + 36, 4);
    std::memcpy(data.data() + 8, "WAVEfmt ", 8); put(16, 16, 4);
    put(20, 3, 2); put(22, 1, 2); put(24, kRate, 4); put(28, kRate * 4, 4);
    put(32, 4, 2); put(34, 32, 2);
    std::memcpy(data.data() + 36, "data", 4); put(40, size, 4);
    for (unsigned int i = 0; i < kRate; ++i) {
        const double left = static_cast<double>(kRate - i) / kRate;
        const float sample =
            samples()[i] * static_cast<float>(std::min(1.0, left / 0.05));
        std::memcpy(data.data() + 44 + i * 4, &sample, 4);
    }
    return data;
}

/// A session that plays, instead of its stream, the sound of fadedWav().
struct Faded : Session {
    std::vector<unsigned char> wav = fadedWav();

    explicit Faded(const Case &filter, unsigned int aBlock = 512,
                   float aSpeed = 1)
        : Session(kNone, Kind::Preserved, aBlock, aSpeed) {
        stop(voice);
        char name[] = "faded";
        EXPECT(loadMem(name, wav.data(), static_cast<int>(wav.size()), 1,
                       &hash) == PlayerErrors::noError,
               "loadMem");
        if (filter.type >= 0)
            EXPECT(addFilter(hash, 0, static_cast<FilterType>(filter.type),
                             -1) == PlayerErrors::noError,
                   "%s: addFilter", filter.name);
        EXPECT(::play(hash, 0, 1.0f, 0, true, false, 0, 0, -1, -1, 1, &voice) ==
                   PlayerErrors::noError,
               "play");
        for (const auto &param : filter.params)
            setFilterParams(voice, 0, static_cast<FilterType>(filter.type),
                            param.first, param.second);
        setRelativePlaySpeed(voice, speed);
        setPause(voice, false);
        last = 0;
    }
    /// Mixes a block, and adds what it lasts to [time].
    void mixOne(Heard &heard, double &time) {
        mix(heard);
        time += static_cast<double>(block) / kRate;
    }
};

/// [late]: the seconds of the sound the filter holds at most. The filter works
/// at the rate of the source, so at [speed] they take late / speed to play.
void endOf(const Case &filter, double late, unsigned int block = 512,
           float speed = 1) {
    Faded s(filter, block, speed);
    Heard steady, rest;
    double time = 0, position = 0, backwards = 0;
    while (time < 0.8 / speed) s.mixOne(steady, time);
    while (s.instance() != nullptr && time < 4) {
        s.mixOne(rest, time);
        if (s.instance() == nullptr) break;
        const double now = getPosition(s.voice);
        backwards = std::max(backwards, position - now);
        position = now;
    }
    s.mixFor(0.05); // a cut shows in the silence after it
    rest.step = std::max<double>(rest.step, std::fabs(s.last));
    std::printf("  %4u x%.1f %-27s ended after %.3f s; steps: %.4f while "
                "playing, %.4f at the end\n",
                block, speed, filter.name, time, steady.step, rest.step);
    EXPECT(s.instance() == nullptr, "%s: the voice should end", filter.name);
    EXPECT(rest.step < steady.step * 1.5,
           "%s: the end of the sound is cut, by %.4f", filter.name, rest.step);
    // After what the filter holds, up to two blocks of the source and of the
    // mixer, and the fade.
    const double margin = (2 * 512 / speed + 2 * block) / kRate + 0.005;
    const double least = (1 + late * 0.9) / speed;
    const double most = (1 + late) / speed + margin;
    EXPECT(time > least && time < most,
           "%s: the voice should end between %.3f and %.3f s, not at %.3f",
           filter.name, least, most, time);
    EXPECT(position <= 1 + (filter.type < 0 ? margin : 1.0 / kRate) &&
               backwards == 0,
           "%s: the position should stop at the end, 1 s, is %.6f s",
           filter.name, position);
}

void end() {
    std::printf("end: a sound ends while its filter holds the rest of it\n");
    const double lates[] = {0, 0.12, 1024.0 / kRate, 4096.0 / kRate,
                            256.0 / kRate, 0.1, 0.2, 0, 0};
    const std::vector<Case> &all = cases();
    for (size_t i = 0; i < all.size(); ++i) endOf(all[i], lates[i]);
    for (const unsigned int block : {147u, 2048u})
        endOf(kPitchShift, 0.12, block);
    endOf(kPitchShift, 0.12, 512, 0.5f);

    // Until it ends, the voice is as any other.
    const double inTail = 1.06;
    {
        Faded s(kPitchShift);
        Heard heard;
        double time = 0;
        while (time < inTail) s.mixOne(heard, time);
        setPause(s.voice, true);
        s.mixFor(0.5);
        EXPECT(s.instance() != nullptr && getPause(s.voice) == 1,
               "a pause should hold the voice");
        setPause(s.voice, false);
        const Heard rest = s.mixFor(0.15);
        EXPECT(rest.before > 0.02 && s.instance() == nullptr,
               "resumed, the voice should play the rest and end: %.3f",
               rest.before);
    }
    {
        Faded s(kPitchShift);
        Heard heard;
        double time = 0;
        while (time < inTail) s.mixOne(heard, time);
        EXPECT(seek(s.voice, 0.5f) == PlayerErrors::noError, "seek");
        s.mixFor(0.4);
        const double position = getPosition(s.voice);
        EXPECT(std::fabs(position - 0.9) < 0.02,
               "moved back, the voice should play on from there, is at %.3f s",
               position);
        s.mixFor(0.3);
        EXPECT(s.instance() == nullptr, "and end again");
    }
    {
        Faded s(kPitchShift);
        Heard heard;
        double time = 0;
        while (time < inTail) s.mixOne(heard, time);
        setLooping(s.voice, true);
        s.mixFor(0.5);
        EXPECT(s.instance() != nullptr && getPosition(s.voice) < 0.6,
               "looped now, the voice should start again, is at %.3f s",
               getPosition(s.voice));
    }
}

/// Mixes until the fade of 5 ms that ends the voice has started.
void mixToTheLastFade(Session &s, const char *name) {
    Heard heard;
    const auto fading = [&] {
        const SoLoud::AudioSourceInstance *inst = s.instance();
        return inst != nullptr && inst->mDeclickSamplesLeft > 0 &&
               inst->mDeclickSamplesLeft <= 0.005 * kRate + 1 &&
               inst->mDeclickAction ==
                   SoLoud::AudioSourceInstance::DECLICK_STOP;
    };
    for (int i = 0; i < 20000 && s.instance() != nullptr && !fading(); ++i)
        s.mix(heard);
    EXPECT(fading(), "%s: the sound should end with a fade", name);
}

/// A seek of [s], as seek() does or as seek(fade:) does, during its last fade.
void seekInTheLastFade(Session &s, const char *name, bool faded) {
    s.mixFor(0.3);
    const Heard steady = s.mixFor(0.4);
    mixToTheLastFade(s, name);
    const double position = getPosition(s.voice);
    if (faded) player->soloud.fadeOutAndHold(s.voice, 0.01);
    EXPECT(getFadeOutTimeLeft(s.voice) == 0, "%s: the seek should not wait",
           name);
    EXPECT(seek(s.voice, 0.3f) == PlayerErrors::invalidParameter,
           "%s: the seek should fail", name);
    if (faded) player->soloud.fadeIn(s.voice, 0.01);
    EXPECT(getPosition(s.voice) == position,
           "%s: the voice should not move, from %.3f to %.3f s", name, position,
           getPosition(s.voice));
    Heard rest;
    int blocks = 0;
    for (; blocks < 100 && s.instance() != nullptr; ++blocks) s.mix(rest);
    s.mix(rest); // a cut shows in the silence after it
    EXPECT(blocks * s.block <= 0.005 * kRate + 2 * s.block,
           "%s: the voice should end, after %d blocks", name, blocks);
    EXPECT(rest.step < steady.step * 1.5, "%s: the seek cuts the sound, by %.4f",
           name, rest.step);
}

/// A sound that a stop is still fading out when its source has ended, with its
/// last block not played yet or its filter holding the rest of it, is moved, and
/// ends with its stop.
void stoppedNearTheEnd(const Case &filter, double more) {
    Faded s(filter, 64);
    Heard heard;
    for (int i = 0; i < 2000 && !s.instance()->hasEnded(); ++i) s.mix(heard);
    s.mixFor(more);
    player->soloud.stopWithFade(s.voice, 0.1);
    EXPECT(s.instance() != nullptr && s.instance()->hasEnded(),
           "%s, stopped near the end: its source should have ended",
           filter.name);
    EXPECT(seek(s.voice, 0.3f) == PlayerErrors::noError,
           "%s, stopped near the end: the seek should move it", filter.name);
    s.mixFor(0.05);
    EXPECT(s.instance() != nullptr,
           "%s, stopped near the end: it should play on", filter.name);
    s.mixFor(0.06);
    EXPECT(s.instance() == nullptr, "%s, stopped near the end: it should end",
           filter.name);
}

void lastFade() {
    std::printf("last_fade: a seek during the fade that ends the voice\n");
    // Short blocks: the fade lasts 220 frames.
    constexpr unsigned int block = 64;
    for (const bool faded : {false, true}) {
        for (const Case &filter : cases()) {
            if (filter.type < 0) continue; // it ends without a fade
            Faded s(filter, block);
            seekInTheLastFade(s, filter.name, faded);
        }
        for (const Kind kind : {Kind::Pull, Kind::Preserved}) {
            Session s(kPitchShift, kind, block);
            s.give(kGap, kSeconds);
            if (kind == Kind::Preserved) setDataIsEnded(s.hash);
            seekInTheLastFade(s, nameOf(kind), faded);
        }
    }
    stoppedNearTheEnd(kNone, 0);
    stoppedNearTheEnd(kPitchShift, 0.05);
    Faded s(kPitchShift, block);
    s.mixFor(0.5);
    unsigned int other = 0;
    EXPECT(::play(s.hash, 0, 1.0f, 0, false, false, 0, 0, -1, -1, 1, &other) ==
               PlayerErrors::noError,
           "play");
    mixToTheLastFade(s, "group");
    const SoLoud::handle group = player->soloud.createVoiceGroup();
    player->soloud.addVoiceToGroup(group, s.voice);
    player->soloud.addVoiceToGroup(group, other);
    EXPECT(seek(group, 0.3f) == PlayerErrors::noError,
           "group: the seek should move the other sound");
    EXPECT(std::fabs(getPosition(other) - 0.3) < 1.0 / kRate,
           "group: the other sound should be at 0.3 s, is at %.3f s",
           getPosition(other));
    s.mixFor(0.02);
    EXPECT(s.instance() == nullptr, "group: the first sound should end");
}
} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&](const char *name) {
        return only.empty() || only == name;
    };

    if (want("gap")) gap();
    if (want("comeback")) comeback();
    if (want("little")) little();
    if (want("pause")) pause();
    if (want("seek")) seeks();
    if (want("stop")) stops();
    if (want("end")) end();
    if (want("last_fade")) lastFade();

    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures ? 1 : 0;
}
