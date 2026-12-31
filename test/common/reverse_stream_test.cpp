// Tests the buffer streams that play backwards (Soloud::setReverse() and
// negative play speeds), and the exports that make any sound do it. On the web
// LoadMode.memory is such a stream, so it has to do what a Wav does (see
// test/common/reverse_test.cpp).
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
//   plays         Every play starts a sound backwards from its end, or from
//                 the end of its loop region, when its scale is negative, and
//                 refuses the sounds and the options that cannot go with it
//                 before it gives up a voice.
//   speeds        The exports that set, fade and oscillate the speed: their
//                 errors, the slowest speeds, groups, and the voices that
//                 wait for data when they turn.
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
    // mix() does not look at: the test is the only mixer. So the clocked plays
    // leave no room for what the device takes when it starts, which is a lot
    // for the null one on Windows, after many short runs.
    player->soloud.mEngineReady.store(0);
    // A mix the device, or the ring's worker, had already begun is over once
    // the device has stopped and the audio mutex has been free: the scenarios
    // change what the mixer reads with no lock.
    EXPECT(stopAudioDevice(1) == PlayerErrors::noError, "stopAudioDevice");
    player->soloud.lockAudioMutex_internal();
    player->soloud.unlockAudioMutex_internal();
    player->soloud.mBackendClockFunc = nullptr;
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
                        EXPECT(setReverse(h, true) == PlayerErrors::noError,
                               "%s: does not turn", what);
                        EXPECT(std::fabs(engine.getStreamPosition(h) * kRate -
                                         had) < 0.01,
                               "%s: turned at %g instead of %u", what,
                               engine.getStreamPosition(h) * kRate, had);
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

// ---- plays -----------------------------------------------------------------

// Loads the frames of a ramp() as LoadMode.memory does on native platforms
// (a Wav) or, with `inMemory` false, as LoadMode.disk.
unsigned int loadRamp(const char *name, unsigned int frames, bool inMemory) {
    std::vector<unsigned char> file = wavFile(kRate, frames, 1);
    std::string path = name;
    unsigned int hash = 0;
    const PlayerErrors error =
        loadMem(&path[0], file.data(), static_cast<int>(file.size()),
                inMemory ? 1 : 0, &hash);
    EXPECT(error == PlayerErrors::noError, "loadMem: %d", error);
    return hash;
}

// The same as LoadMode.memory does on the web.
unsigned int streamRamp(unsigned int frames, int type = kPreserved,
                        bool ended = true) {
    const unsigned int hash = newStream(type, 0.0, kRate, 1);
    deliver(hash, ramp(frames, 1));
    if (ended)
        EXPECT(setDataIsEnded(hash) == PlayerErrors::noError,
               "setDataIsEnded");
    return hash;
}

// The plays, with what they have in common.
struct Play {
    const char *name;
    bool paused;
    PlayerErrors (*start)(unsigned int hash, unsigned int bus, float scale,
                          bool loops, double from, double to,
                          unsigned int *handle);
};

double gClock = 0;

const Play kPlays[] = {
    {"play", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return play(hash, bus, 1, 0, false, loops, from, to, -1, -1, scale,
                     handle);
     }},
    {"play, paused", true,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return play(hash, bus, 1, 0, true, loops, from, to, -1, -1, scale,
                     handle);
     }},
    {"play, paused, loop in frames", true,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return play(hash, bus, 1, 0, true, loops, 0, 0,
                     static_cast<int>(from * kRate + 0.5),
                     static_cast<int>(to * kRate + 0.5), scale, handle);
     }},
    {"playClocked", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return playClocked(hash, gClock, bus, 1, 0, scale, loops, from, to,
                            -1, -1, handle);
     }},
    {"playScheduled", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return playScheduled(hash, 0, 0, bus, 1, 0, scale, loops, from, to,
                              -1, -1, handle);
     }},
    {"play3d", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return play3dWithLoopPoints(hash, bus, 0, 0, 0, 0, 0, 0, 1, false,
                                     loops, from, to, -1, -1, scale, handle);
     }},
    {"play3d, paused", true,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return play3dWithLoopPoints(hash, bus, 0, 0, 0, 0, 0, 0, 1, true,
                                     loops, from, to, -1, -1, scale, handle);
     }},
    {"play3dClocked", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return play3dClocked(hash, gClock, bus, 0, 0, 0, 0, 0, 0, 1, scale,
                              loops, from, to, -1, -1, handle);
     }},
    {"play3dScheduled", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         return play3dScheduled(hash, 0, 0, bus, 0, 0, 0, 0, 0, 0, 1, scale,
                                loops, from, to, -1, -1, handle);
     }},
};

// The plays that repeat a sound or keep its pitch, which are always forwards.
const Play kForwardPlays[] = {
    {"playRepeating, clocked", false,
     [](unsigned int hash, unsigned int bus, float scale, bool, double,
        double, unsigned int *handle) {
         return playRepeating(hash, true, gClock, 0, 0.5, bus, 1, 0, scale,
                              handle);
     }},
    {"playRepeating, scheduled", false,
     [](unsigned int hash, unsigned int bus, float scale, bool, double,
        double, unsigned int *handle) {
         return playRepeating(hash, false, 0, 0, 0.5, bus, 1, 0, scale,
                              handle);
     }},
    {"play3dRepeating, clocked", false,
     [](unsigned int hash, unsigned int bus, float scale, bool, double,
        double, unsigned int *handle) {
         return play3dRepeating(hash, true, gClock, 0, 0.5, bus, 0, 0, 0, 0, 0,
                                0, 1, scale, handle);
     }},
    {"play3dRepeating, scheduled", false,
     [](unsigned int hash, unsigned int bus, float scale, bool, double,
        double, unsigned int *handle) {
         return play3dRepeating(hash, false, 0, 0, 0.5, bus, 0, 0, 0, 0, 0, 0,
                                1, scale, handle);
     }},
    {"playWithPreservePitch", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         unsigned int keeps = 0;
         return playWithPreservePitch(hash, bus, 1, 0, true, loops, from, to,
                                      -1, -1, scale, 0, PRESERVE_PITCH_SPEECH,
                                      handle, &keeps);
     }},
    {"playTimedWithPreservePitch, clocked", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         unsigned int keeps = 0;
         return playTimedWithPreservePitch(
             hash, true, gClock, 0, bus, 1, 0, scale, loops, from, to, -1, -1,
             0, PRESERVE_PITCH_MUSIC, handle, &keeps);
     }},
    {"playTimedWithPreservePitch, scheduled", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         unsigned int keeps = 0;
         return playTimedWithPreservePitch(
             hash, false, 0, 0, bus, 1, 0, scale, loops, from, to, -1, -1, 0,
             PRESERVE_PITCH_SPEECH, handle, &keeps);
     }},
    {"play3dWithPreservePitch", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         unsigned int keeps = 0;
         return play3dWithPreservePitch(hash, bus, 0, 0, 0, 0, 0, 0, 1, true,
                                        loops, from, to, -1, -1, scale, 0,
                                        PRESERVE_PITCH_SPEECH, handle, &keeps);
     }},
    {"play3dTimedWithPreservePitch, clocked", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         unsigned int keeps = 0;
         return play3dTimedWithPreservePitch(
             hash, true, gClock, 0, bus, 0, 0, 0, 0, 0, 0, 1, scale, loops,
             from, to, -1, -1, 0, PRESERVE_PITCH_SPEECH, handle, &keeps);
     }},
    {"play3dTimedWithPreservePitch, scheduled", false,
     [](unsigned int hash, unsigned int bus, float scale, bool loops,
        double from, double to, unsigned int *handle) {
         unsigned int keeps = 0;
         return play3dTimedWithPreservePitch(
             hash, false, 0, 0, bus, 0, 0, 0, 0, 0, 0, 1, scale, loops, from,
             to, -1, -1, 0, PRESERVE_PITCH_SPEECH, handle, &keeps);
     }},
};

// Plays a ramp() and checks that it starts at the frame `first` and moves on
// by `speed` frames a sample. A ramp stays one through the resampler, and
// tells the level it is played at by its slope.
void expectPlayed(const Play &play, unsigned int hash, unsigned int bus,
                  float speed, bool loops, double from, double to,
                  double first, const char *what) {
    unsigned int h = 0;
    const PlayerErrors error =
        play.start(hash, bus, speed, loops, from, to, &h);
    EXPECT(error == PlayerErrors::noError && h != 0,
           "%s, %s, speed %g: error %d", what, play.name, speed, error);
    if (h == 0) return;
    EXPECT(getRelativePlaySpeed(h) == speed, "%s, %s: speed %g instead of %g",
           what, play.name, getRelativePlaySpeed(h), speed);
    if (play.paused) {
        EXPECT(std::fabs(getPosition(h) * kRate - first) < 0.01,
               "%s, %s: paused at frame %g instead of %g", what, play.name,
               getPosition(h) * kRate, first);
        EXPECT(getPause(h) && setPause(h, 0) == PlayerErrors::noError,
               "%s, %s: not paused", what, play.name);
    }
    const std::vector<float> out = mix(10 * kQuantum);
    // Silence comes before a clocked play, and what the ring held before the
    // end of a pause. The levels of the channels rise in the first pass.
    unsigned int begin = 0;
    while (begin < out.size() / 2 && out[begin * 2] == 0) ++begin;
    const unsigned int at = begin + 2 * kQuantum;
    const unsigned int length = 500;
    EXPECT(at + length < out.size() / 2, "%s, %s: starts at %u", what,
           play.name, begin);
    if (at + length < out.size() / 2) {
        const double gain = (out[(at + length) * 2] - out[at * 2]) * 65536.0 /
                            length / speed;
        const double frame = out[at * 2] * 65536.0 / gain - 1;
        const double starts = frame - speed * (2.0 * kQuantum);
        EXPECT(gain > 0.1 && std::fabs(starts - first) < 3,
               "%s, %s, speed %g: it starts at frame %g instead of %g, at "
               "level %g",
               what, play.name, speed, starts, first, gain);
    }
    stop(h);
    mix(8 * kQuantum);
    gClock += 18.0 * kQuantum / kRate;
}

// Checks that `play` makes no voice, and stops none to make room for it.
void expectRefused(const Play &play, unsigned int hash, float scale,
                   const char *what) {
    unsigned int other = 0;
    PlayerErrors error = ::play(hash, 0, 1, 0, true, false, 0, 0, -1, -1, 1,
                                &other);
    EXPECT(error == PlayerErrors::noError, "%s: play: %d", what, error);
    setMaxActiveVoiceCount(getActiveVoiceCount());
    unsigned int h = 77;
    error = play.start(hash, 0, scale, false, 0, 0, &h);
    EXPECT(error == PlayerErrors::notImplemented && h == 0,
           "%s, %s: error %d, handle %u", what, play.name, error, h);
    EXPECT(getIsValidVoiceHandle(other), "%s, %s: it stopped another voice",
           what, play.name);
    setMaxActiveVoiceCount(16);
    stop(other);
}

void plays() {
    const unsigned int frames = 9000;
    const double from = 1000.0 / kRate;
    const double to = 7000.0 / kRate;
    for (unsigned int renderAhead : {0u, 2048u}) {
        std::printf("plays: %s the render-ahead ring\n",
                    renderAhead == 0 ? "without" : "with");
        withEngine(renderAhead, [&] {
            gClock = 0;
            const unsigned int bus = createBus();
            unsigned int busHandle = 0;
            EXPECT(busPlayOnEngine(bus, 1.0f, false, &busHandle) ==
                       PlayerErrors::noError,
                   "busPlayOnEngine");
            mix(8 * kQuantum);
            const struct {
                const char *what;
                unsigned int hash;
            } sounds[] = {{"a sound in memory", loadRamp("ramp", frames, true)},
                          {"a stream", streamRamp(frames)}};
            for (const auto &sound : sounds) {
                for (const Play &play : kPlays) {
                    for (unsigned int on : {0u, bus}) {
                        for (float speed : {-1.0f, -1.5f}) {
                            expectPlayed(play, sound.hash, on, speed, false, 0,
                                         0, frames, sound.what);
                            expectPlayed(play, sound.hash, on, speed, true,
                                         from, to, 7000, sound.what);
                        }
                        // As before, forwards.
                        expectPlayed(play, sound.hash, on, 1.5f, false, 0, 0, 0,
                                     sound.what);
                    }
                    // The slowest speeds.
                    for (const auto &scale : {std::make_pair(-0.01f, -0.05f),
                                              std::make_pair(0.0f, 0.05f),
                                              std::make_pair(-0.0f, 0.05f)}) {
                        unsigned int h = 0;
                        play.start(sound.hash, 0, scale.first, false, 0, 0, &h);
                        EXPECT(getRelativePlaySpeed(h) == scale.second,
                               "%s, %s: speed %g for a scale of %g", sound.what,
                               play.name, getRelativePlaySpeed(h), scale.first);
                        stop(h);
                    }
                }
                for (const Play &play : kForwardPlays) {
                    unsigned int h = 0;
                    const PlayerErrors error =
                        play.start(sound.hash, 0, 1.0f, false, 0, 0, &h);
                    EXPECT(error == PlayerErrors::noError, "%s, %s: %d",
                           sound.what, play.name, error);
                    stop(h);
                    expectRefused(play, sound.hash, -1.0f, sound.what);
                }
            }

            unsigned int waveform = 0;
            loadWaveform(0, false, 1.0f, 0.0f, &waveform);
            const struct {
                const char *what;
                unsigned int hash;
            } others[] = {
                {"a sound on disk", loadRamp("disk", frames, false)},
                {"a stream without its end",
                 streamRamp(frames, kPreserved, false)},
                {"a waveform", waveform}};
            for (const auto &sound : others)
                for (const Play &play : kPlays)
                    expectRefused(play, sound.hash, -1.0f, sound.what);
            // It has room for one voice.
            const unsigned int released = streamRamp(frames, kReleased);
            for (const Play &play : kPlays) {
                unsigned int h = 77;
                const PlayerErrors error =
                    play.start(released, 0, -1.0f, false, 0, 0, &h);
                EXPECT(error == PlayerErrors::notImplemented && h == 0,
                       "a released stream, %s: error %d", play.name, error);
            }
        });
    }
}

// ---- speeds ----------------------------------------------------------------

void speeds() {
    std::printf("speeds: the exports that change the speed\n");
    for (unsigned int renderAhead : {0u, 2048u}) {
        withEngine(renderAhead, [&] {
            const unsigned int frames = 40000;
            const unsigned int wav = loadRamp("ramp", frames, true);
            const unsigned int disk = loadRamp("disk", frames, false);
            const auto paused = [](unsigned int hash) {
                unsigned int h = 0;
                play(hash, 0, 1, 0, true, false, 0, 0, -1, -1, 1, &h);
                EXPECT(h != 0, "play");
                return h;
            };
            unsigned int h = paused(wav);
            const auto speedIs = [&](unsigned int voice, float speed,
                                     const char *what) {
                EXPECT(getRelativePlaySpeed(voice) == speed,
                       "%s: speed %g instead of %g", what,
                       getRelativePlaySpeed(voice), speed);
            };
            const auto ok = [](PlayerErrors error, const char *what) {
                EXPECT(error == PlayerErrors::noError, "%s: %d", what, error);
            };

            ok(setRelativePlaySpeed(h, -2.0f), "-2");
            speedIs(h, -2.0f, "-2");
            ok(setReverse(h, false), "forwards");
            speedIs(h, 2.0f, "forwards");
            ok(setReverse(h, false), "forwards again");
            speedIs(h, 2.0f, "forwards again");
            ok(setReverse(h, true), "backwards");
            speedIs(h, -2.0f, "backwards");
            ok(setRelativePlaySpeed(h, -0.01f), "-0.01");
            speedIs(h, -0.05f, "-0.01");
            ok(setRelativePlaySpeed(h, -3.0f), "-3");
            ok(setRelativePlaySpeed(h, 0.0f), "0, backwards");
            speedIs(h, -0.05f, "0, backwards");
            ok(setRelativePlaySpeed(h, 0.01f), "0.01");
            speedIs(h, 0.05f, "0.01");
            ok(setRelativePlaySpeed(h, 3.0f), "3");
            ok(setRelativePlaySpeed(h, 0.0f), "0, forwards");
            speedIs(h, 0.05f, "0, forwards");
            ok(fadeRelativePlaySpeed(h, -1.5f, 0.0f), "a fade without a time");
            speedIs(h, -1.5f, "a fade without a time");
            ok(oscillateRelativePlaySpeed(h, 1.0f, -0.5f, 0.0f),
               "an oscillation without a time");
            speedIs(h, -0.5f, "an oscillation without a time");
            ok(oscillateRelativePlaySpeed(h, 1.0f, 0.0f, 0.0f),
               "an oscillation to 0 without a time");
            speedIs(h, 0.05f, "an oscillation to 0 without a time");
            // Between two ends that are the same it is set at once too.
            ok(setRelativePlaySpeed(h, 1.0f), "1");
            ok(oscillateRelativePlaySpeed(h, -0.0f, -0.04f, 0.2f),
               "an oscillation below the slowest speed");
            speedIs(h, -0.05f, "an oscillation below the slowest speed");
            ok(setRelativePlaySpeed(h, -0.5f), "-0.5");

            // A bad value changes nothing.
            for (float bad : {NAN, INFINITY, -INFINITY})
                EXPECT(setRelativePlaySpeed(h, bad) ==
                           PlayerErrors::invalidParameter,
                       "speed %g", bad);
            speedIs(h, -0.5f, "a speed that is not a number");
            EXPECT(setRelativePlaySpeed(0x0BAD0BAD, 1.0f) ==
                           PlayerErrors::soundHandleNotFound &&
                       setReverse(0x0BAD0BAD, true) ==
                           PlayerErrors::soundHandleNotFound,
                   "a handle of nothing");

            // The fades that turn, while it plays: through the slowest speed.
            ok(setRelativePlaySpeed(h, 1.0f), "1");
            ok(setPause(h, 0), "setPause");
            mix(static_cast<unsigned int>(0.3 * kRate));
            ok(fadeRelativePlaySpeed(h, -1.0f, 0.2f), "a fade that turns");
            const double before = getPosition(h);
            mix(static_cast<unsigned int>(0.3 * kRate));
            speedIs(h, -1.0f, "a fade that turned");
            // Up by 0.05 s and down by as much, and 0.1 s back. The position
            // is that of the end of the ring, and the fade starts at what is
            // read from it: it had gone forwards since then. The speed
            // changes once a quantum.
            const double back = 0.1 + 2.0 * renderAhead / kRate;
            EXPECT(std::fabs(before - back - getPosition(h)) <
                       1.5 * kQuantum / kRate,
                   "a fade that turned goes from %g to %g", before,
                   getPosition(h));
            ok(oscillateRelativePlaySpeed(h, 1.0f, -1.0f, 0.1f),
               "an oscillation that turns");
            bool forwards = false;
            bool backwards = false;
            for (int i = 0; i < 40; ++i) {
                mix(kQuantum);
                const float speed = getRelativePlaySpeed(h);
                forwards |= speed > 0.5f;
                backwards |= speed < -0.5f;
                EXPECT(std::fabs(speed) >= 0.05f && std::fabs(speed) <= 1.001f,
                       "an oscillation gets to %g", speed);
            }
            EXPECT(forwards && backwards, "an oscillation does not turn");

            // A sound that cannot: it is left as it was, and in a group the
            // others are not.
            const unsigned int other = paused(disk);
            ok(setRelativePlaySpeed(other, 2.0f), "2, on disk");
            const PlayerErrors errors[] = {
                setRelativePlaySpeed(other, -1.0f), setReverse(other, true),
                fadeRelativePlaySpeed(other, -1.0f, 0.0f),
                fadeRelativePlaySpeed(other, -1.0f, 0.1f),
                oscillateRelativePlaySpeed(other, 1.0f, -1.0f, 0.1f),
                oscillateRelativePlaySpeed(other, -1.0f, 1.0f, 0.1f)};
            for (PlayerErrors error : errors)
                EXPECT(error == PlayerErrors::notImplemented,
                       "a sound on disk: %d", error);
            speedIs(other, 2.0f, "a sound on disk");
            stop(h);
            h = paused(wav);
            const unsigned int group = createVoiceGroup();
            addVoiceToGroup(group, other);
            addVoiceToGroup(group, h);
            EXPECT(setReverse(group, true) == PlayerErrors::notImplemented,
                   "a group with one on disk");
            speedIs(other, 2.0f, "one on disk in a group");
            speedIs(h, -1.0f, "one in memory in the same group");
            destroyVoiceGroup(group);
            stop(other);

            // A voice that keeps its pitch, and the other way round.
            ok(setReverse(h, false), "forwards");
            ok(setPreservePitch(h, true, PRESERVE_PITCH_SPEECH), "the pitch");
            EXPECT(setReverse(h, true) == PlayerErrors::notImplemented,
                   "a voice that keeps its pitch turns");
            ok(setPreservePitch(h, false, PRESERVE_PITCH_SPEECH), "the pitch");
            ok(setReverse(h, true), "backwards");
            EXPECT(setPreservePitch(h, true, PRESERVE_PITCH_SPEECH) ==
                       PlayerErrors::notImplemented,
                   "a voice that plays backwards keeps its pitch");
            stop(h);
        });
    }

    // The voices that a turn makes go on, and the ones it does not.
    withEngine(0, [] {
        const std::vector<float> sound = ramp(6000, 1);
        const auto waiting = [&](unsigned int &hash) {
            hash = newStream(kPreserved, 0.05, kRate, 1);
            deliverFrames(hash, sound, 1, 0, 3000);
            const unsigned int h = playStream(hash);
            mix(4000);
            EXPECT(getPause(h), "it does not wait for data");
            return h;
        };
        const auto goesOn = [](unsigned int h, const char *what) {
            EXPECT(!getPause(h), "%s: it still waits", what);
            const double at = getPosition(h);
            mix(kQuantum);
            EXPECT(getPosition(h) < at, "%s: it does not go back", what);
        };
        unsigned int hash = 0;
        unsigned int h = waiting(hash);
        EXPECT(setRelativePlaySpeed(h, 0.5f) == PlayerErrors::noError &&
                   getPause(h),
               "a new speed forwards ends the wait");
        setRelativePlaySpeed(h, -1.0f);
        goesOn(h, "a negative speed");
        disposeSound(hash);
        h = waiting(hash);
        fadeRelativePlaySpeed(h, -1.0f, 0.0f);
        goesOn(h, "a fade without a time");
        disposeSound(hash);
        h = waiting(hash);
        oscillateRelativePlaySpeed(h, 1.0f, -1.0f, 0.0f);
        goesOn(h, "an oscillation without a time");
        disposeSound(hash);
        unsigned int hash2 = 0;
        h = waiting(hash);
        const unsigned int h2 = waiting(hash2);
        const unsigned int group = createVoiceGroup();
        addVoiceToGroup(group, h);
        addVoiceToGroup(group, h2);
        setReverse(group, true);
        goesOn(h, "the first of a group");
        goesOn(h2, "the second of a group");
        destroyVoiceGroup(group);
        disposeSound(hash);
        disposeSound(hash2);

        // Paused by the user, or at the time they asked for, it stays so.
        h = waiting(hash);
        setPause(h, 1);
        setReverse(h, true);
        EXPECT(getPause(h), "a turn ends a pause of the user");
        disposeSound(hash);
        hash = streamRamp(6000);
        h = playStream(hash);
        schedulePause(h, 0.02f);
        mix(3000);
        EXPECT(getPause(h), "schedulePause");
        setReverse(h, true);
        EXPECT(getPause(h), "a turn ends a pause that was scheduled");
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
    if (want("plays")) plays();
    if (want("speeds")) speeds();
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
