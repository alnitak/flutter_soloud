// A pull stream whose voice is sought before the stream can tell where in the
// file the target is (issue #650): no data has arrived yet, or the data so far
// does not tell the duration. The voice must wait at the target and play from
// there. It used to play the start of the file until the seek could be done.
//
// Scenarios (run one by naming it):
//
//   before-data   play() and seek() before the first data, the voice started
//                 paused or playing, for each format and several chunk sizes,
//                 each request answered 0.23 s later. Nothing from before the
//                 target may be heard, the position is the target at once,
//                 and no offset is asked for twice.
//   while-playing The same seek on a voice that plays, with the duration
//                 still unknown: the voice stops playing at once.
//   looping       before-data with a looping voice: waiting for the data must
//                 not send it back to its loop point.
//   no-duration   The last page of the file is missing, so the duration is
//                 never known: the stream decodes on to the target, and
//                 starts again from 0 for a target it no longer has. The
//                 position is exact then.
//   all-delivered The same file delivered whole before the seek: no data is
//                 left to ask for, and the mixer decodes on to the target.
//   replaced      A second seek replaces one that is still waiting: to a
//                 nearer target, to the start.
//   in-a-row      Seeks one right after the other on a voice that plays, as a
//                 slider makes them: the data of the first ones has not come
//                 when the last one is made. The offset asked for must be the
//                 one of the target: a WAV decoded from between two frames is
//                 noise at full scale. Also for a WAV in ADPCM, whose frames
//                 are in blocks. The audio is at its level at once: a decoder
//                 that starts in the middle of an Opus file fades in, and
//                 needs data from before the target.
//   past-the-end  A target past the end of the file: the voice ends, playing
//                 nothing, also when the duration is never known.
//
// The audio is made in memory: a tone whose frequency tells the part of the
// file (see Part), with some noise so that the files are not too small for
// their duration to be looked for in their last 64 KB. It is encoded as WAV,
// Ogg Vorbis and Ogg Opus (the MP3 cases are in pull_mp3_seek_test.cpp).
//
// Each case starts its own engine and mixes it by hand, with the device
// stopped and render-ahead off, so the test is the only mixer. Needs no audio
// device and no assets.
//
//   ./test/common/pull_stream_early_seek_test.sh [--asan] [scenario]
#include "bindings.h"
#include "enums.h"
#include "player.h"

#include "../support/ogg_stream_fixtures.h"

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
constexpr int kAuto = 4; // setPullBufferStream() takes the format as an int.
constexpr unsigned int kRate = 44100; // the engine's
constexpr unsigned int kBlock = 512;
constexpr double kBlockTime = static_cast<double>(kBlock) / kRate;
// Blocks between a request and its answer: 0.23 s.
constexpr int kLatency = 20;

// The audio: 20 s in three parts, each with its tone.
constexpr double kMiddleStart = 4.0;
constexpr double kEndStart = 10.0;
constexpr double kSeconds = 20.0;
constexpr double kStartTone = 500, kMiddleTone = 1500, kEndTone = 3000;
// One second before the last part: the change of tone tells where the voice
// really plays.
constexpr double kTarget = 9.0;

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

int64_t gEngineId = 4081;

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
std::vector<uint64_t> gLog; // every offset asked for
std::vector<bool> gBuffering;
double gDuration = 0;
int gNow = 0; // blocks mixed

void onMoreData(uint64_t offset) {
    std::lock_guard<std::mutex> lock(gMutex);
    gRequests.push_back({offset, gNow + kLatency});
    gLog.push_back(offset);
}
void onBuffering(bool isBuffering, unsigned int handle, double time) {
    (void)handle; (void)time;
    std::lock_guard<std::mutex> lock(gMutex);
    gBuffering.push_back(isBuffering);
}
void onDuration(double duration) {
    std::lock_guard<std::mutex> lock(gMutex);
    gDuration = duration;
}

/// The audio at [rate], interleaved stereo.
std::vector<float> audio(unsigned int rate) {
    const size_t frames = static_cast<size_t>(kSeconds * rate);
    std::vector<float> samples(frames * 2);
    uint32_t seed = 1;
    for (size_t i = 0; i < frames; ++i) {
        const double time = static_cast<double>(i) / rate;
        const double tone = time < kMiddleStart ? kStartTone
                            : time < kEndStart  ? kMiddleTone
                                                : kEndTone;
        const double value = 0.4 * std::sin(2 * M_PI * tone * time);
        for (int c = 0; c < 2; ++c) {
            seed = seed * 1664525u + 1013904223u;
            samples[i * 2 + c] = static_cast<float>(
                value + 0.04 * (((seed >> 8) & 0xffff) / 32768.0 - 1.0));
        }
    }
    return samples;
}

struct File {
    std::string name;
    std::vector<unsigned char> bytes;
    /// How far the audio a seek brings can be from its target: the offset of
    /// a compressed file is estimated from its duration.
    double tolerance;
};

File wavFile() {
    const std::vector<float> samples = audio(kRate);
    const uint32_t size = static_cast<uint32_t>(samples.size() * 4);
    std::vector<unsigned char> data(44 + size);
    auto put = [&](size_t offset, uint32_t value, int count) {
        for (int i = 0; i < count; ++i) data[offset + i] = (value >> (8 * i)) & 255;
    };
    std::memcpy(data.data(), "RIFF", 4); put(4, size + 36, 4);
    std::memcpy(data.data() + 8, "WAVEfmt ", 8); put(16, 16, 4);
    put(20, 3, 2); put(22, 2, 2); put(24, kRate, 4); put(28, kRate * 8, 4);
    put(32, 8, 2); put(34, 32, 2);
    std::memcpy(data.data() + 36, "data", 4); put(40, size, 4);
    std::memcpy(data.data() + 44, samples.data(), size);
    return {"WAV", data, 0.03};
}

/// The audio as stereo IMA ADPCM, 4 bits per sample in blocks of 2048 bytes.
File adpcmFile() {
    static const int kSteps[89] = {
        7,     8,     9,     10,    11,    12,    13,    14,    16,    17,
        19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
        50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
        130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
        337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
        876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
        2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
        5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    static const int kIndexes[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    constexpr size_t kBlockBytes = 2048, kFrames = (kBlockBytes - 8) + 1;
    const std::vector<float> samples = audio(kRate);
    const size_t blocks = samples.size() / 2 / kFrames;
    std::vector<unsigned char> data;
    auto put = [&](uint32_t value, int count) {
        for (int i = 0; i < count; ++i) data.push_back((value >> (8 * i)) & 255);
    };
    auto tag = [&](const char *name) { data.insert(data.end(), name, name + 4); };
    tag("RIFF"); put(static_cast<uint32_t>(blocks * kBlockBytes + 40), 4);
    tag("WAVE"); tag("fmt "); put(20, 4);
    put(0x11, 2); put(2, 2); put(kRate, 4);
    put(static_cast<uint32_t>(kRate * kBlockBytes / kFrames), 4);
    put(kBlockBytes, 2); put(4, 2); put(2, 2); put(kFrames, 2);
    tag("data"); put(static_cast<uint32_t>(blocks * kBlockBytes), 4);
    int index[2] = {0, 0};
    for (size_t block = 0; block < blocks; ++block) {
        auto sample = [&](size_t frame, int c) {
            return static_cast<int>(
                samples[(block * kFrames + frame) * 2 + c] * 32767);
        };
        int predictor[2];
        for (int c = 0; c < 2; ++c) {
            predictor[c] = sample(0, c);
            put(static_cast<uint32_t>(predictor[c]), 2);
            put(static_cast<uint32_t>(index[c]), 2);
        }
        auto code = [&](size_t frame, int c) {
            const int step = kSteps[index[c]];
            int diff = sample(frame, c) - predictor[c];
            int bits = diff < 0 ? 8 : 0;
            diff = std::abs(diff);
            int delta = step >> 3;
            for (int bit = 4, part = step; bit; bit >>= 1, part >>= 1)
                if (diff >= part) { bits |= bit; diff -= part; delta += part; }
            predictor[c] = std::clamp(
                predictor[c] + (bits & 8 ? -delta : delta), -32768, 32767);
            index[c] = std::clamp(index[c] + kIndexes[bits & 7], 0, 88);
            return bits;
        };
        // Eight samples of the left channel, then eight of the right.
        for (size_t frame = 1; frame < kFrames; frame += 8)
            for (int c = 0; c < 2; ++c)
                for (size_t i = 0; i < 8; i += 2) {
                    const int low = code(frame + i, c);
                    put(static_cast<uint32_t>(low | code(frame + i + 1, c) << 4), 1);
                }
    }
    return {"ADPCM WAV", data, 0.03};
}

File vorbisFile() {
    oggfx::VorbisOptions options;
    options.rate = kRate;
    options.signal = audio(kRate);
    options.frames = options.signal.size() / 2;
    oggfx::VorbisFixture fixture;
    EXPECT(oggfx::encodeVorbis(options, fixture), "Vorbis fixture");
    return {"Vorbis", fixture.file, 1.0};
}

File opusFile() {
    oggfx::OpusOptions options;
    options.signal = audio(48000);
    options.frames = options.signal.size() / 2;
    options.bitrate = 96000;
    oggfx::OpusFixture fixture;
    EXPECT(oggfx::encodeOpus(options, fixture), "Opus fixture");
    return {"Opus", fixture.file, 1.0};
}

/// [file] without its last Ogg page, the one that tells the duration.
File withoutLastPage(File file) {
    size_t last = file.bytes.size() - 4;
    while (last > 0 && std::memcmp(file.bytes.data() + last, "OggS", 4) != 0)
        --last;
    EXPECT(last > 65536, "%s: the file should be longer than its tail (%zu)",
           file.name.c_str(), last);
    file.bytes.resize(last);
    file.name += " without its last page";
    file.tolerance = 0.03;
    return file;
}

const std::vector<File> &files() {
    static const std::vector<File> all = {wavFile(), vorbisFile(), opusFile()};
    return all;
}

/// The amplitude of [tone] in the left channel of a block.
double levelOf(const float *block, double tone) {
    double re = 0, im = 0;
    for (unsigned int i = 0; i < kBlock; ++i) {
        const double angle = 2 * M_PI * tone * i / kRate;
        re += block[i * 2] * std::cos(angle);
        im += block[i * 2] * std::sin(angle);
    }
    return 2 * std::sqrt(re * re + im * im) / kBlock;
}

/// What the test heard since listen() started.
struct Heard {
    int startBlocks = 0;       ///< blocks with the tone of the first part
    int blocks = 0;            ///< blocks with any tone
    double middleAt = -1;      ///< the position when the middle part began
    double changeAt = -1;      ///< the position when the last part began
    double firstPosition = -1; ///< the position when the first tone came
    float peak = 0;            ///< the loudest sample
};

/// A play and a delivery that resumes the voice start the device, which would
/// mix a buffer of its own before the test stops it. It never starts here, and
/// the test is the only mixer.
void mixAlone() {
    stopAudioDevice(1);
    player->soloud.mBackendResumeFunc = [](SoLoud::Soloud *) {
        return static_cast<SoLoud::result>(SoLoud::SO_NO_ERROR);
    };
}

/// An engine mixed by hand and a pull stream over [file] with its voice.
struct Session {
    const File &file;
    const size_t chunk;
    unsigned int hash = 0;
    unsigned int voice = 0;

    /// [bufferBytes]: the decoded buffer; 2 MB hold about 6 s.
    Session(const File &file, size_t chunk,
            unsigned int bufferBytes = 2u << 20)
        : file(file), chunk(chunk) {
        prepareEngineInit(gEngineId);
        EXPECT(initEngine(-1, kRate, 2048, 2, 1, 0, 0) == PlayerErrors::noError,
               "engine init");
        mixAlone();
        setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged,
                             gEngineId++);
        {
            std::lock_guard<std::mutex> lock(gMutex);
            gRequests.clear();
            gLog.clear();
            gBuffering.clear();
            gDuration = 0;
            gNow = 0;
        }
        EXPECT(setPullBufferStream(&hash, bufferBytes, 0.75, kRate, 2, kAuto,
                                   file.bytes.size(), onBuffering, nullptr,
                                   onMoreData, onDuration) ==
                   PlayerErrors::noError,
               "pull stream setup");
    }
    ~Session() { dispose(); }

    void play(bool paused, bool looping = false) {
        EXPECT(::play(hash, 0, 1.0f, 0, paused, looping, 0, 0, -1, -1, 1,
                      &voice) == PlayerErrors::noError &&
                   voice != 0,
               "play");
    }

    /// Answers the requests that are due.
    void feed() {
        for (;;) {
            Request request;
            {
                std::lock_guard<std::mutex> lock(gMutex);
                if (gRequests.empty() || gRequests.front().due > gNow) return;
                request = gRequests.front();
                gRequests.pop_front();
            }
            if (request.offset >= file.bytes.size()) continue;
            const size_t size = std::min<size_t>(
                chunk, file.bytes.size() - static_cast<size_t>(request.offset));
            addPullBufferDataStream(hash, file.bytes.data() + request.offset,
                                    static_cast<unsigned int>(size),
                                    request.offset);
        }
    }

    /// Mixes [seconds], feeding the stream. Stops when the voice ends.
    Heard listen(double seconds, bool feeding = true) {
        Heard heard;
        float block[kBlock * 2];
        const int blocks = static_cast<int>(seconds / kBlockTime);
        for (int i = 0; i < blocks && getIsValidVoiceHandle(voice); ++i) {
            if (feeding) feed();
            player->soloud.mix(block, kBlock);
            {
                std::lock_guard<std::mutex> lock(gMutex);
                ++gNow;
            }
            // Not std::max(): a NaN must not pass for silence.
            for (float sample : block)
                if (!(std::fabs(sample) <= heard.peak))
                    heard.peak = std::fabs(sample);
            const bool start = levelOf(block, kStartTone) > 0.1;
            const bool middle = levelOf(block, kMiddleTone) > 0.1;
            const bool end = levelOf(block, kEndTone) > 0.1;
            if (start) ++heard.startBlocks;
            if (start || middle || end) {
                if (heard.blocks++ == 0)
                    heard.firstPosition = getPosition(voice);
            }
            if (middle && heard.middleAt < 0)
                heard.middleAt = getPosition(voice);
            if (end && heard.changeAt < 0) heard.changeAt = getPosition(voice);
        }
        return heard;
    }

    /// The most times any offset has been asked for.
    size_t mostRepeats() {
        std::lock_guard<std::mutex> lock(gMutex);
        size_t most = 0;
        for (uint64_t offset : gLog)
            most = std::max<size_t>(
                most, std::count(gLog.begin(), gLog.end(), offset));
        return most;
    }
    bool askedFor(uint64_t offset) {
        std::lock_guard<std::mutex> lock(gMutex);
        return std::count(gLog.begin(), gLog.end(), offset) > 0;
    }
    double duration() {
        std::lock_guard<std::mutex> lock(gMutex);
        return gDuration;
    }
};

/// Checks what was heard after a seek to kTarget.
void expectPlayedFromTheTarget(const std::string &what, const File &file,
                               const Heard &heard) {
    EXPECT(heard.startBlocks == 0,
           "%s: %.0f ms of the start of the file were heard", what.c_str(),
           heard.startBlocks * kBlockTime * 1000);
    EXPECT(heard.blocks > 0 &&
               std::fabs(heard.firstPosition - kTarget) < 3 * kBlockTime,
           "%s: the audio should start at %.2f s, started at %.3f s",
           what.c_str(), kTarget, heard.firstPosition);
    EXPECT(heard.changeAt > 0 &&
               std::fabs(heard.changeAt - kEndStart) < file.tolerance,
           "%s: the tone of the last part starts at %.2f s in the file, was "
           "heard at %.3f s",
           what.c_str(), kEndStart, heard.changeAt);
}

void beforeData(bool looping) {
    std::printf("%s: a seek before the first data%s\n",
                looping ? "looping" : "before-data",
                looping ? ", on a looping voice" : "");
    for (const File &file : files()) {
        for (size_t chunk : {10u * 1024u, 32u * 1024u, 128u * 1024u}) {
            for (bool paused : {true, false}) {
                const std::string what =
                    file.name + ", chunks of " + std::to_string(chunk / 1024) +
                    " KB, " + (paused ? "started paused" : "playing");
                Session session(file, chunk);
                session.play(paused, looping);
                EXPECT(seek(session.voice, static_cast<float>(kTarget)) ==
                           PlayerErrors::noError,
                       "%s: seek", what.c_str());
                EXPECT(std::fabs(getPosition(session.voice) - kTarget) < 1e-3,
                       "%s: the position should be the target at once, is "
                       "%.3f s",
                       what.c_str(), getPosition(session.voice));
                setPause(session.voice, false);
                // Two blocks in: the voice waits, and says where.
                Heard waiting = session.listen(5 * kBlockTime);
                EXPECT(waiting.blocks == 0 &&
                           std::fabs(getPosition(session.voice) - kTarget) <
                               1e-3,
                       "%s: the voice should wait at the target, is at %.3f s",
                       what.c_str(), getPosition(session.voice));
                {
                    std::lock_guard<std::mutex> lock(gMutex);
                    EXPECT(gBuffering.size() == 1 && gBuffering[0],
                           "%s: the wait should be reported as buffering once "
                           "(%zu reports)",
                           what.c_str(), gBuffering.size());
                }
                // 10 KB of WAV are 30 ms of audio: answered that late, they
                // play in short pieces.
                const Heard heard = session.listen(
                    file.name == "WAV" && chunk < 128 * 1024 ? 25 : 8);
                expectPlayedFromTheTarget(what, file, heard);
                EXPECT(session.mostRepeats() == 1,
                       "%s: an offset was asked for %zu times", what.c_str(),
                       session.mostRepeats());
                EXPECT(std::fabs(session.duration() - kSeconds) < 0.1,
                       "%s: duration reported %.3f s", what.c_str(),
                       session.duration());
            }
        }
    }
}

void whilePlaying() {
    std::printf("while-playing: a seek with the duration still unknown, on a "
                "voice that plays\n");
    for (const File &file : files()) {
        if (file.name == "WAV") continue; // its header tells the duration
        Session session(file, 32 * 1024);
        session.play(false);
        // The first chunk plays; what follows is not answered, so the
        // duration stays unknown.
        Heard heard = session.listen((kLatency + 1) * kBlockTime);
        heard = session.listen(0.5, /*feeding*/ false);
        EXPECT(heard.startBlocks > 20 && session.duration() == 0,
               "%s: the start should play, with no duration yet (%d blocks, "
               "%.2f s)",
               file.name.c_str(), heard.startBlocks, session.duration());
        seek(session.voice, static_cast<float>(kTarget));
        EXPECT(std::fabs(getPosition(session.voice) - kTarget) < 1e-3,
               "%s: the position should be the target at once, is %.3f s",
               file.name.c_str(), getPosition(session.voice));
        heard = session.listen(8);
        expectPlayedFromTheTarget(file.name, file, heard);
    }
}

void noDuration() {
    std::printf("no-duration: the duration is never known\n");
    for (size_t i = 1; i < files().size(); ++i) {
        const File file = withoutLastPage(files()[i]);
        Session session(file, 32 * 1024);
        session.play(false);
        seek(session.voice, static_cast<float>(kTarget));
        Heard heard = session.listen(8);
        expectPlayedFromTheTarget(file.name, file, heard);
        EXPECT(session.duration() == 0, "%s: no duration should be reported, "
                                        "got %.2f s",
               file.name.c_str(), session.duration());

        // Back to a target the decoder has indexed on its way: the feed
        // goes there. The decoder then knows the pages from there on only,
        // so a target before it can be reached only from the start.
        seek(session.voice, 8.0f);
        session.listen(8);
        EXPECT(session.mostRepeats() <= 2 && getPosition(session.voice) > 14,
               "%s: the voice should play on from 8 s, is at %.3f s",
               file.name.c_str(), getPosition(session.voice));
        {
            std::lock_guard<std::mutex> lock(gMutex);
            gLog.clear();
        }
        seek(session.voice, 3.0f);
        EXPECT(std::fabs(getPosition(session.voice) - 3.0) < 1e-3,
               "%s: the position should be 3 s at once, is %.3f s",
               file.name.c_str(), getPosition(session.voice));
        heard = session.listen(4);
        EXPECT(session.askedFor(0), "%s: the stream should start again from 0",
               file.name.c_str());
        EXPECT(std::fabs(heard.firstPosition - 3.0) < 3 * kBlockTime &&
                   std::fabs(heard.middleAt - kMiddleStart) < file.tolerance,
               "%s: the audio should start at 3 s and change at %.0f s: "
               "%.3f s, %.3f s",
               file.name.c_str(), kMiddleStart, heard.firstPosition,
               heard.middleAt);
    }
}

void allDelivered() {
    std::printf("all-delivered: the whole file is there, the duration is "
                "not\n");
    for (size_t i = 1; i < files().size(); ++i) {
        const File file = withoutLastPage(files()[i]);
        // The buffer holds 1.5 s, so the rest waits in the decoder.
        Session session(file, file.bytes.size(), 512 * 1024);
        session.play(false);
        Heard heard = session.listen(1);
        EXPECT(heard.startBlocks > 20, "%s: the start should play",
               file.name.c_str());
        seek(session.voice, static_cast<float>(kTarget));
        heard = session.listen(8);
        expectPlayedFromTheTarget(file.name, file, heard);
        EXPECT(session.mostRepeats() == 1,
               "%s: nothing should be asked for again", file.name.c_str());
    }
}

void replaced() {
    std::printf("replaced: a seek replaces one that waits\n");
    for (const File &file : files()) {
        for (float target : {5.0f, 0.0f}) {
            Session session(file, 32 * 1024);
            session.play(false);
            seek(session.voice, 15.0f);
            session.listen(5 * kBlockTime);
            seek(session.voice, target);
            EXPECT(std::fabs(getPosition(session.voice) - target) < 1e-3,
                   "%s: the position should be %.0f s, is %.3f s",
                   file.name.c_str(), target, getPosition(session.voice));
            const Heard heard = session.listen(3);
            const double position = getPosition(session.voice);
            EXPECT(heard.blocks > 0 && position > target && position < target + 3,
                   "%s: the voice should play from %.0f s, is at %.3f s after "
                   "3 s",
                   file.name.c_str(), target, position);
            EXPECT((heard.startBlocks > 0) == (target < kMiddleStart),
                   "%s: sought to %.0f s, the start was heard for %.0f ms",
                   file.name.c_str(), target,
                   heard.startBlocks * kBlockTime * 1000);
        }
    }
}

void inARow() {
    std::printf("in-a-row: seeks one right after the other\n");
    std::vector<File> all = files();
    all.push_back(adpcmFile());
    for (const File &file : all) {
        for (const std::vector<float> &before :
             {std::vector<float>{},
              {16.0f},
              {16.0f, 5.3f},
              {5.3f, 16.0f, 17.7f}}) {
            const std::string what = file.name + ", after " +
                                     std::to_string(before.size()) +
                                     " other seek(s)";
            // A buffer of 1.5 s, so that the targets are not in it.
            Session session(file, 128 * 1024, 512 * 1024);
            session.play(false);
            Heard heard = session.listen(1.5);
            EXPECT(heard.startBlocks > 20, "%s: the start should play",
                   what.c_str());
            for (float target : before) seek(session.voice, target);
            seek(session.voice, static_cast<float>(kTarget));
            EXPECT(std::fabs(getPosition(session.voice) - kTarget) < 1e-3,
                   "%s: the position should be the target, is %.3f s",
                   what.c_str(), getPosition(session.voice));
            heard = session.listen(8);
            expectPlayedFromTheTarget(what, file, heard);
            // The tones and their noise reach 0.44; a lossy file a bit more.
            EXPECT(heard.peak < 0.6f, "%s: the audio peaks at %.3f",
                   what.c_str(), heard.peak);
            if (file.name == "WAV") {
                const uint64_t offset =
                    44 + static_cast<uint64_t>(kTarget * kRate) * 8;
                EXPECT(session.askedFor(offset),
                       "%s: the data should be asked for from %llu",
                       what.c_str(), static_cast<unsigned long long>(offset));
            }
        }
    }
}

void pastTheEnd() {
    std::printf("past-the-end: a target past the end of the file\n");
    std::vector<File> all = files();
    all.push_back(withoutLastPage(files()[1]));
    all.push_back(withoutLastPage(files()[2]));
    for (const File &file : all) {
        Session session(file, 32 * 1024);
        session.play(false);
        seek(session.voice, 60.0f);
        const Heard heard = session.listen(15);
        EXPECT(!getIsValidVoiceHandle(session.voice),
               "%s: the voice should end, is at %.3f s", file.name.c_str(),
               getPosition(session.voice));
        EXPECT(heard.startBlocks == 0 && heard.blocks < 1.0 / kBlockTime,
               "%s: %.0f ms were heard", file.name.c_str(),
               heard.blocks * kBlockTime * 1000);
    }
}
} // namespace

int main(int argc, char **argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&](const char *name) {
        return only.empty() || only == name;
    };
    setAudioDeviceIdleTimeout(600000);
    if (want("before-data")) beforeData(false);
    if (want("while-playing")) whilePlaying();
    if (want("looping")) beforeData(true);
    if (want("no-duration")) noDuration();
    if (want("all-delivered")) allDelivered();
    if (want("replaced")) replaced();
    if (want("in-a-row")) inARow();
    if (want("past-the-end")) pastTheEnd();
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures ? 1 : 0;
}
