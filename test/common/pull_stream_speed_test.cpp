// A pull stream's voice keeps the relative play speed set on it (issue #644).
// The voice reads its stream's format again on every block it mixes; that
// must not undo the speed, which SoLoud keeps in the voice's mixing rate.
//
// Scenarios (run one by naming it):
//
//   speed              2x set on a playing voice holds while it keeps
//                      playing.
//   speed-before-data  2x set before any data has arrived holds once the
//                      first chunk's format has been adopted.
//   speed-seek         2x holds across a seek inside the buffer and a rewind,
//                      which discards the buffer and asks for the data again.
//   speed-rate         A 22.05 kHz source at 2x: the voice takes the
//                      source's rate and keeps the speed on top of it.
//   preserve, preserve-before-data, preserve-seek, preserve-rate
//                      The same with the voice keeping its pitch
//                      (setPreservePitch): 2x sounds as 1x, and the position
//                      still moves at 2x. Turned off again, 2x changes the
//                      pitch again.
//
// Each scenario starts its own engine and mixes it by hand, with the device
// stopped and render-ahead off, so the test is the only mixer. The data is a
// WAV of a 1 kHz tone made in memory, fed in 16 KB chunks as the stream asks
// for them. The pitch is measured by the tone's positive zero crossings in
// 5120 engine frames: about 116 at normal speed, about 233 at double speed.
// Needs no audio device and no assets.
//
//   ./test/common/pull_stream_speed_test.sh [--asan] [scenario]
#include "bindings.h"
#include "enums.h"
#include "player.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// The plugin's global player, from bindings.cpp.
extern "C" std::unique_ptr<Player> &player;

namespace {
// setPullBufferStream() takes the format as a plain int.
constexpr int kAuto = 4;
constexpr size_t kChunk = 16 * 1024;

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

int64_t gEngineId = 4041;

void onVoiceEnded(unsigned int, double) {}
void onFileLoaded(enum PlayerErrors *e, char *n, unsigned int *h,
                  uint64_t *t) {
    (void)e; (void)n; (void)h; (void)t;
}
void onStateChanged(enum PlayerStateEvents *s) { std::free(s); }

std::mutex gRequestsMutex;
std::deque<uint64_t> gRequests;
void onMoreData(uint64_t offset) {
    std::lock_guard<std::mutex> lock(gRequestsMutex);
    gRequests.push_back(offset);
}

/// A mono 32-bit float WAV file holding [frames] frames of a 1 kHz tone.
std::vector<unsigned char> toneWav(unsigned int rate, unsigned int frames) {
    std::vector<unsigned char> data(44 + frames * 4);
    auto put = [&](size_t offset, unsigned int value, int count) {
        for (int i = 0; i < count; ++i) data[offset + i] = (value >> (8 * i)) & 255;
    };
    std::memcpy(data.data(), "RIFF", 4); put(4, data.size() - 8, 4);
    std::memcpy(data.data() + 8, "WAVEfmt ", 8); put(16, 16, 4);
    put(20, 3, 2); put(22, 1, 2); put(24, rate, 4); put(28, rate * 4, 4);
    put(32, 4, 2); put(34, 32, 2);
    std::memcpy(data.data() + 36, "data", 4); put(40, frames * 4, 4);
    for (unsigned int i = 0; i < frames; ++i) {
        const float sample =
            0.25f * std::sin(2.0 * 3.141592653589793 * 1000.0 * i / rate);
        std::memcpy(data.data() + 44 + i * 4, &sample, 4);
    }
    return data;
}

/// A pull stream over a WAV in memory, and its voice.
struct Stream {
    std::vector<unsigned char> wav;
    unsigned int hash = 0;
    unsigned int voice = 0;

    explicit Stream(unsigned int rate) : wav(toneWav(rate, rate * 4)) {
        {
            std::lock_guard<std::mutex> lock(gRequestsMutex);
            gRequests.clear();
        }
        // Set up as the Dart defaults do: 44.1 kHz stereo, AUTO. The data's
        // own header decides.
        EXPECT(setPullBufferStream(&hash, 1024 * 1024, 0.75, 44100, 2, kAuto,
                                   wav.size(), nullptr, nullptr, onMoreData,
                                   nullptr) == PlayerErrors::noError,
               "pull stream setup");
    }

    ~Stream() {
        if (voice != 0) stop(voice);
        disposeSound(hash);
    }

    /// Answers the requests made so far, each with a chunk from its offset.
    void feed() {
        for (;;) {
            uint64_t offset;
            {
                std::lock_guard<std::mutex> lock(gRequestsMutex);
                if (gRequests.empty()) return;
                offset = gRequests.front();
                gRequests.pop_front();
            }
            if (offset >= wav.size()) continue;
            const uint64_t end = std::min<uint64_t>(wav.size(), offset + kChunk);
            addPullBufferDataStream(hash, wav.data() + offset,
                                    static_cast<unsigned int>(end - offset),
                                    offset);
        }
    }

    void play() {
        EXPECT(::play(hash, 0, 0.2f, 0, false, false, 0, 0, -1, -1, 1,
                      &voice) == PlayerErrors::noError &&
                   voice != 0,
               "play");
    }

    float baseRate() const {
        auto &engine = player->soloud;
        engine.lockAudioMutex_internal();
        const int index = engine.getVoiceFromHandle_internal(voice);
        const float rate = index < 0 ? 0 : engine.mVoice[index]->mBaseSamplerate;
        engine.unlockAudioMutex_internal();
        return rate;
    }
};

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

/// Mixes [blocks] blocks of 512 frames, feeding the stream between them.
void mixBlocks(Stream &stream, int blocks) {
    float output[512 * 2] = {};
    for (int i = 0; i < blocks; ++i) {
        stream.feed();
        keepTheDeviceStopped();
        player->soloud.mix(output, 512);
    }
    stream.feed();
}

/// Positive zero crossings of the left channel in 5120 engine frames.
int crossings(Stream &stream) {
    float output[512 * 2] = {};
    int count = 0;
    float previous = 0;
    for (int block = 0; block < 10; ++block) {
        stream.feed();
        keepTheDeviceStopped();
        player->soloud.mix(output, 512);
        for (int i = 0; i < 512; ++i) {
            const float sample = output[2 * i];
            if (previous <= 0 && sample > 0) ++count;
            previous = sample;
        }
    }
    return count;
}

bool normalSpeed(int count) { return count >= 112 && count <= 120; }
bool doubleSpeed(int count) { return count >= 224 && count <= 240; }

// Whether the scenario runs with the voice keeping its pitch.
bool gPreserve = false;

/// The crossings of 2x: those of 1x when the voice keeps its pitch.
bool twiceAsFast(int count) {
    return gPreserve ? normalSpeed(count) : doubleSpeed(count);
}

const char *pitchKept() { return gPreserve ? " (keeping the pitch)" : ""; }

void keepThePitch(Stream &stream) {
    if (!gPreserve) return;
    EXPECT(setPreservePitch(stream.voice, true, PRESERVE_PITCH_SPEECH) == PlayerErrors::noError,
           "setPreservePitch");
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
    scenario();
    dispose();
}

void speedHolds() {
    std::printf("%s: 2x set on a playing voice%s\n",
                gPreserve ? "preserve" : "speed", pitchKept());
    Stream stream(44100);
    stream.play();
    keepThePitch(stream);
    mixBlocks(stream, 8);
    const int before = crossings(stream);
    EXPECT(normalSpeed(before), "1x before the change: %d crossings (1x is "
                                "about 116)", before);
    setRelativePlaySpeed(stream.voice, 2.0f);
    const double from = getPosition(stream.voice);
    // Long enough for the voice to read its format again many times.
    mixBlocks(stream, 20);
    const double moved = getPosition(stream.voice) - from;
    EXPECT(std::fabs(moved - 2 * 20 * 512 / 44100.0) < 0.005,
           "the position should move at 2x: %.4f s in 20 blocks, not %.4f",
           moved, 2 * 20 * 512 / 44100.0);
    const int after = crossings(stream);
    EXPECT(twiceAsFast(after), "2x should hold%s: %d crossings (2x is about "
                               "233, 1x about 116)", pitchKept(), after);
    if (!gPreserve) return;
    EXPECT(getPreservePitch(stream.voice), "getPreservePitch");
    EXPECT(setPreservePitch(stream.voice, false, PRESERVE_PITCH_SPEECH) == PlayerErrors::noError,
           "setPreservePitch(false)");
    EXPECT(!getPreservePitch(stream.voice), "getPreservePitch after false");
    mixBlocks(stream, 8);
    const int off = crossings(stream);
    EXPECT(doubleSpeed(off), "turned off, 2x should change the pitch again: "
                             "%d crossings (2x is about 233)", off);
}

void speedSetBeforeTheData() {
    std::printf("%s: 2x set before the first chunk%s\n",
                gPreserve ? "preserve-before-data" : "speed-before-data",
                pitchKept());
    Stream stream(44100);
    stream.play();
    keepThePitch(stream);
    // The stream does not know its format yet: the switch waits for it.
    EXPECT(getPreservePitch(stream.voice) == gPreserve,
           "getPreservePitch before the data");
    setRelativePlaySpeed(stream.voice, 2.0f);
    mixBlocks(stream, 8);
    const int count = crossings(stream);
    EXPECT(twiceAsFast(count),
           "2x set before the first chunk should survive the format's "
           "adoption%s: %d crossings (2x is about 233, 1x about 116)",
           pitchKept(), count);
    EXPECT(getPreservePitch(stream.voice) == gPreserve,
           "getPreservePitch after the data");
}

void speedKeptAcrossSeeks() {
    std::printf("%s: 2x kept across seeks%s\n",
                gPreserve ? "preserve-seek" : "speed-seek", pitchKept());
    Stream stream(44100);
    stream.play();
    keepThePitch(stream);
    setRelativePlaySpeed(stream.voice, 2.0f);
    mixBlocks(stream, 30);
    EXPECT(seek(stream.voice, 0.2f) == PlayerErrors::noError,
           "seek inside the buffer");
    mixBlocks(stream, 2);
    const int inBuffer = crossings(stream);
    EXPECT(twiceAsFast(inBuffer), "2x after a seek inside the buffer%s: %d "
                                  "crossings", pitchKept(), inBuffer);
    EXPECT(seek(stream.voice, 0.0f) == PlayerErrors::noError, "rewind");
    mixBlocks(stream, 8);
    const int rewound = crossings(stream);
    EXPECT(twiceAsFast(rewound), "2x after a rewind%s: %d crossings",
           pitchKept(), rewound);
}

void speedOnTheSourceRate() {
    std::printf("%s: 2x on a 22.05 kHz source%s\n",
                gPreserve ? "preserve-rate" : "speed-rate", pitchKept());
    Stream stream(22050);
    stream.play();
    keepThePitch(stream);
    setRelativePlaySpeed(stream.voice, 2.0f);
    mixBlocks(stream, 20);
    EXPECT(stream.baseRate() == 22050, "the voice should take the source's "
                                       "rate, has %.0f", stream.baseRate());
    const int count = crossings(stream);
    EXPECT(twiceAsFast(count), "2x on the source's rate%s: %d crossings (2x "
                               "is about 233, 1x about 116)", pitchKept(),
           count);
}
} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&](const char *name) { return only.empty() || only == name; };

    if (want("speed")) withEngine(speedHolds);
    if (want("speed-before-data")) withEngine(speedSetBeforeTheData);
    if (want("speed-seek")) withEngine(speedKeptAcrossSeeks);
    if (want("speed-rate")) withEngine(speedOnTheSourceRate);
    gPreserve = true;
    if (want("preserve")) withEngine(speedHolds);
    if (want("preserve-before-data")) withEngine(speedSetBeforeTheData);
    if (want("preserve-seek")) withEngine(speedKeptAcrossSeeks);
    if (want("preserve-rate")) withEngine(speedOnTheSourceRate);

    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures ? 1 : 0;
}
