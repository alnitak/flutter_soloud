// Tests the buffer streams that play backwards (Soloud::setReverse() and
// negative play speeds). On the web LoadMode.memory is such a stream, so it
// has to do what a Wav does (see test/common/reverse_test.cpp).
//
// Scenarios (run one by naming it):
//
//   same-as-wav   A stream that has all its data plays, sample by sample, what
//                 a Wav of the same sound plays, whatever is done to the
//                 voice: turns, speeds, seeks, loops, fades, pauses. Mono and
//                 stereo, with and without the render-ahead ring.
//   arriving      The data is still arriving: a voice that turns goes back
//                 over what it has played, also when it had run out of data or
//                 was paused to wait for more, and waits for none after that.
//   refused       A stream that does not keep its data cannot play backwards,
//                 and one that has not all of it cannot start from its end.
//   format        A voice that plays backwards takes the format of the source
//                 that is delivered after a reset.
//
// It links the plugin's own `bindings.cpp`, so the streams are driven through
// the exports Dart uses, and mixes a real engine on miniaudio's null backend
// by hand: no audio hardware is used.
//
//   ./test/common/reverse_stream_test.sh [--asan] [scenario]

#include "audiobuffer/audiobuffer.h"
#include "bindings.h"
#include "enums.h"
#include "player.h"
#include "soloud_wav.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

// The plugin's global player, from bindings.cpp.
extern "C" std::unique_ptr<Player> &player;

namespace {

constexpr unsigned int kRate = 44100;
constexpr unsigned int kQuantum = 512;
// setBufferStream() takes these as plain ints.
constexpr int kPreserved = 0;
constexpr int kReleased = 1;
constexpr int kFloat = 0;
constexpr int kAuto = 4;

int gAssertions = 0;
int gFailures = 0;
#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::printf("  FAIL [%s:%d] " format "\n", __FILE__, __LINE__, \
                    ##__VA_ARGS__); \
    } \
} while (0)

// ---- Engine ----------------------------------------------------------------

int64_t gEngineId = 7100;

void onVoiceEnded(unsigned int, double) {}
void onFileLoaded(enum PlayerErrors *, char *, unsigned int *, uint64_t *) {}
void onStateChanged(enum PlayerStateEvents *state) { std::free(state); }

// Starts an engine the test mixes by hand, runs `scenario`, disposes it.
template <typename Scenario>
void withEngine(unsigned int renderAhead, Scenario scenario) {
    prepareEngineInit(gEngineId);
    const PlayerErrors error =
        initEngine(-1, kRate, kQuantum, 2, 1, 64, renderAhead);
    EXPECT(error == PlayerErrors::noError, "initEngine: %d", error);
    if (error != PlayerErrors::noError) return;
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, gEngineId);
    ++gEngineId;
    // The device mixes nothing while the engine is not marked ready, which
    // mix() does not look at: the test is the only mixer.
    player->soloud.mEngineReady.store(0);
    player->soloud.setPostClipScaler(1.0f);
    scenario();
    dispose();
}

// Mixes `frames` frames, or reads them from the ring as the device does, and
// gives the two channels interleaved.
std::vector<float> mix(unsigned int frames) {
    EXPECT(stopAudioDevice(1) == PlayerErrors::noError, "stopAudioDevice");
    SoLoud::Soloud &engine = player->soloud;
    std::vector<float> out(static_cast<size_t>(frames) * 2, 0.0f);
    if (!engine.isRenderAheadEnabled()) {
        for (unsigned int done = 0; done < frames;) {
            const unsigned int n = std::min(kQuantum, frames - done);
            engine.mix(out.data() + done * 2, n);
            done += n;
        }
        return out;
    }
    // The ring is filled only by an engine that is ready, by this thread and
    // by its render worker, whichever comes first. It is left full, so the
    // worker has nothing to add to it once this returns.
    engine.mEngineReady.store(1);
    engine.renderRingTopUp_internal();
    for (unsigned int done = 0; done < frames;) {
        const unsigned int n = std::min(64u, frames - done);
        const unsigned int read =
            engine.mRenderRing.read(out.data() + done * 2, n);
        EXPECT(read == n, "the ring held %u frames of %u", read, n);
        engine.renderRingTopUp_internal();
        done += n;
    }
    engine.mEngineReady.store(0);
    return out;
}

SoLoud::AudioSource &sourceOf(unsigned int hash) {
    return *player->findByHash(hash)->sound;
}

SoLoud::BufferStream &streamOf(unsigned int hash) {
    return static_cast<SoLoud::BufferStream &>(sourceOf(hash));
}

SoLoud::AudioSourceInstance *voiceOf(SoLoud::handle h) {
    const int voice = player->soloud.getVoiceFromHandle_internal(h);
    return voice < 0 ? nullptr : player->soloud.mVoice[voice];
}

// ---- Sounds ----------------------------------------------------------------

// Interleaved noise.
std::vector<float> noise(unsigned int frames, unsigned int channels) {
    std::mt19937 random(frames * 31 + channels);
    std::uniform_real_distribution<float> level(-0.5f, 0.5f);
    std::vector<float> data(static_cast<size_t>(frames) * channels);
    for (float &sample : data) sample = level(random);
    return data;
}

// Interleaved: each frame tells which one it is (see frameOf()).
std::vector<float> ramp(unsigned int frames, unsigned int channels) {
    std::vector<float> data;
    for (unsigned int i = 0; i < frames; ++i)
        data.insert(data.end(), channels, (i + 1) / 65536.0f);
    return data;
}

// The frame of a ramp() a sample comes from, -1 for silence.
double frameOf(float sample) { return sample * 65536.0 - 1; }

// A 32-bit float WAV file with the frames of a ramp().
std::vector<unsigned char> wavFile(unsigned int rate, unsigned int frames,
                                   unsigned int channels) {
    const std::vector<float> samples = ramp(frames, channels);
    const unsigned int bytes = static_cast<unsigned int>(samples.size() * 4);
    std::vector<unsigned char> data(44 + bytes);
    const auto put = [&](size_t offset, unsigned int value, int count) {
        for (int i = 0; i < count; ++i)
            data[offset + i] = (value >> (8 * i)) & 255;
    };
    std::memcpy(data.data(), "RIFF", 4);
    put(4, 36 + bytes, 4);
    std::memcpy(data.data() + 8, "WAVEfmt ", 8);
    put(16, 16, 4);
    put(20, 3, 2);
    put(22, channels, 2);
    put(24, rate, 4);
    put(28, rate * channels * 4, 4);
    put(32, channels * 4, 2);
    put(34, 32, 2);
    std::memcpy(data.data() + 36, "data", 4);
    put(40, bytes, 4);
    std::memcpy(data.data() + 44, samples.data(), bytes);
    return data;
}

unsigned int newStream(int type, double bufferingTime, unsigned int rate,
                       unsigned int channels, int format = kFloat) {
    unsigned int hash = 0;
    const PlayerErrors error =
        setBufferStream(&hash, 8u << 20, type, bufferingTime, rate, channels,
                        format, nullptr, nullptr);
    EXPECT(error == PlayerErrors::noError, "setBufferStream: %d", error);
    return hash;
}

template <typename T>
void deliver(unsigned int hash, const std::vector<T> &data) {
    const PlayerErrors error = addAudioDataStream(
        hash, reinterpret_cast<const unsigned char *>(data.data()),
        static_cast<unsigned int>(data.size() * sizeof(T)));
    EXPECT(error == PlayerErrors::noError, "addAudioDataStream: %d", error);
}

void deliverFrames(unsigned int hash, const std::vector<float> &data,
                   unsigned int channels, unsigned int from, unsigned int to) {
    deliver(hash, std::vector<float>(data.begin() + from * channels,
                                     data.begin() + to * channels));
}

// Full level on each channel, from the first sample.
void fullLevel(SoLoud::handle h) {
    player->soloud.setPanAbsolute(h, 1.0f, 1.0f);
    std::fill_n(voiceOf(h)->mCurrentChannelVolume, 2, 1.0f);
}

// Starts a voice that the plugin knows nothing about.
SoLoud::handle start(SoLoud::AudioSource &source, bool reversed,
                     bool looping = false) {
    SoLoud::Soloud &engine = player->soloud;
    const SoLoud::handle h = engine.play(source, 1.0f, 0.0f, true);
    fullLevel(h);
    engine.setLooping(h, looping);
    if (reversed)
        EXPECT(engine.startReversed(h) == SoLoud::SO_NO_ERROR,
               "the voice does not start backwards");
    engine.setPause(h, false);
    return h;
}

// Starts a voice of a stream as Dart does: a delivery makes it wait for data,
// or go on.
SoLoud::handle playStream(unsigned int hash) {
    unsigned int h = 0;
    const PlayerErrors error =
        play(hash, 0, 1.0f, 0.0f, true, false, 0, 0, -1, -1, 1.0f, &h);
    EXPECT(error == PlayerErrors::noError && h != 0, "play: %d", error);
    fullLevel(h);
    EXPECT(setPause(h, 0) == PlayerErrors::noError, "setPause");
    return h;
}

// ---- same-as-wav -----------------------------------------------------------

struct Trace {
    std::vector<float> out;
    std::vector<double> positions;  // of the voice while it plays backwards
    std::vector<int> alive;
    std::vector<int> errors;
};

// Plays `source` and does the same things to its voice for the same `seed`.
Trace use(SoLoud::AudioSource &source, unsigned int seed, unsigned int rate,
          unsigned int frames) {
    SoLoud::Soloud &engine = player->soloud;
    std::mt19937 random(seed);
    const auto below = [&](unsigned int n) { return random() % n; };
    Trace trace;
    const SoLoud::handle h = start(source, below(2) == 0, below(2) == 0);
    const float speeds[] = {1.0f, 0.73f, 1.7f, 0.31f, 2.5f};
    for (int step = 0; step < 60; ++step) {
        switch (below(10)) {
        case 0:
        case 1:
            trace.errors.push_back(
                engine.setReverse(h, !engine.getReverse(h)));
            break;
        case 2:
            trace.errors.push_back(engine.setRelativePlaySpeed(
                h, speeds[below(5)] * (below(2) == 0 ? 1 : -1)));
            break;
        case 3: {
            // On a frame, or between two for a voice that plays backwards: a
            // stream takes the one before then, forwards.
            const double part =
                engine.getReverse(h) ? below(100) / 100.0 : 0.0;
            engine.seek(h, (below(frames + 200) + part) / rate);
            break;
        }
        case 4:
            engine.setLooping(h, below(2) == 0);
            break;
        case 5: {
            const unsigned int from = below(frames - 100);
            engine.setLoopPoint(h, static_cast<double>(from) / rate);
            engine.setLoopEndPoint(
                h, below(3) == 0
                       ? 0.0
                       : static_cast<double>(from + 1 +
                                             below(frames - from)) / rate);
            break;
        }
        case 6:
            engine.setLoopFadeTime(h, below(3) * 0.002);
            break;
        case 7:
            trace.errors.push_back(engine.fadeRelativePlaySpeed(
                h, speeds[below(5)] * (below(2) == 0 ? 1 : -1), 0.03));
            break;
        case 8:
            engine.setPause(h, !engine.getPause(h));
            break;
        default:
            break;
        }
        const std::vector<float> out = mix(64 * (1 + below(24)));
        trace.out.insert(trace.out.end(), out.begin(), out.end());
        const bool alive = engine.isValidVoiceHandle(h);
        trace.alive.push_back(alive);
        trace.positions.push_back(
            alive && engine.getReverse(h) ? engine.getStreamPosition(h) : 0);
        if (!alive) break;
    }
    engine.stop(h);
    // The next one finds the ring silent, and at the same point of a quantum.
    const unsigned int read = static_cast<unsigned int>(trace.out.size() / 2);
    mix(8 * kQuantum - read % kQuantum);
    return trace;
}

void sameAsWav() {
    for (unsigned int renderAhead : {0u, 2048u}) {
        std::printf("same-as-wav: %s the render-ahead ring\n",
                    renderAhead == 0 ? "without" : "with");
        withEngine(renderAhead, [&] {
            EXPECT(player->soloud.isRenderAheadEnabled() == (renderAhead > 0),
                   "the ring is not as asked for");
            // A full ring, read from the middle of a quantum: at the edge of
            // one the rounding of the engine's clock tells which quantum a
            // change belongs to, and it is not the same at every time.
            mix(8 * kQuantum + 32 -
                static_cast<unsigned int>(
                    player->soloud.mRenderRing.getReadPosition() % kQuantum));
            unsigned int backwards = 0;
            unsigned int ended = 0;
            for (unsigned int seed = 0; seed < 160; ++seed) {
                const unsigned int channels = 1 + seed % 2;
                const unsigned int rate = seed % 3 == 0 ? 22050 : kRate;
                const unsigned int frames = 3000 + seed * 41;
                const std::vector<float> sound = noise(frames, channels);

                SoLoud::Wav wav;
                std::vector<float> planar(sound.size());
                for (unsigned int i = 0; i < frames; ++i)
                    for (unsigned int ch = 0; ch < channels; ++ch)
                        planar[ch * frames + i] = sound[i * channels + ch];
                wav.loadRawWave(planar.data(),
                                static_cast<unsigned int>(planar.size()),
                                static_cast<float>(rate), channels, true,
                                false);
                const unsigned int hash =
                    newStream(kPreserved, 0.0, rate, channels);
                deliver(hash, sound);
                EXPECT(setDataIsEnded(hash) == PlayerErrors::noError,
                       "setDataIsEnded");

                const Trace expected = use(wav, seed, rate, frames);
                const Trace got = use(sourceOf(hash), seed, rate, frames);
                EXPECT(got.errors == expected.errors, "seed %u: errors", seed);
                EXPECT(got.alive == expected.alive,
                       "seed %u: the voices do not end together", seed);
                size_t at = 0;
                while (at < got.out.size() && at < expected.out.size() &&
                       got.out[at] == expected.out[at])
                    ++at;
                EXPECT(at == expected.out.size(),
                       "seed %u: sample %zu of %zu is %g instead of %g", seed,
                       at, expected.out.size(),
                       at < got.out.size() ? got.out[at] : NAN,
                       expected.out[std::min(at, expected.out.size() - 1)]);
                for (size_t i = 0; i < std::min(got.positions.size(),
                                                expected.positions.size());
                     ++i) {
                    if (expected.positions[i] != 0) ++backwards;
                    if (std::fabs(got.positions[i] - expected.positions[i]) <
                        1e-6)
                        continue;
                    EXPECT(false, "seed %u, step %zu: at %.9f instead of %.9f",
                           seed, i, got.positions[i], expected.positions[i]);
                    break;
                }
                ended += !expected.alive.back();
                disposeSound(hash);
            }
            // The sequences do get to what is tested.
            EXPECT(backwards > 1000 && ended > 20 && ended < 140,
                   "%u steps backwards, %u voices ended", backwards, ended);
        });
    }
}

// ---- arriving --------------------------------------------------------------

// Whether `out` plays the frames from `first` down to 0, one a sample, once
// the fade in that follows a gap is over, and then nothing.
void expectBackTo0(const std::vector<float> &out, unsigned int first,
                   unsigned int skip, const char *what) {
    for (unsigned int i = skip; i < out.size() / 2; ++i) {
        const double expected = i <= first ? (double)first - i : -1;
        if (std::fabs(frameOf(out[i * 2]) - expected) < 1e-3 &&
            out[i * 2] == out[i * 2 + 1])
            continue;
        EXPECT(false, "%s, from frame %u: sample %u is frame %g instead of %g",
               what, first, i, frameOf(out[i * 2]), expected);
        return;
    }
    EXPECT(out.size() / 2 > first, "%s: too short to tell", what);
}

void arriving() {
    std::printf("arriving: a turn while the data is still arriving\n");
    // The fade of a gap in the data, in frames.
    const unsigned int fade = static_cast<unsigned int>(
        SoLoud::AudioSourceInstance::GAP_FADE_TIME * kRate + 0.5) + 1;
    withEngine(0, [&] {
        SoLoud::Soloud &engine = player->soloud;
        // Each frame played is one frame of the source.
        engine.setMainResampler(SoLoud::Soloud::RESAMPLER_POINT);
        const unsigned int frames = 6000;
        for (unsigned int channels : {1u, 2u}) {
            const std::vector<float> sound = ramp(frames, channels);

            // Turned with data still ahead, at different points of a block.
            for (unsigned int played : {1u, 100u, 512u, 1300u, 2900u}) {
                const unsigned int hash =
                    newStream(kPreserved, 0.05, kRate, channels);
                deliverFrames(hash, sound, channels, 0, frames);
                const SoLoud::handle h = playStream(hash);
                mix(played);
                EXPECT(engine.setReverse(h, true) == SoLoud::SO_NO_ERROR,
                       "a stream that is not complete does not turn");
                EXPECT(std::fabs(engine.getStreamPosition(h) * kRate - played) <
                           0.01,
                       "turned at %g instead of %u",
                       engine.getStreamPosition(h) * kRate, played);
                expectBackTo0(mix(played + 600), played - 1, 0,
                              "with data ahead");
                EXPECT(!engine.isValidVoiceHandle(h),
                       "the voice does not end at the start of the sound");
                disposeSound(hash);
            }

            // Turned once it has run out of data, where a block is part
            // sound and part silence, or silence only. `more` frames arrive
            // before it turns: it has not played those.
            for (bool waits : {true, false}) {
                for (unsigned int silence : {0u, 30u, 300u, 900u}) {
                    for (unsigned int more : {0u, 100u}) {
                        const unsigned int had = 1300;
                        const char *what =
                            waits ? "paused to wait" : "run out of data";
                        const unsigned int hash =
                            newStream(kPreserved, waits ? 0.05 : 0.0, kRate,
                                      channels);
                        // Enough to start, and then the voice alone.
                        deliverFrames(hash, sound, channels, 0, had);
                        const SoLoud::handle h = playStream(hash);
                        mix(had + silence);
                        mix(kQuantum);
                        EXPECT(engine.getPause(h) == waits,
                               "%s: paused is %d", what, engine.getPause(h));
                        if (more > 0)
                            deliverFrames(hash, sound, channels, had,
                                          had + more);
                        EXPECT(engine.getPause(h) == waits,
                               "%s: %u frames change the pause", what, more);
                        EXPECT(engine.setReverse(h, true) ==
                                   SoLoud::SO_NO_ERROR,
                               "%s: does not turn", what);
                        EXPECT(std::fabs(engine.getStreamPosition(h) * kRate -
                                         had) < 0.01,
                               "%s: turned at %g instead of %u", what,
                               engine.getStreamPosition(h) * kRate, had);
                        // What makes it go on: here the next delivery, or a
                        // check without any.
                        streamOf(hash).checkBuffering(0);
                        EXPECT(!engine.getPause(h),
                               "%s: it still waits for data", what);
                        const std::vector<float> back = mix(400);
                        unsigned int faded = 0;
                        while (faded < fade && back[faded * 2] >= 0 &&
                               back[faded * 2] <
                                   sound[(had - 1 - faded) * channels])
                            ++faded;
                        EXPECT(faded + 2 >= fade, "%s: no fade in at %u", what,
                               faded);
                        // A delivery that does not fill the buffer pauses a
                        // voice that plays forwards near the end of the data.
                        if (more > 0)
                            deliverFrames(hash, sound, channels, had + more,
                                          had + more + 10);
                        EXPECT(!engine.getPause(h),
                               "%s: a delivery pauses it", what);
                        std::vector<float> out = mix(had + 600);
                        out.insert(out.begin(), back.begin(), back.end());
                        expectBackTo0(out, had - 1, fade, what);
                        EXPECT(!engine.isValidVoiceHandle(h),
                               "%s: the voice does not end", what);
                        disposeSound(hash);
                    }
                }
            }

            // And forwards again: over what it has played, and then the rest.
            const unsigned int hash =
                newStream(kPreserved, 0.05, kRate, channels);
            deliverFrames(hash, sound, channels, 0, 4000);
            const SoLoud::handle h = playStream(hash);
            mix(1500);
            engine.setReverse(h, true);
            mix(700);
            deliverFrames(hash, sound, channels, 4000, frames);
            engine.setReverse(h, false);
            const std::vector<float> again = mix(3000);
            for (unsigned int i = 0; i < 3000; ++i) {
                if (std::fabs(frameOf(again[i * 2]) - (800.0 + i)) < 1e-3)
                    continue;
                EXPECT(false, "forwards again: frame %g at %u",
                       frameOf(again[i * 2]), i);
                break;
            }
            disposeSound(hash);
        }
    });
}

// ---- refused ---------------------------------------------------------------

void refused() {
    std::printf("refused: streams that cannot play backwards\n");
    withEngine(0, [] {
        SoLoud::Soloud &engine = player->soloud;
        engine.setMainResampler(SoLoud::Soloud::RESAMPLER_POINT);
        const std::vector<float> sound = ramp(6000, 1);

        // It has thrown away what it has played.
        unsigned int hash = newStream(kReleased, 0.0, kRate, 1);
        deliver(hash, sound);
        setDataIsEnded(hash);
        EXPECT(sourceOf(hash).checkReverse() == SoLoud::NOT_IMPLEMENTED,
               "a released stream");
        SoLoud::handle h = start(sourceOf(hash), false);
        mix(1000);
        EXPECT(engine.setReverse(h, true) == SoLoud::NOT_IMPLEMENTED,
               "setReverse on a released stream");
        EXPECT(engine.setRelativePlaySpeed(h, -2.0f) ==
                   SoLoud::NOT_IMPLEMENTED,
               "a negative speed on a released stream");
        EXPECT(!engine.getReverse(h) && engine.getRelativePlaySpeed(h) == 1.0f,
               "the voice is not left as it was");
        const std::vector<float> on = mix(100);
        EXPECT(std::fabs(frameOf(on[0]) - 1000) < 1e-3,
               "the voice goes on from %g", frameOf(on[0]));
        disposeSound(hash);

        // It has no end to start from yet.
        hash = newStream(kPreserved, 0.0, kRate, 1);
        deliver(hash, sound);
        EXPECT(sourceOf(hash).checkReverse() == SoLoud::NOT_IMPLEMENTED,
               "a stream without all its data");
        EXPECT(engine.playClocked(0, sourceOf(hash), 1.0f, 0.0f, 0, -1.0f) == 0,
               "it is played backwards from an end it has not");
        setDataIsEnded(hash);
        EXPECT(sourceOf(hash).checkReverse() == SoLoud::SO_NO_ERROR,
               "a stream with all its data");
        // Decoded data that is still to come, too.
        streamOf(hash).mDecodePending = true;
        EXPECT(sourceOf(hash).checkReverse() == SoLoud::NOT_IMPLEMENTED,
               "a stream that is still being decoded");
        streamOf(hash).mDecodePending = false;

        // A repetition is laid out forwards.
        h = engine.playClocked(0, sourceOf(hash), 1.0f, 0.0f, 0, 1.0f, false,
                               0.0, 0.0, -1, -1, 0.5);
        EXPECT(h != 0, "a repetition");
        mix(1000);
        EXPECT(engine.setReverse(h, true) == SoLoud::NOT_IMPLEMENTED,
               "a repetition turns");
        engine.stop(h);
        EXPECT(engine.playClocked(0, sourceOf(hash), 1.0f, 0.0f, 0, -1.0f,
                                  false, 0.0, 0.0, -1, -1, 0.5) == 0,
               "a repetition is played backwards");
        h = start(sourceOf(hash), true);
        EXPECT(voiceOf(h)->setRepeat(0.5) == SoLoud::NOT_IMPLEMENTED,
               "a voice that plays backwards repeats");
        disposeSound(hash);
    });
}

// ---- format ----------------------------------------------------------------

void format() {
    std::printf("format: a new source while a voice plays backwards\n");
    withEngine(0, [] {
        SoLoud::Soloud &engine = player->soloud;
        engine.setMainResampler(SoLoud::Soloud::RESAMPLER_POINT);
        // Set up for 44.1 kHz mono: the data's own header decides.
        const unsigned int hash = newStream(kPreserved, 0.0, kRate, 1, kAuto);
        deliver(hash, wavFile(kRate, 6000, 1));
        setDataIsEnded(hash);
        const SoLoud::handle h = start(sourceOf(hash), true, true);
        std::vector<float> out = mix(1000);
        EXPECT(std::fabs(frameOf(out[0]) - 5999) < 1e-3, "it starts from %g",
               frameOf(out[0]));

        EXPECT(resetBufferStream(hash) == PlayerErrors::noError, "reset");
        mix(1024);
        EXPECT(engine.isValidVoiceHandle(h),
               "a voice that loops ends when its stream is reset");
        // It comes to the format with the first read, or with a turn, which
        // has to know how many frames there are.
        const struct {
            bool turns;
            unsigned int rate, channels;
        } sources[] = {{false, 22050, 2}, {true, 11025, 1}};
        for (const auto &source : sources) {
            resetBufferStream(hash);
            deliver(hash, wavFile(source.rate, 5000, source.channels));
            setDataIsEnded(hash);
            const auto takesFormat = [&] {
                const SoLoud::AudioSourceInstance *voice = voiceOf(h);
                return voice->mBaseSamplerate == source.rate &&
                       voice->mChannels == source.channels;
            };
            if (source.turns) {
                EXPECT(engine.setReverse(h, false) == SoLoud::SO_NO_ERROR,
                       "it does not turn");
                EXPECT(takesFormat(), "a turn leaves the old format");
                EXPECT(engine.setReverse(h, true) == SoLoud::SO_NO_ERROR,
                       "it does not turn back");
            }
            mix(kQuantum);
            out = mix(2000);
            EXPECT(takesFormat() && engine.getReverse(h),
                   "it plays at %g Hz, %u channels",
                   voiceOf(h)->mBaseSamplerate, voiceOf(h)->mChannels);
            // Downwards from the end, each frame as many times as the rates
            // say.
            const unsigned int times = kRate / source.rate;
            const double first = frameOf(out[1000]);
            EXPECT(first > 3000 && first < 5000, "it plays frame %g", first);
            for (unsigned int i = 500 + times; i < 1500; ++i) {
                if (std::fabs(frameOf(out[(i - times) * 2]) -
                              frameOf(out[i * 2]) - 1) < 1e-3 &&
                    out[i * 2] == out[i * 2 + 1])
                    continue;
                EXPECT(false, "from frame %g to frame %g at %u",
                       frameOf(out[(i - times) * 2]), frameOf(out[i * 2]), i);
                break;
            }
        }
        disposeSound(hash);
    });
}

}  // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&](const char *name) {
        return only.empty() || only == name;
    };
    if (want("same-as-wav")) sameAsWav();
    if (want("arriving")) arriving();
    if (want("refused")) refused();
    if (want("format")) format();
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
