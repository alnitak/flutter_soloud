// A new voice must not play what the voice before it left in the mixer's
// resample buffers. The mixer gives each voice a slot of two blocks: the one
// read last and the one before it, which the resampler reads to interpolate
// the first samples of a block. A new voice gets the slot cleared for the
// channels it has when it starts. A stream that learns its format from its
// data can raise its channel count after that: the new channels must start
// silent too, or the first sample of each carries what the slot held there,
// the previous owner's audio (a click).
//
// Scenarios (run one by naming it):
//
//   pull-before-data     The case of issue #643. An AUTO pull stream set up
//                        stereo (the default) plays before any data has
//                        arrived: the voice must start with the stream's
//                        format, and its first blocks must be silent in both
//                        channels.
//   pull-channels-grow   An AUTO pull stream set up mono receives a stereo
//                        WAV of silence after its voice has started: the
//                        output must stay silent when the voice turns stereo.
//   buffer-channels-grow The same with an AUTO buffer stream.
//   buffer-reset-grow    An AUTO buffer stream plays a stereo sound, is reset
//                        with a mono one, then again with stereo silence: the
//                        right channel, unused while the voice was mono, must
//                        not bring back the first sound when the voice turns
//                        stereo again.
//   buffer-grow-mid-block
//                        buffer-channels-grow at 1.3x: the source is read in
//                        the middle of a mixed block, and the right channel
//                        must be silent in the part of the block before too.
//                        A stereo sound panned hard left is mixed before it
//                        in each block, so the mixer's scratch holds audio in
//                        the right channel there.
//
// Each scenario first plays a stereo sound of constant level and stops it, so
// that the slot the next voice gets holds audio in every channel. The engine
// is mixed by hand, with the device stopped and render-ahead off, so the test
// is the only mixer. Needs no audio device and no assets.
//
//   ./test/common/resample_slot_reuse_test.sh [--asan] [scenario]
#include "bindings.h"
#include "enums.h"
#include "player.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// The plugin's global player, from bindings.cpp.
extern "C" std::unique_ptr<Player> &player;

namespace {
// The stream exports take these as plain ints.
constexpr int kPreserved = 0;
constexpr int kAuto = 4;
constexpr unsigned int kBlock = 512;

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

int64_t gEngineId = 4031;

void onVoiceEnded(unsigned int, double) {}
void onFileLoaded(enum PlayerErrors *e, char *n, unsigned int *h,
                  uint64_t *t) {
    (void)e; (void)n; (void)h; (void)t;
}
void onStateChanged(enum PlayerStateEvents *s) { std::free(s); }
void onMoreData(uint64_t offset) { (void)offset; }

/// A 44.1 kHz 32-bit float WAV of [frames] frames, every sample [level].
std::vector<unsigned char> constantWav(unsigned int channels,
                                       unsigned int frames, float level) {
    const unsigned int rate = 44100;
    const unsigned int frameBytes = channels * 4;
    std::vector<unsigned char> data(44 + frames * frameBytes);
    auto put = [&](size_t offset, unsigned int value, int count) {
        for (int i = 0; i < count; ++i) data[offset + i] = (value >> (8 * i)) & 255;
    };
    std::memcpy(data.data(), "RIFF", 4); put(4, data.size() - 8, 4);
    std::memcpy(data.data() + 8, "WAVEfmt ", 8); put(16, 16, 4);
    put(20, 3, 2); put(22, channels, 2); put(24, rate, 4);
    put(28, rate * frameBytes, 4); put(32, frameBytes, 2); put(34, 32, 2);
    std::memcpy(data.data() + 36, "data", 4); put(40, frames * frameBytes, 4);
    for (unsigned int i = 0; i < frames * channels; ++i)
        std::memcpy(data.data() + 44 + i * 4, &level, 4);
    return data;
}

/// A play() and an unpause (a delivery's buffering check unpauses a voice)
/// post a device start, which the scheduler thread runs later. A start that
/// ran before the test stopped the device again would let it mix the voices
/// first, a period (2048 frames) at a time, which the test never hears. The
/// device's callback mixes nothing while the engine is not marked ready (see
/// Soloud::mEngineReady), which mix() does not look at: the test is the only
/// mixer.
void mixAlone() {
    player->soloud.mEngineReady.store(0);
}

/// Stopping the device again cancels a start still pending, or waits for one
/// under way: the device is stopped while the test mixes.
void keepTheDeviceStopped() {
    EXPECT(stopAudioDevice(1) == PlayerErrors::noError &&
               getAudioDeviceState() == audioDeviceStopped,
           "the device should stop for the test to mix alone");
}

/// The largest absolute sample of each channel in some mixed blocks.
struct Peaks {
    float left = 0;
    float right = 0;
};

/// Mixes [blocks] blocks of the stereo output.
Peaks mix(int blocks) {
    keepTheDeviceStopped();
    float output[kBlock * 2] = {};
    Peaks peaks;
    for (int b = 0; b < blocks; ++b) {
        player->soloud.mix(output, kBlock);
        for (unsigned int i = 0; i < kBlock; ++i) {
            peaks.left = std::fmax(peaks.left, std::fabs(output[2 * i]));
            peaks.right = std::fmax(peaks.right, std::fabs(output[2 * i + 1]));
        }
    }
    return peaks;
}

unsigned int voiceChannels(unsigned int handle) {
    auto &engine = player->soloud;
    engine.lockAudioMutex_internal();
    const int index = engine.getVoiceFromHandle_internal(handle);
    const unsigned int channels =
        index < 0 ? 0 : engine.mVoice[index]->mChannels;
    engine.unlockAudioMutex_internal();
    return channels;
}

unsigned int playVoice(unsigned int hash) {
    unsigned int voice = 0;
    EXPECT(play(hash, 0, 1.0f, 0, false, false, 0, 0, -1, -1, 1, &voice) ==
                   PlayerErrors::noError &&
               voice != 0,
           "play");
    return voice;
}

/// Plays a stereo sound at a constant 0.5 for a few blocks and stops it: the
/// resample slot the next voice gets then holds 0.5 in both channels.
void leaveAudioInTheResampleSlot() {
    std::vector<unsigned char> wav = constantWav(2, 44100, 0.5f);
    char name[] = "constant.wav";
    unsigned int hash = 0;
    EXPECT(loadMem(name, wav.data(), static_cast<int>(wav.size()), 1, &hash) ==
               PlayerErrors::noError,
           "loadMem");
    const unsigned int voice = playVoice(hash);
    const Peaks played = mix(8);
    // 0.5 panned to the center: 0.5 * cos(pi / 4) in each channel.
    EXPECT(played.left > 0.3f && played.right > 0.3f,
           "the constant sound should play: peaks %f %f", played.left,
           played.right);
    stop(voice);
    mix(2);
    EXPECT(getIsValidVoiceHandle(voice) == 0, "the constant sound stopped");
    disposeSound(hash);
}

/// Starts an engine the test mixes by hand, runs [scenario], disposes it.
template <typename Scenario> void withEngine(Scenario scenario) {
    prepareEngineInit(gEngineId++);
    // The last argument is the render-ahead depth: 0 keeps the direct mixing
    // path that mix() drives.
    if (initEngine(-1, 44100, 2048, 2, 1, 0, 0) != PlayerErrors::noError) {
        EXPECT(false, "engine init");
        return;
    }
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged,
                         gEngineId - 1);
    mixAlone();
    leaveAudioInTheResampleSlot();
    scenario();
    dispose();
}

void pullStreamBeforeData() {
    std::printf("pull-before-data: a stereo pull stream plays before its "
                "data\n");
    unsigned int hash = 0;
    // As the example and the Dart defaults set it up: 44.1 kHz stereo, AUTO.
    EXPECT(setPullBufferStream(&hash, 1024 * 1024, 0.75, 44100, 2, kAuto,
                               1024 * 1024, nullptr, nullptr, onMoreData,
                               nullptr) == PlayerErrors::noError,
           "pull stream setup");
    const unsigned int voice = playVoice(hash);
    const unsigned int channels = voiceChannels(voice);
    EXPECT(channels == 2,
           "the voice should start with the stream's 2 channels, has %u",
           channels);
    const Peaks peaks = mix(4);
    EXPECT(peaks.left == 0.0f, "no data yet, the left channel should be "
                               "silent: peak %g", peaks.left);
    EXPECT(peaks.right == 0.0f, "no data yet, the right channel should be "
                                "silent: peak %g", peaks.right);
    stop(voice);
    disposeSound(hash);
}

void pullStreamChannelsGrow() {
    std::printf("pull-channels-grow: a mono pull stream receives stereo "
                "data\n");
    const std::vector<unsigned char> silence = constantWav(2, 44100, 0.0f);
    unsigned int hash = 0;
    EXPECT(setPullBufferStream(&hash, 1024 * 1024, 0.75, 44100, 1, kAuto,
                               silence.size(), nullptr, nullptr, onMoreData,
                               nullptr) == PlayerErrors::noError,
           "pull stream setup");
    const unsigned int voice = playVoice(hash);
    const Peaks before = mix(2);
    EXPECT(before.left == 0.0f && before.right == 0.0f,
           "before the data: peaks %g %g", before.left, before.right);
    EXPECT(addPullBufferDataStream(hash, silence.data(),
                                   static_cast<unsigned int>(silence.size()),
                                   0) == PlayerErrors::noError,
           "delivery");
    const Peaks after = mix(4);
    EXPECT(voiceChannels(voice) == 2, "the voice should turn stereo, has %u",
           voiceChannels(voice));
    EXPECT(after.left == 0.0f && after.right == 0.0f,
           "the stereo silence should be silent: peaks %g %g", after.left,
           after.right);
    stop(voice);
    disposeSound(hash);
}

void bufferStreamChannelsGrow() {
    std::printf("buffer-channels-grow: a mono buffer stream receives stereo "
                "data\n");
    const std::vector<unsigned char> silence = constantWav(2, 44100, 0.0f);
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 1024 * 1024, kPreserved,
                           /*bufferingTimeNeeds*/ 0.0, 44100, 1, kAuto,
                           nullptr, nullptr) == PlayerErrors::noError,
           "buffer stream setup");
    const unsigned int voice = playVoice(hash);
    const Peaks before = mix(2);
    EXPECT(before.left == 0.0f && before.right == 0.0f,
           "before the data: peaks %g %g", before.left, before.right);
    EXPECT(addAudioDataStream(hash, silence.data(),
                              static_cast<unsigned int>(silence.size())) ==
               PlayerErrors::noError,
           "delivery");
    EXPECT(setDataIsEnded(hash) == PlayerErrors::noError, "data end");
    const Peaks after = mix(4);
    EXPECT(voiceChannels(voice) == 2, "the voice should turn stereo, has %u",
           voiceChannels(voice));
    EXPECT(after.left == 0.0f && after.right == 0.0f,
           "the stereo silence should be silent: peaks %g %g", after.left,
           after.right);
    stop(voice);
    disposeSound(hash);
}

void bufferStreamChannelsGrowMidBlock() {
    std::printf("buffer-grow-mid-block: a mono buffer stream at 1.3x receives "
                "stereo data\n");
    std::vector<unsigned char> wav = constantWav(2, 44100 * 4, 0.5f);
    char name[] = "left.wav";
    unsigned int left = 0;
    EXPECT(loadMem(name, wav.data(), static_cast<int>(wav.size()), 1, &left) ==
               PlayerErrors::noError,
           "loadMem");
    const unsigned int leftVoice = playVoice(left);
    setPan(leftVoice, -1.0f);
    // The pan moves over the first block.
    mix(2);
    const std::vector<unsigned char> silence = constantWav(2, 44100, 0.0f);
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 1024 * 1024, kPreserved,
                           /*bufferingTimeNeeds*/ 0.0, 44100, 1, kAuto,
                           nullptr, nullptr) == PlayerErrors::noError,
           "buffer stream setup");
    const unsigned int voice = playVoice(hash);
    // 512 source frames last 394 output frames: the reads fall inside the
    // blocks of the mixer.
    setRelativePlaySpeed(voice, 1.3f);
    const Peaks before = mix(3);
    EXPECT(before.right == 0.0f, "before the data: right peak %g", before.right);
    EXPECT(before.left > 0.3f, "the sound on the left plays: left peak %g",
           before.left);
    EXPECT(addAudioDataStream(hash, silence.data(),
                              static_cast<unsigned int>(silence.size())) ==
               PlayerErrors::noError,
           "delivery");
    EXPECT(setDataIsEnded(hash) == PlayerErrors::noError, "data end");
    const Peaks after = mix(4);
    EXPECT(voiceChannels(voice) == 2, "the voice should turn stereo, has %u",
           voiceChannels(voice));
    EXPECT(after.right == 0.0f,
           "the stereo silence should leave the right channel silent: peak %g",
           after.right);
    stop(voice);
    stop(leftVoice);
    disposeSound(hash);
    disposeSound(left);
}

void bufferStreamResetChannelsGrow() {
    std::printf("buffer-reset-grow: a buffer stream goes stereo, mono, "
                "stereo\n");
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 1024 * 1024, kPreserved,
                           /*bufferingTimeNeeds*/ 0.0, 44100, 2, kAuto,
                           nullptr, nullptr) == PlayerErrors::noError,
           "buffer stream setup");
    const std::vector<unsigned char> loud = constantWav(2, 44100, 0.5f);
    EXPECT(addAudioDataStream(hash, loud.data(),
                              static_cast<unsigned int>(loud.size())) ==
               PlayerErrors::noError,
           "stereo delivery");
    const unsigned int voice = playVoice(hash);
    const Peaks played = mix(8);
    EXPECT(played.right > 0.3f, "the stereo sound should play: right peak %f",
           played.right);

    const std::vector<unsigned char> mono = constantWav(1, 44100, 0.0f);
    EXPECT(resetBufferStream(hash) == PlayerErrors::noError, "first reset");
    EXPECT(addAudioDataStream(hash, mono.data(),
                              static_cast<unsigned int>(mono.size())) ==
               PlayerErrors::noError,
           "mono delivery");
    mix(4);
    EXPECT(voiceChannels(voice) == 1, "the voice should turn mono, has %u",
           voiceChannels(voice));

    const std::vector<unsigned char> silence = constantWav(2, 44100, 0.0f);
    EXPECT(resetBufferStream(hash) == PlayerErrors::noError, "second reset");
    EXPECT(addAudioDataStream(hash, silence.data(),
                              static_cast<unsigned int>(silence.size())) ==
               PlayerErrors::noError,
           "stereo silence delivery");
    const Peaks after = mix(4);
    EXPECT(voiceChannels(voice) == 2, "the voice should turn stereo, has %u",
           voiceChannels(voice));
    EXPECT(after.left == 0.0f && after.right == 0.0f,
           "the stereo silence should be silent: peaks %g %g", after.left,
           after.right);
    stop(voice);
    disposeSound(hash);
}
} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&](const char *name) { return only.empty() || only == name; };

    if (want("pull-before-data")) withEngine(pullStreamBeforeData);
    if (want("pull-channels-grow")) withEngine(pullStreamChannelsGrow);
    if (want("buffer-channels-grow")) withEngine(bufferStreamChannelsGrow);
    if (want("buffer-reset-grow")) withEngine(bufferStreamResetChannelsGrow);
    if (want("buffer-grow-mid-block")) withEngine(bufferStreamChannelsGrowMidBlock);

    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures ? 1 : 0;
}
