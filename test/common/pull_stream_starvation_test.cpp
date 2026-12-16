// A pull stream whose data runs out before its end (issue #650).
//
// Scenarios (run one by naming it):
//
//   starve        The feeder stops answering while the voice plays. Once the
//                 buffered audio has played, the voice must report buffering
//                 and hold its position at the end of that audio, however
//                 long the data takes; it must then resume when the data
//                 arrives, and report it. The buffer is small enough that
//                 the stream stops asking for data before it holds the half
//                 second the buffering check waits for: the voice must
//                 resume all the same.
//   short-starve  The same with a starvation shorter than the buffering
//                 check's resume time: the voice still reports both edges.
//   starve-end    The last chunk arrives after the voice has run out: the
//                 voice must play it and end, though it is far shorter than
//                 what the buffering check waits for.
//   user-pause    The user pauses the voice while it waits for data: the
//                 data's return must not resume it, but ends the wait. The
//                 user's unpause then plays it.
//   fade-pause    The data runs out while a pause of the user fades: the
//                 pause stays the user's, so the data's return must not
//                 resume the voice.
//   fade-stop     The data runs out while a stop with a fade fades: the
//                 voice goes on to its stop, and reports no buffering.
//   seek-starve   An out-of-buffer seek whose data does not arrive yet: the
//                 position stays at the target until it does.
//   stale-chunk   A chunk asked for before an out-of-buffer seek arrives
//                 after it, with its own offset: it is not the data at the
//                 seek's target, so it must be dropped, not played there.
//   stale-zero    The same for the data a seek to the start asks for: its
//                 offset is 0, which must not be taken for the next chunk.
//                 Raw PCM, whose rewind keeps the decoder.
//   rewind-seek   A WAV seeked to the start, then out of the buffer before
//                 the data from 0 is back: the decoder, started over, must
//                 read the header from that data before the seek asks for
//                 its target, at the exact offset, and plays from there.
//   loop-starve   starve with a looping voice: it must wait where it is, not
//                 go back to its loop point and ask for the data from 0.
//   loop-seek     seek-starve with a looping voice, which must not lose the
//                 seek the same way.
//   replay        The stream played again once it has played to its end: the
//                 new voice must ask for the data again and play all of it,
//                 also started paused. A voice that plays at the same time
//                 is left alone.
//   stop-play     The stream played again after a stop() before its end: the
//                 new voice must play it from the start too, without the seek
//                 the old one was waiting for. Data loaded before a play is
//                 kept.
//
// The position is checked to the frame: it must stop where the audio did.
//
// Each scenario runs again as preserve-<scenario>, with its voices keeping
// their pitch (setPreservePitch) at speed 1: the time stretch then gives the
// samples as they are, so everything must happen at the same frame. starve,
// short-starve, starve-end, user-pause and loop-starve run once more as
// preserve-1.5x-<scenario> and preserve-0.8x-<scenario>, where the stretch
// changes the speed: once what it holds has been heard, the voice must hold
// its position at the end of the buffered audio all the same.
//
// Each scenario starts its own engine and mixes it by hand, with the device
// stopped and kept from mixing, and render-ahead off, so the test is the only
// mixer. The data is a mono WAV of a 1 kHz tone made in memory, fed in 16 KB
// chunks as the stream asks for them. Needs no audio device and no assets.
//
//   ./test/common/pull_stream_starvation_test.sh [--asan] [scenario]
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

// Whether the voices keep their pitch (setPreservePitch), and their speed.
bool gPreserve = false;
float gSpeed = 1;
constexpr int kF32 = 0;
constexpr size_t kChunk = 16 * 1024;
constexpr unsigned int kRate = 44100;
constexpr unsigned int kBlock = 512;
// One mixed block, in seconds.
constexpr double kBlockTime = static_cast<double>(kBlock) / kRate;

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

int64_t gEngineId = 4051;

void onVoiceEnded(unsigned int, double) {}
void onFileLoaded(enum PlayerErrors *e, char *n, unsigned int *h,
                  uint64_t *t) {
    (void)e; (void)n; (void)h; (void)t;
}
void onStateChanged(enum PlayerStateEvents *s) { std::free(s); }

std::mutex gMutex;
std::deque<uint64_t> gRequests;
/// The onBuffering calls, in order: true for a start, false for an end.
std::vector<bool> gBuffering;

void onMoreData(uint64_t offset) {
    std::lock_guard<std::mutex> lock(gMutex);
    gRequests.push_back(offset);
}

void onBuffering(bool isBuffering, unsigned int handle, double time) {
    (void)handle; (void)time;
    std::lock_guard<std::mutex> lock(gMutex);
    gBuffering.push_back(isBuffering);
}

/// How many onBuffering calls with [value] were made from [from] on.
int bufferingCalls(bool value, size_t from = 0) {
    std::lock_guard<std::mutex> lock(gMutex);
    int count = 0;
    for (size_t i = from; i < gBuffering.size(); ++i)
        if (gBuffering[i] == value) ++count;
    return count;
}

size_t bufferingMark() {
    std::lock_guard<std::mutex> lock(gMutex);
    return gBuffering.size();
}

/// A mono 32-bit float WAV file holding [frames] frames of a 1 kHz tone.
std::vector<unsigned char> toneWav(unsigned int frames) {
    std::vector<unsigned char> data(44 + frames * 4);
    auto put = [&](size_t offset, unsigned int value, int count) {
        for (int i = 0; i < count; ++i) data[offset + i] = (value >> (8 * i)) & 255;
    };
    std::memcpy(data.data(), "RIFF", 4); put(4, data.size() - 8, 4);
    std::memcpy(data.data() + 8, "WAVEfmt ", 8); put(16, 16, 4);
    put(20, 3, 2); put(22, 1, 2); put(24, kRate, 4); put(28, kRate * 4, 4);
    put(32, 4, 2); put(34, 32, 2);
    std::memcpy(data.data() + 36, "data", 4); put(40, frames * 4, 4);
    for (unsigned int i = 0; i < frames; ++i) {
        const float sample =
            0.25f * std::sin(2.0 * 3.141592653589793 * 1000.0 * i / kRate);
        std::memcpy(data.data() + 44 + i * 4, &sample, 4);
    }
    return data;
}

/// A pull stream over a WAV in memory, and its voice.
struct Stream {
    std::vector<unsigned char> wav;
    unsigned int hash = 0;
    unsigned int voice = 0;

    /// [bufferBytes]: the decoded buffer, 256 KB by default: about 1.5 s of
    /// this mono audio, so the stream asks for data whenever less than about
    /// 0.37 s is buffered (trigger 0.75).
    /// [seconds]: the length of the audio.
    /// [raw]: the samples without the WAV header, as raw mono f32 PCM.
    explicit Stream(unsigned int bufferBytes = 256 * 1024,
                    unsigned int seconds = 10, bool raw = false)
        : wav(toneWav(kRate * seconds)) {
        {
            std::lock_guard<std::mutex> lock(gMutex);
            gRequests.clear();
            gBuffering.clear();
        }
        if (raw) wav.erase(wav.begin(), wav.begin() + 44);
        EXPECT(setPullBufferStream(&hash, bufferBytes, 0.75, 44100,
                                   raw ? 1 : 2, raw ? kF32 : kAuto,
                                   wav.size(), onBuffering, nullptr,
                                   onMoreData, nullptr) ==
                   PlayerErrors::noError,
               "pull stream setup");
    }

    ~Stream() {
        if (voice != 0) stop(voice);
        disposeSound(hash);
    }

    /// Takes the oldest request, if any.
    bool takeRequest(uint64_t &offset) {
        std::lock_guard<std::mutex> lock(gMutex);
        if (gRequests.empty()) return false;
        offset = gRequests.front();
        gRequests.pop_front();
        return true;
    }

    /// Delivers the chunk at [offset].
    void deliver(uint64_t offset) {
        if (offset >= wav.size()) return;
        const uint64_t end = std::min<uint64_t>(wav.size(), offset + kChunk);
        addPullBufferDataStream(hash, wav.data() + offset,
                                static_cast<unsigned int>(end - offset),
                                offset);
    }

    /// Answers the requests made so far, each with a chunk from its offset.
    void feed() {
        uint64_t offset;
        while (takeRequest(offset)) deliver(offset);
    }

    void play(bool looping = false, bool paused = false) {
        EXPECT(::play(hash, 0, 0.2f, 0, paused, looping, 0, 0, -1, -1, 1,
                      &voice) == PlayerErrors::noError &&
                   voice != 0,
               "play");
        if (gPreserve) {
            EXPECT(setPreservePitch(voice, true, PRESERVE_PITCH_SPEECH) == PlayerErrors::noError,
                   "setPreservePitch");
            if (gSpeed != 1) setRelativePlaySpeed(voice, gSpeed);
        }
    }

    /// The end of the decoded audio, in seconds.
    double bufferedEnd() {
        double start = 0, end = 0;
        getPullBufferTimeRange(hash, &start, &end);
        return end;
    }
};

/// A play() and an unpause (a delivery's buffering check unpauses a voice)
/// post a device start, which the scheduler thread runs later. A start that
/// ran before the test stopped the device again would let it mix a period
/// (2048 frames) of the voices first, which the test never hears: on a slow
/// run (a CI runner, ThreadSanitizer) a voice was heard 46 ms short. The
/// device starts and stops as usual, as fade-pause and fade-stop need it to,
/// but its callback mixes nothing while the engine is not marked ready (see
/// Soloud::mEngineReady), which mix() does not look at: the test is the only
/// mixer.
void mixAlone() {
    player->soloud.mEngineReady.store(0);
}

/// Stopping the device again cancels a start still pending, or waits for one
/// under way: the device is stopped while the test mixes, as the scenarios
/// expect.
void keepTheDeviceStopped() {
    EXPECT(stopAudioDevice(1) == PlayerErrors::noError &&
               getAudioDeviceState() == audioDeviceStopped,
           "the device should stop for the test to mix alone");
}

/// Mixes [blocks] blocks of 512 frames; [feeding]: answers the stream's
/// requests between them. Returns the peak of the output.
float mixBlocks(Stream &stream, int blocks, bool feeding) {
    float output[kBlock * 2] = {};
    float peak = 0;
    for (int i = 0; i < blocks; ++i) {
        if (feeding) stream.feed();
        keepTheDeviceStopped();
        player->soloud.mix(output, kBlock);
        for (float sample : output) peak = std::max(peak, std::fabs(sample));
    }
    if (feeding) stream.feed();
    return peak;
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

/// Plays the stream, fed, until it plays steadily, then stops answering for
/// [starvedBlocks] blocks and checks what the voice does meanwhile.
void starveFor(int starvedBlocks, bool looping = false) {
    Stream stream;
    stream.play(looping);
    mixBlocks(stream, 60, true);
    EXPECT(getPause(stream.voice) == 0, "the fed voice should play");
    const double fedPosition = getPosition(stream.voice);
    EXPECT(fedPosition > 0.3, "the fed voice should advance, is at %.3f s",
           fedPosition);

    // Nothing is delivered from here on, until the feed resumes.
    const size_t mark = bufferingMark();
    const double end = stream.bufferedEnd();
    mixBlocks(stream, starvedBlocks, false);
    const double starvedPosition = getPosition(stream.voice);
    std::printf("  buffered up to %.3f s; after %.2f s with no data the "
                "position is %.3f s\n",
                end, starvedBlocks * kBlockTime, starvedPosition);
    EXPECT(std::fabs(starvedPosition - end) < 1.0 / kRate,
           "the position should hold at the end of the buffered audio "
           "(%.6f s), is %.6f s",
           end, starvedPosition);
    EXPECT(bufferingCalls(true, mark) == 1,
           "running out of data should report buffering once, reported it "
           "%d times",
           bufferingCalls(true, mark));
    EXPECT(stream.bufferedEnd() == end, "nothing should have been decoded");

    // The data comes back: the voice resumes from where its audio stopped.
    mixBlocks(stream, 60, true);
    EXPECT(getPause(stream.voice) == 0, "the voice should play again");
    EXPECT(bufferingCalls(false, mark) == 1,
           "the data's return should report the end of buffering once, "
           "reported it %d times",
           bufferingCalls(false, mark));
    const double resumedPosition = getPosition(stream.voice);
    EXPECT(resumedPosition > starvedPosition + 0.2,
           "the voice should advance again: %.3f s, then %.3f s",
           starvedPosition, resumedPosition);
    const float peak = mixBlocks(stream, 10, true);
    EXPECT(peak > 0.01f, "the voice should be heard again, peak %.4f", peak);
}

void starve() {
    std::printf("starve: the data stops for 2 s while the voice plays\n");
    // The buffer holds about 0.4 s when the feed stops: 2 s of blocks run it
    // dry and then starve the voice for about 1.6 s.
    starveFor(static_cast<int>(2.0 / kBlockTime));
}

void shortStarve() {
    std::printf("short-starve: the data stops for a little longer than "
                "the buffer lasts\n");
    // The buffer holds 0.37-0.46 s when the feed stops, which lasts that
    // divided by the speed: 0.6 s of blocks, divided by the speed below 1,
    // run it dry for 0.15-0.25 s at speed 1.
    starveFor(static_cast<int>(0.6 / std::min(1.0f, gSpeed) / kBlockTime));
}

void starveAtTheEnd() {
    std::printf("starve-end: the last chunk arrives after the voice has run "
                "out\n");
    Stream stream(256 * 1024, 2);
    stream.play();
    // Feed until the stream asks for the last chunk, and keep that request
    // open.
    uint64_t last = 0;
    bool asked = false;
    for (int i = 0; i < 400 && !asked; ++i) {
        uint64_t offset;
        while (!asked && stream.takeRequest(offset)) {
            if (offset + kChunk >= stream.wav.size()) {
                last = offset;
                asked = true;
            } else {
                stream.deliver(offset);
            }
        }
        if (!asked) mixBlocks(stream, 1, false);
    }
    EXPECT(asked, "the stream should ask for its last chunk");
    if (!asked) return;
    mixBlocks(stream, static_cast<int>(1.0 / kBlockTime), false);
    EXPECT(getPause(stream.voice) == 1,
           "the voice should wait for the last chunk, paused");

    // About 50 ms of audio.
    stream.deliver(last);
    mixBlocks(stream, static_cast<int>(0.5 / kBlockTime), false);
    EXPECT(getIsValidVoiceHandle(stream.voice) == 0,
           "the voice should play the last chunk and end, is %s at %.3f s",
           getPause(stream.voice) ? "paused" : "playing",
           getPosition(stream.voice));
}

void userPause() {
    std::printf("user-pause: the user pauses a voice waiting for data\n");
    Stream stream;
    stream.play();
    mixBlocks(stream, 60, true);
    const size_t mark = bufferingMark();
    mixBlocks(stream, static_cast<int>(1.0 / kBlockTime), false);
    EXPECT(getPause(stream.voice) == 1 && bufferingCalls(true, mark) == 1,
           "the voice should wait for data, paused");
    const double position = getPosition(stream.voice);

    EXPECT(setPause(stream.voice, true) == PlayerErrors::noError,
           "the user's pause");
    mixBlocks(stream, 60, true);
    EXPECT(getPause(stream.voice) == 1,
           "the data's return should not undo the user's pause");
    EXPECT(getPosition(stream.voice) == position,
           "the paused voice should not move, from %.6f s to %.6f s",
           position, getPosition(stream.voice));
    EXPECT(bufferingCalls(false, mark) == 1,
           "the data's return should end the wait once, ended it %d times",
           bufferingCalls(false, mark));

    EXPECT(setPause(stream.voice, false) == PlayerErrors::noError,
           "the user's unpause");
    const float peak = mixBlocks(stream, 30, true);
    EXPECT(getPause(stream.voice) == 0 && peak > 0.01f,
           "the unpaused voice should play, peak %.4f", peak);
    EXPECT(getPosition(stream.voice) > position + 0.2,
           "the unpaused voice should advance, from %.3f s to %.3f s",
           position, getPosition(stream.voice));
    EXPECT(bufferingCalls(true, mark) == 1 && bufferingCalls(false, mark) == 1,
           "the voice should report no other wait, reported %d starts and "
           "%d ends",
           bufferingCalls(true, mark), bufferingCalls(false, mark));
}

/// Mixes, without feeding, until less than [seconds] of the buffered audio
/// is left to play.
void playUntilLeft(Stream &stream, double seconds) {
    for (int i = 0; i < 400; ++i) {
        if (stream.bufferedEnd() - getPosition(stream.voice) < seconds) return;
        mixBlocks(stream, 1, false);
    }
    EXPECT(false, "the voice should play its buffered audio");
}

/// Player::applyPauseState() and Player::stop() fade only while the device
/// runs: with it stopped nothing is heard, and they pause or stop at once.
/// It runs for [call], and the test mixes alone again right after.
template <typename Call> void withDeviceRunning(Call call) {
    EXPECT(startAudioDevice() == PlayerErrors::noError, "device start");
    call();
    keepTheDeviceStopped();
}

void fadePause() {
    std::printf("fade-pause: the data runs out during a pause's fade\n");
    Stream stream;
    stream.play();
    mixBlocks(stream, 60, true);
    playUntilLeft(stream, 0.15);
    // Longer than the audio left: the data runs out before the fade's end.
    withDeviceRunning([&] {
        EXPECT(setPauseWithFade(stream.voice, 1, 0.6) ==
                   PlayerErrors::noError,
               "the user's pause with a fade");
    });
    mixBlocks(stream, static_cast<int>(1.0 / kBlockTime), false);
    const double position = getPosition(stream.voice);

    const float peak = mixBlocks(stream, 60, true);
    EXPECT(getPause(stream.voice) == 1 && peak == 0.0f,
           "the data's return should not undo the user's pause, peak %.4f",
           peak);
    EXPECT(getPosition(stream.voice) == position,
           "the paused voice should not move, from %.6f s to %.6f s",
           position, getPosition(stream.voice));

    EXPECT(setPause(stream.voice, false) == PlayerErrors::noError,
           "the user's unpause");
    const float resumed = mixBlocks(stream, 30, true);
    EXPECT(getPause(stream.voice) == 0 && resumed > 0.01f,
           "the unpaused voice should play, peak %.4f", resumed);
}

void fadeStop() {
    std::printf("fade-stop: the data runs out during a stop's fade\n");
    Stream stream;
    stream.play();
    mixBlocks(stream, 60, true);
    playUntilLeft(stream, 0.15);
    const size_t mark = bufferingMark();
    withDeviceRunning([&] {
        EXPECT(stopWithFade(stream.voice, 0.6) == PlayerErrors::noError,
               "stop with a fade");
    });
    EXPECT(getIsValidVoiceHandle(stream.voice) != 0,
           "the voice should fade before it stops");
    mixBlocks(stream, static_cast<int>(1.0 / kBlockTime), false);
    EXPECT(getIsValidVoiceHandle(stream.voice) == 0,
           "the voice should have stopped at the end of its fade");
    EXPECT(bufferingCalls(true, mark) == 0,
           "a voice stopping should not report buffering, reported it %d "
           "times",
           bufferingCalls(true, mark));
    stream.voice = 0;
}

void loopStarve() {
    std::printf("loop-starve: the data stops for 2 s while a looping voice "
                "plays\n");
    starveFor(static_cast<int>(2.0 / kBlockTime), /*looping*/ true);
}

void seekStarve(bool looping) {
    std::printf("%s: an out-of-buffer seek%s whose data is late\n",
                looping ? "loop-seek" : "seek-starve",
                looping ? " of a looping voice" : "");
    Stream stream;
    stream.play(looping);
    mixBlocks(stream, 60, true);
    const size_t mark = bufferingMark();
    // Well past the buffered audio: the data at the target is asked for.
    EXPECT(seek(stream.voice, 6.0f) == PlayerErrors::noError, "seek");
    mixBlocks(stream, static_cast<int>(1.0 / kBlockTime), false);
    const double position = getPosition(stream.voice);
    std::printf("  1 s after the seek with no data the position is %.3f s\n",
                position);
    EXPECT(std::fabs(position - 6.0) < 1.0 / kRate,
           "the position should wait at the seek's target, is %.6f s",
           position);
    EXPECT(bufferingCalls(true, mark) == 1,
           "waiting for the target's data should report buffering once, "
           "reported it %d times",
           bufferingCalls(true, mark));
    mixBlocks(stream, 60, true);
    const double resumed = getPosition(stream.voice);
    EXPECT(getPause(stream.voice) == 0 && resumed > 6.2,
           "the voice should play from the target once its data is here, at "
           "%.3f s",
           resumed);
}

void staleChunk() {
    std::printf("stale-chunk: a chunk asked for before a seek arrives after "
                "it\n");
    Stream stream;
    stream.play();
    mixBlocks(stream, 30, true);
    // Mix until the stream asks for more, and keep that request open.
    uint64_t stale = 0;
    bool asked = false;
    for (int i = 0; i < 200 && !asked; ++i) {
        mixBlocks(stream, 1, false);
        asked = stream.takeRequest(stale);
    }
    EXPECT(asked, "the stream should ask for more data");
    if (!asked) return;

    // An out-of-buffer seek: the stream asks for the data at its target.
    const double target = 6.0;
    EXPECT(seek(stream.voice, static_cast<float>(target)) ==
               PlayerErrors::noError,
           "seek");
    uint64_t wanted = 0;
    EXPECT(stream.takeRequest(wanted) && wanted != stale,
           "the seek should ask for its target's data");
    const uint64_t expected = 44 + static_cast<uint64_t>(target * kRate) * 4;
    EXPECT(wanted == expected,
           "the seek should ask for offset %llu, asked for %llu",
           static_cast<unsigned long long>(expected),
           static_cast<unsigned long long>(wanted));

    // The answer to the request made before the seek comes in now.
    stream.deliver(stale);
    EXPECT(stream.bufferedEnd() <= target + 1e-6,
           "the chunk at offset %llu is not the seek's data and should be "
           "dropped, but the stream now holds audio up to %.3f s",
           static_cast<unsigned long long>(stale), stream.bufferedEnd());
    uint64_t again = 0;
    EXPECT(!stream.takeRequest(again),
           "the dropped chunk should not make the stream ask again for "
           "offset %llu, which is still on its way",
           static_cast<unsigned long long>(again));

    // The seek's own data.
    stream.deliver(wanted);
    const double chunkTime = static_cast<double>(kChunk) / (kRate * 4);
    EXPECT(std::fabs(stream.bufferedEnd() - (target + chunkTime)) < 1e-3,
           "after the seek's chunk the stream should hold audio up to "
           "%.3f s, holds it up to %.3f s",
           target + chunkTime, stream.bufferedEnd());
    uint64_t next = 0;
    EXPECT(stream.takeRequest(next) && next == wanted + kChunk,
           "the stream should go on from the seek's chunk, asked for %llu",
           static_cast<unsigned long long>(next));
}
/// Plays [stream] past its first buffer, then seeks it to the start: the
/// stream asks for offset 0, and that data is left on its way.
void seekToTheStart(Stream &stream) {
    stream.play();
    // Past the first buffer: the start of the stream is no longer held.
    mixBlocks(stream, static_cast<int>(3.0 / kBlockTime), true);
    EXPECT(seek(stream.voice, 0.0f) == PlayerErrors::noError,
           "seek to the start");
    uint64_t zero = 1;
    EXPECT(stream.takeRequest(zero) && zero == 0,
           "the seek to the start should ask for offset 0, asked for %llu",
           static_cast<unsigned long long>(zero));
}

/// Checks that [stream] holds the chunk at [target] seconds, and that its
/// voice plays from there.
void playsFrom(Stream &stream, double target) {
    const double chunkTime = static_cast<double>(kChunk) / (kRate * 4);
    EXPECT(std::fabs(stream.bufferedEnd() - (target + chunkTime)) < 1e-3,
           "after the seek's chunk the stream should hold audio up to "
           "%.3f s, holds it up to %.3f s",
           target + chunkTime, stream.bufferedEnd());
    mixBlocks(stream, 60, true);
    const double position = getPosition(stream.voice);
    EXPECT(getPause(stream.voice) == 0 && position > target + 0.2,
           "the voice should play from the target, at %.3f s", position);
}

void staleZero() {
    std::printf("stale-zero: the data of a seek to the start arrives after a "
                "later seek\n");
    Stream stream(256 * 1024, 10, /*raw*/ true);
    seekToTheStart(stream);

    // Before that data comes, an out-of-buffer seek.
    const double target = 6.0;
    EXPECT(seek(stream.voice, static_cast<float>(target)) ==
               PlayerErrors::noError,
           "seek");
    uint64_t wanted = 0;
    const uint64_t expected = static_cast<uint64_t>(target * kRate) * 4;
    EXPECT(stream.takeRequest(wanted) && wanted == expected,
           "the seek should ask for offset %llu, asked for %llu",
           static_cast<unsigned long long>(expected),
           static_cast<unsigned long long>(wanted));

    // The answer to the seek to the start comes in now.
    stream.deliver(0);
    EXPECT(stream.bufferedEnd() <= target + 1e-6,
           "the chunk at offset 0 is not the seek's data and should be "
           "dropped, but the stream now holds audio up to %.3f s",
           stream.bufferedEnd());

    stream.deliver(wanted);
    playsFrom(stream, target);
}

void rewindSeek() {
    std::printf("rewind-seek: a WAV seeked out of the buffer before the data "
                "of a seek to the start is back\n");
    Stream stream;
    seekToTheStart(stream);

    const double target = 6.0;
    EXPECT(seek(stream.voice, static_cast<float>(target)) ==
               PlayerErrors::noError,
           "seek");
    uint64_t early = 0;
    EXPECT(!stream.takeRequest(early),
           "the seek should wait for the header the data from 0 brings, but "
           "asked for offset %llu",
           static_cast<unsigned long long>(early));

    // The data from 0 brings the header back: now the seek knows where its
    // target lies.
    stream.deliver(0);
    uint64_t wanted = 0;
    const uint64_t expected = 44 + static_cast<uint64_t>(target * kRate) * 4;
    EXPECT(stream.takeRequest(wanted) && wanted == expected,
           "with the header the seek should ask for offset %llu, asked for "
           "%llu",
           static_cast<unsigned long long>(expected),
           static_cast<unsigned long long>(wanted));
    stream.deliver(wanted);
    playsFrom(stream, target);
}

/// Mixes [stream], fed, until its voice ends, and returns how many frames
/// it was heard for.
int framesToTheEnd(Stream &stream) {
    float output[kBlock * 2] = {};
    int first = -1, last = -1;
    for (int i = 0; i < 2000 && getIsValidVoiceHandle(stream.voice); ++i) {
        stream.feed();
        keepTheDeviceStopped();
        player->soloud.mix(output, kBlock);
        for (unsigned int frame = 0; frame < kBlock; ++frame) {
            if (std::fabs(output[frame * 2]) < 1e-3f) continue;
            last = i * kBlock + frame;
            if (first < 0) first = last;
        }
    }
    EXPECT(getIsValidVoiceHandle(stream.voice) == 0, "the voice should end");
    return first < 0 ? 0 : last - first + 1;
}

void replay() {
    std::printf("replay: the stream is played again after its end\n");
    constexpr int kSeconds = 4;
    Stream stream(256 * 1024, kSeconds);
    for (int pass = 0; pass < 3; ++pass) {
        // The last one starts paused: its data comes before it plays.
        const bool paused = pass == 2;
        stream.play(/*looping*/ false, paused);
        // The play starts the device, which would mix the first blocks.
        keepTheDeviceStopped();
        EXPECT(getPosition(stream.voice) == 0.0,
               "play %d should start at 0, starts at %.3f s", pass,
               getPosition(stream.voice));
        if (paused) {
            mixBlocks(stream, 20, true);
            EXPECT(getPause(stream.voice) == 1 && stream.bufferedEnd() > 0.3,
                   "the paused voice should have its data ready, buffered "
                   "up to %.3f s",
                   stream.bufferedEnd());
            setPause(stream.voice, false);
            keepTheDeviceStopped();
        }
        const int frames = framesToTheEnd(stream);
        std::printf("  play %d: heard for %.3f s\n", pass,
                    static_cast<double>(frames) / kRate);
        // The tone crosses zero at both ends of the file.
        EXPECT(std::abs(frames - static_cast<int>(kRate) * kSeconds) < 10,
               "play %d should be heard for %d s, was for %.3f s", pass,
               kSeconds, static_cast<double>(frames) / kRate);
    }

    // Another voice on the stream while one plays does not restart it.
    stream.play();
    mixBlocks(stream, 60, true);
    const double position = getPosition(stream.voice);
    const double end = stream.bufferedEnd();
    unsigned int second = 0;
    EXPECT(::play(stream.hash, 0, 0.0f, 0, true, false, 0, 0, -1, -1, 1,
                  &second) == PlayerErrors::noError,
           "a second voice");
    EXPECT(position > 0.3 && stream.bufferedEnd() == end,
           "a second voice should leave the stream where it is: buffered up "
           "to %.3f s, then %.3f s",
           end, stream.bufferedEnd());
    stop(second);
}

/// Plays [stream], which an earlier voice has left somewhere, and checks that
/// it is heard from its start to its end.
void playsFromTheStart(Stream &stream, int seconds) {
    stream.play();
    // The play starts the device, which would mix the first blocks.
    keepTheDeviceStopped();
    EXPECT(getPosition(stream.voice) == 0.0,
           "the new voice should start at 0, starts at %.3f s",
           getPosition(stream.voice));
    const int frames = framesToTheEnd(stream);
    std::printf("  heard for %.3f s\n", static_cast<double>(frames) / kRate);
    EXPECT(std::abs(frames - static_cast<int>(kRate) * seconds) < 10,
           "the new voice should be heard for %d s, was for %.3f s", seconds,
           static_cast<double>(frames) / kRate);
}

void stopPlay() {
    std::printf("stop-play: the stream is played again after a stop before "
                "its end\n");
    constexpr int kSeconds = 4;
    {
        Stream stream(256 * 1024, kSeconds);
        stream.play();
        // Past the first buffer: the start of the stream is no longer held.
        mixBlocks(stream, static_cast<int>(2.5 / kBlockTime), true);
        stop(stream.voice);
        playsFromTheStart(stream, kSeconds);
    }

    std::printf("  stopped while a seek waits for its data\n");
    {
        Stream stream(256 * 1024, kSeconds);
        stream.play();
        mixBlocks(stream, 60, true);
        EXPECT(seek(stream.voice, 3.0f) == PlayerErrors::noError, "seek");
        uint64_t late = 0;
        EXPECT(stream.takeRequest(late) && late > 0,
               "the seek should ask for its data");
        stop(stream.voice);
        stream.play();
        keepTheDeviceStopped();
        uint64_t offset = 1;
        EXPECT(stream.takeRequest(offset) && offset == 0,
               "the new voice should ask for the stream from offset 0, asked "
               "for %llu",
               static_cast<unsigned long long>(offset));
        // The data of the old seek comes after all: it is no longer wanted.
        stream.deliver(late);
        EXPECT(stream.bufferedEnd() == 0.0,
               "the data of the old seek should be dropped, buffered up to "
               "%.3f s",
               stream.bufferedEnd());
        stream.deliver(offset);
        const int frames = framesToTheEnd(stream);
        EXPECT(std::abs(frames - static_cast<int>(kRate) * kSeconds) < 10,
               "the new voice should be heard for %d s, was for %.3f s",
               kSeconds, static_cast<double>(frames) / kRate);
    }

    std::printf("  stopped before the first data, with a seek\n");
    {
        Stream stream(256 * 1024, kSeconds);
        stream.play();
        keepTheDeviceStopped();
        EXPECT(seek(stream.voice, 3.0f) == PlayerErrors::noError, "seek");
        mixBlocks(stream, 2, false);
        stop(stream.voice);
        stream.play();
        mixBlocks(stream, 2, false);
        // The request made when the stream was set up is still to be
        // answered, and what it brings is what the new voice needs.
        uint64_t offset = 1, other = 0;
        EXPECT(stream.takeRequest(offset) && offset == 0,
               "the first request should be for offset 0");
        EXPECT(!stream.takeRequest(other),
               "that request should be the only one, another asks for %llu",
               static_cast<unsigned long long>(other));
        stream.deliver(offset);
        const int frames = framesToTheEnd(stream);
        // The voice was waiting, so its first 5 ms fade in.
        EXPECT(std::abs(frames - static_cast<int>(kRate) * kSeconds) <
                   static_cast<int>(0.005 * kRate),
               "the new voice should be heard for %d s, was for %.3f s",
               kSeconds, static_cast<double>(frames) / kRate);
    }

    std::printf("  data loaded before the play is kept\n");
    {
        Stream stream(256 * 1024, kSeconds);
        for (int pass = 0; pass < 2; ++pass) {
            stream.feed();
            const double loaded = stream.bufferedEnd();
            EXPECT(loaded > 0.3, "data should be loaded, up to %.3f s", loaded);
            stream.play(/*looping*/ false, /*paused*/ true);
            uint64_t offset = 0;
            EXPECT(!stream.takeRequest(offset),
                   "the play should not ask for data again, asked for %llu",
                   static_cast<unsigned long long>(offset));
            EXPECT(stream.bufferedEnd() == loaded,
                   "the play should keep the data up to %.3f s, has it up to "
                   "%.3f s",
                   loaded, stream.bufferedEnd());
            setPause(stream.voice, false);
            keepTheDeviceStopped();
            mixBlocks(stream, 60, true);
            stop(stream.voice);
            // Then the same after a reset.
            EXPECT(resetPullBufferStream(stream.hash) == PlayerErrors::noError,
                   "reset");
        }
    }
}
} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";

    const char *const prefixes[] = {"", "preserve-", "preserve-1.5x-",
                                    "preserve-0.8x-"};
    const float speeds[] = {1, 1, 1.5f, 0.8f};
    for (int pass = 0; pass < 4; ++pass) {
        gPreserve = pass > 0;
        gSpeed = speeds[pass];
        const std::string prefix = prefixes[pass];
        // The passes at another speed run the scenarios whose waits hold at
        // any speed (short-starve waits longer below speed 1).
        const bool all = pass < 2;
        const auto want = [&](const char *name) {
            return only.empty() || only == prefix + name;
        };
        if (gPreserve && (only.empty() || only.rfind(prefix, 0) == 0))
            std::printf("-- the same, keeping the pitch at %.1fx --\n",
                        gSpeed);
        if (want("starve")) withEngine(starve);
        if (want("short-starve")) withEngine(shortStarve);
        if (want("starve-end")) withEngine(starveAtTheEnd);
        if (want("user-pause")) withEngine(userPause);
        if (all && want("fade-pause")) withEngine(fadePause);
        if (all && want("fade-stop")) withEngine(fadeStop);
        if (all && want("seek-starve")) withEngine([] { seekStarve(false); });
        if (all && want("stale-chunk")) withEngine(staleChunk);
        if (all && want("stale-zero")) withEngine(staleZero);
        if (all && want("rewind-seek")) withEngine(rewindSeek);
        if (want("loop-starve")) withEngine(loopStarve);
        if (all && want("loop-seek")) withEngine([] { seekStarve(true); });
        if (all && want("replay")) withEngine(replay);
        if (all && want("stop-play")) withEngine(stopPlay);
    }

    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures ? 1 : 0;
}
